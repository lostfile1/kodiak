//! kodiakd: the Kodiak server. Chat, private messages, file sharing and a
//! threaded news board over TLS 1.3 with a pinned self-signed certificate.
mod proto;

use proto::*;
use rand::RngCore;
use serde::{Deserialize, Serialize};
use sha2::{Digest, Sha256};
use std::collections::HashMap;
use std::io::{self, Write};
use std::net::{IpAddr, SocketAddr};
use std::os::unix::fs::OpenOptionsExt;
use std::path::{Path, PathBuf};
use std::sync::{Arc, Mutex};
use std::time::{Duration, Instant, SystemTime, UNIX_EPOCH};
use tokio::io::{AsyncReadExt, AsyncSeekExt, AsyncWriteExt};
use tokio::net::{TcpListener, TcpStream};
use tokio::sync::{mpsc, Notify};
use tokio::time::timeout;
use tokio_rustls::TlsAcceptor;

type Res<T> = Result<T, Box<dyn std::error::Error + Send + Sync>>;
type Reply = Result<Msg, (u16, String)>;

fn deny<T>(what: &str) -> Result<T, (u16, String)> {
    Err((ERR_DENIED, format!("You are not allowed to {what}.")))
}
fn bad<T>(what: &str) -> Result<T, (u16, String)> {
    Err((ERR_BAD_REQUEST, what.to_string()))
}

// ---------------------------------------------------------------- config

#[derive(Serialize, Deserialize, Clone)]
#[serde(default)]
struct Config {
    name: String,
    motd: String,
    bind: String,
    port: u16,
    allow_guest: bool,
    max_users: usize,
    max_upload_bytes: u64,
}

impl Default for Config {
    fn default() -> Self {
        Config {
            name: "Kodiak Server".into(),
            motd: "Welcome. Be kind, share well.".into(),
            bind: "0.0.0.0".into(),
            port: 10700,
            allow_guest: true,
            max_users: 200,
            max_upload_bytes: 8 * 1024 * 1024 * 1024,
        }
    }
}

#[derive(Serialize, Deserialize, Clone)]
struct Account {
    hash: String,
    perms: u32,
}

#[derive(Serialize, Deserialize, Clone)]
struct Post {
    id: u32,
    parent: u32,
    time: u64,
    author: String,
    subject: String,
    body: String,
}

// ---------------------------------------------------------------- state

struct Session {
    nick: String,
    icon: u16,
    perms: u32,
    tx: mpsc::Sender<Arc<Vec<u8>>>,
    kick: Arc<Notify>,
}

enum XferKind {
    Download,
    Upload { final_path: PathBuf },
}

struct Xfer {
    kind: XferKind,
    path: PathBuf,
    offset: u64,
    size: u64,
    expires: Instant,
}

#[derive(Default)]
struct Inner {
    users: HashMap<u32, Session>,
    next_id: u32,
    accounts: HashMap<String, Account>,
    news: Vec<Post>,
    next_post: u32,
    xfers: HashMap<[u8; 16], Xfer>,
    fails: HashMap<IpAddr, (u32, Instant)>,
}

struct State {
    cfg: Config,
    dir: PathBuf,
    root: PathBuf,
    inner: Mutex<Inner>,
}

fn now() -> u64 {
    SystemTime::now().duration_since(UNIX_EPOCH).map(|d| d.as_secs()).unwrap_or(0)
}

fn user_blob(id: u32, s: &Session) -> Vec<u8> {
    let mut b = Vec::with_capacity(10 + s.nick.len());
    b.extend_from_slice(&id.to_be_bytes());
    b.extend_from_slice(&s.icon.to_be_bytes());
    b.extend_from_slice(&s.perms.to_be_bytes());
    b.extend_from_slice(s.nick.as_bytes());
    b
}

fn post_blob(p: &Post) -> Vec<u8> {
    let mut b = Vec::new();
    b.extend_from_slice(&p.id.to_be_bytes());
    b.extend_from_slice(&p.parent.to_be_bytes());
    b.extend_from_slice(&p.time.to_be_bytes());
    b.extend_from_slice(&(p.author.len() as u16).to_be_bytes());
    b.extend_from_slice(p.author.as_bytes());
    b.extend_from_slice(p.subject.as_bytes());
    b
}

/// One line of text: control characters become spaces, length is capped.
fn clean_line(s: &str, max: usize) -> String {
    let t: String = s.chars().map(|c| if c.is_control() { ' ' } else { c }).take(max).collect();
    t.trim().to_string()
}

/// Multi-line text: keeps newlines and tabs, drops other control characters.
fn clean_text(s: &str, max: usize) -> String {
    s.chars().filter(|c| !c.is_control() || *c == '\n' || *c == '\t').take(max).collect()
}

impl State {
    fn save_json<T: Serialize>(&self, file: &str, v: &T) {
        let tmp = self.dir.join(format!("{file}.tmp"));
        let res = serde_json::to_vec_pretty(v)
            .map_err(io::Error::other)
            .and_then(|d| {
                let mut f = std::fs::OpenOptions::new().write(true).create(true).truncate(true).mode(0o600).open(&tmp)?;
                f.write_all(&d)?;
                f.sync_all()?;
                std::fs::rename(&tmp, self.dir.join(file))
            });
        if let Err(e) = res {
            eprintln!("kodiakd: could not save {file}: {e}");
        }
    }

    /// Queue a frame for everyone (optionally except one user). A client
    /// whose queue is full is too slow to keep up and gets disconnected.
    fn broadcast(inner: &Inner, msg: &Msg, except: Option<u32>, need: u32) {
        let data = Arc::new(msg.encode());
        for (id, s) in &inner.users {
            if Some(*id) == except || (need != 0 && s.perms & need == 0) {
                continue;
            }
            if s.tx.try_send(data.clone()).is_err() {
                s.kick.notify_one();
            }
        }
    }

    /// Map a client path onto the shared folder. Rejects anything that could
    /// leave it: "..", hidden names, backslashes, NULs and symlink escapes.
    fn resolve(&self, path: &str, must_exist: bool) -> Result<PathBuf, (u16, String)> {
        let mut p = self.root.clone();
        let mut depth = 0;
        for part in path.split('/') {
            if part.is_empty() {
                continue;
            }
            if part.starts_with('.') || part.len() > 255 || part.chars().any(|c| c == '\\' || c.is_control()) {
                return bad("That file name is not allowed.");
            }
            p.push(part);
            depth += 1;
            if depth > 32 {
                return bad("That path is too deep.");
            }
        }
        let check = if must_exist || p.exists() {
            p.clone()
        } else {
            p.parent().map(Path::to_path_buf).unwrap_or_else(|| self.root.clone())
        };
        match check.canonicalize() {
            Ok(real) if real.starts_with(&self.root) => {
                if p.symlink_metadata().map(|m| m.file_type().is_symlink()).unwrap_or(false) {
                    return Err((ERR_NOT_FOUND, "No such file or folder.".into()));
                }
                Ok(p)
            }
            _ => Err((ERR_NOT_FOUND, "No such file or folder.".into())),
        }
    }
}

// ---------------------------------------------------------------- passwords

fn hash_password(pw: &str) -> String {
    use argon2::password_hash::{PasswordHasher, SaltString};
    let salt = SaltString::generate(&mut rand::rngs::OsRng);
    argon2::Argon2::default().hash_password(pw.as_bytes(), &salt).expect("argon2").to_string()
}

fn verify_password(hash: &str, pw: &str) -> bool {
    use argon2::password_hash::{PasswordHash, PasswordVerifier};
    PasswordHash::new(hash).map(|h| argon2::Argon2::default().verify_password(pw.as_bytes(), &h).is_ok()).unwrap_or(false)
}

// ---------------------------------------------------------------- connection

type Tls = tokio_rustls::server::TlsStream<TcpStream>;

async fn handle(tcp: TcpStream, addr: SocketAddr, acceptor: TlsAcceptor, st: Arc<State>) {
    let _ = tcp.set_nodelay(true);
    let Ok(Ok(mut tls)) = timeout(Duration::from_secs(10), acceptor.accept(tcp)).await else { return };
    let Ok(Ok(first)) = timeout(Duration::from_secs(20), read_frame(&mut tls)).await else { return };
    match first.ty {
        T_LOGIN => session(tls, addr, st, first).await,
        T_XFER => {
            if let Err(e) = transfer(tls, st, first).await {
                eprintln!("kodiakd: transfer from {addr} ended: {e}");
            }
        }
        _ => {}
    }
}

async fn send_now(tls: &mut Tls, m: Msg) -> io::Result<()> {
    tls.write_all(&m.encode()).await?;
    tls.flush().await
}

async fn session(mut tls: Tls, addr: SocketAddr, st: Arc<State>, first: Msg) {
    let txn = first.txn;
    if first.get_u16(F_VERSION) != Some(VERSION) {
        let _ = send_now(&mut tls, error(txn, ERR_BAD_REQUEST, "This server speaks a different protocol version.")).await;
        return;
    }
    let login = clean_line(first.get_str(F_LOGIN).unwrap_or(""), 32).to_lowercase();
    let password = first.get_str(F_PASSWORD).unwrap_or("").to_string();

    // Too many recent failures from this address: refuse without checking.
    let blocked = {
        let mut g = st.inner.lock().unwrap();
        g.fails.retain(|_, (_, t)| t.elapsed() < Duration::from_secs(300));
        g.fails.get(&addr.ip()).map(|f| f.0 >= 5).unwrap_or(false)
    };
    if blocked {
        let _ = send_now(&mut tls, error(txn, ERR_AUTH, "Too many failed logins. Try again in a few minutes.")).await;
        return;
    }

    let perms = if login.is_empty() || login == "guest" {
        if st.cfg.allow_guest { Some(P_GUEST) } else { None }
    } else {
        let acct = st.inner.lock().unwrap().accounts.get(&login).cloned();
        match acct {
            Some(a) => {
                let ok = tokio::task::spawn_blocking(move || verify_password(&a.hash, &password)).await.unwrap_or(false);
                ok.then_some(a.perms)
            }
            None => None,
        }
    };
    let Some(perms) = perms else {
        {
            let mut g = st.inner.lock().unwrap();
            let e = g.fails.entry(addr.ip()).or_insert((0, Instant::now()));
            e.0 += 1;
            e.1 = Instant::now();
        }
        tokio::time::sleep(Duration::from_millis(1500)).await;
        let _ = send_now(&mut tls, error(txn, ERR_AUTH, "Wrong login or password.")).await;
        return;
    };

    let mut nick = clean_line(first.get_str(F_NICK).unwrap_or(""), 32);
    if nick.is_empty() {
        nick = if login.is_empty() { "guest".into() } else { login.clone() };
    }
    let icon = first.get_u16(F_ICON).unwrap_or(0);
    let (tx, mut rx) = mpsc::channel::<Arc<Vec<u8>>>(512);
    let kick = Arc::new(Notify::new());

    let id = {
        let mut g = st.inner.lock().unwrap();
        if g.users.len() >= st.cfg.max_users {
            None
        } else {
            g.next_id += 1;
            let id = g.next_id;
            let s = Session { nick: nick.clone(), icon, perms, tx: tx.clone(), kick: kick.clone() };
            let ev = Msg::new(E_USER_JOIN, 0).bytes(F_USER, user_blob(id, &s));
            State::broadcast(&g, &ev, None, 0);
            g.users.insert(id, s);
            Some(id)
        }
    };
    let Some(id) = id else {
        let _ = send_now(&mut tls, error(txn, ERR_FULL, "The server is full.")).await;
        return;
    };
    println!("kodiakd: {nick} ({}) joined from {addr}", if login.is_empty() { "guest" } else { &login });

    let hello = Msg::new(T_LOGIN | T_OK, txn)
        .u16(F_VERSION, VERSION)
        .str(F_SERVER_NAME, &st.cfg.name)
        .str(F_MOTD, &st.cfg.motd)
        .u32(F_USER_ID, id)
        .u32(F_PERMS, perms);
    let _ = tx.try_send(Arc::new(hello.encode()));

    let (mut rd, mut wr) = tokio::io::split(tls);
    let writer = tokio::spawn(async move {
        while let Some(data) = rx.recv().await {
            if wr.write_all(&data).await.is_err() || wr.flush().await.is_err() {
                break;
            }
        }
        let _ = wr.shutdown().await;
    });

    let author = if login.is_empty() { nick.clone() } else { login.clone() };
    loop {
        let frame = tokio::select! {
            _ = kick.notified() => break,
            r = timeout(Duration::from_secs(300), read_frame(&mut rd)) => match r {
                Ok(Ok(m)) => m,
                _ => break,
            },
        };
        let txn = frame.txn;
        let reply = match dispatch(&st, id, perms, &author, &frame) {
            Ok(m) => m,
            Err((code, text)) => error(txn, code, &text),
        };
        if tx.send(Arc::new(reply.encode())).await.is_err() {
            break;
        }
    }

    {
        let mut g = st.inner.lock().unwrap();
        g.users.remove(&id);
        State::broadcast(&g, &Msg::new(E_USER_LEAVE, 0).u32(F_USER_ID, id), None, 0);
    }
    drop(tx);
    let _ = timeout(Duration::from_secs(5), writer).await;
    println!("kodiakd: user {id} left");
}

fn dispatch(st: &Arc<State>, id: u32, perms: u32, author: &str, m: &Msg) -> Reply {
    let ok = Msg::new(m.ty | T_OK, m.txn);
    let can = |p: u32| perms & p != 0;
    match m.ty {
        T_PING => Ok(ok),

        T_SET_NICK => {
            let nick = clean_line(m.get_str(F_NICK).unwrap_or(""), 32);
            if nick.is_empty() {
                return bad("A nickname cannot be empty.");
            }
            let mut g = st.inner.lock().unwrap();
            if let Some(s) = g.users.get_mut(&id) {
                s.nick = nick;
                if let Some(i) = m.get_u16(F_ICON) {
                    s.icon = i;
                }
            }
            if let Some(s) = g.users.get(&id) {
                let ev = Msg::new(E_USER_CHANGE, 0).bytes(F_USER, user_blob(id, s));
                State::broadcast(&g, &ev, None, 0);
            }
            Ok(ok)
        }

        T_USER_LIST => {
            let g = st.inner.lock().unwrap();
            let mut ids: Vec<_> = g.users.keys().copied().collect();
            ids.sort();
            let mut r = ok;
            for i in ids {
                r = r.bytes(F_USER, user_blob(i, &g.users[&i]));
            }
            Ok(r)
        }

        T_CHAT_SEND => {
            if !can(P_CHAT) {
                return deny("chat");
            }
            let text = clean_line(m.get_str(F_TEXT).unwrap_or(""), 2000);
            if text.is_empty() {
                return bad("Empty message.");
            }
            let g = st.inner.lock().unwrap();
            let nick = g.users.get(&id).map(|s| s.nick.clone()).unwrap_or_default();
            let ev = Msg::new(E_CHAT, 0)
                .u32(F_USER_ID, id)
                .str(F_NICK, &nick)
                .str(F_TEXT, &text)
                .u8(F_EMOTE, m.get(F_EMOTE).map(|b| (b == [1]) as u8).unwrap_or(0))
                .u64(F_TIME, now());
            State::broadcast(&g, &ev, None, 0);
            Ok(ok)
        }

        T_PM_SEND => {
            if !can(P_PM) {
                return deny("send private messages");
            }
            let to = m.get_u32(F_USER_ID).ok_or((ERR_BAD_REQUEST, "Missing user.".to_string()))?;
            let text = clean_text(m.get_str(F_TEXT).unwrap_or(""), 4000);
            if text.trim().is_empty() {
                return bad("Empty message.");
            }
            let g = st.inner.lock().unwrap();
            let nick = g.users.get(&id).map(|s| s.nick.clone()).unwrap_or_default();
            let Some(dest) = g.users.get(&to) else {
                return Err((ERR_NOT_FOUND, "That user is no longer connected.".into()));
            };
            let ev = Msg::new(E_PM, 0).u32(F_USER_ID, id).str(F_NICK, &nick).str(F_TEXT, &text).u64(F_TIME, now());
            if dest.tx.try_send(Arc::new(ev.encode())).is_err() {
                dest.kick.notify_one();
            }
            Ok(ok)
        }

        T_FILE_LIST => {
            if !can(P_DOWNLOAD) && !can(P_UPLOAD) {
                return deny("browse files");
            }
            let dir = st.resolve(m.get_str(F_PATH).unwrap_or(""), true)?;
            let rd = std::fs::read_dir(&dir).map_err(|_| (ERR_NOT_FOUND, "That is not a folder.".to_string()))?;
            let mut items: Vec<(u8, u64, u64, String)> = Vec::new();
            for e in rd.flatten() {
                let Ok(name) = e.file_name().into_string() else { continue };
                if name.starts_with('.') {
                    continue;
                }
                let Ok(md) = e.path().symlink_metadata() else { continue };
                let kind = if md.is_dir() { 1 } else if md.is_file() { 0 } else { continue };
                let mtime = md.modified().ok().and_then(|t| t.duration_since(UNIX_EPOCH).ok()).map(|d| d.as_secs()).unwrap_or(0);
                items.push((kind, if kind == 1 { 0 } else { md.len() }, mtime, name));
                if items.len() >= 10000 {
                    break;
                }
            }
            items.sort_by(|a, b| b.0.cmp(&a.0).then_with(|| a.3.to_lowercase().cmp(&b.3.to_lowercase())));
            let mut r = ok;
            for (kind, size, mtime, name) in items {
                let mut b = Vec::with_capacity(17 + name.len());
                b.push(kind);
                b.extend_from_slice(&size.to_be_bytes());
                b.extend_from_slice(&mtime.to_be_bytes());
                b.extend_from_slice(name.as_bytes());
                r = r.bytes(F_ENTRY, b);
            }
            Ok(r)
        }

        T_FILE_DOWNLOAD => {
            if !can(P_DOWNLOAD) {
                return deny("download files");
            }
            let path = st.resolve(m.get_str(F_PATH).unwrap_or(""), true)?;
            let md = path.metadata().map_err(|_| (ERR_NOT_FOUND, "No such file.".to_string()))?;
            if !md.is_file() {
                return bad("Only files can be downloaded.");
            }
            let offset = m.get_u64(F_OFFSET).unwrap_or(0).min(md.len());
            let token = new_token(st, Xfer { kind: XferKind::Download, path, offset, size: md.len(), expires: Instant::now() + Duration::from_secs(60) });
            Ok(ok.bytes(F_TOKEN, token.to_vec()).u64(F_SIZE, md.len()).u64(F_OFFSET, offset))
        }

        T_FILE_UPLOAD => {
            if !can(P_UPLOAD) {
                return deny("upload files");
            }
            let size = m.get_u64(F_SIZE).ok_or((ERR_BAD_REQUEST, "Missing size.".to_string()))?;
            if size > st.cfg.max_upload_bytes {
                return bad("That file is larger than this server accepts.");
            }
            let final_path = st.resolve(m.get_str(F_PATH).unwrap_or(""), false)?;
            if final_path == st.root {
                return bad("Missing file name.");
            }
            if final_path.exists() {
                return Err((ERR_EXISTS, "A file with that name already exists.".into()));
            }
            // Partial uploads live in a hidden ".name.part" file and resume from its length.
            let name = final_path.file_name().unwrap().to_string_lossy().to_string();
            let part = final_path.with_file_name(format!(".{name}.part"));
            let have = part.metadata().map(|m| m.len()).unwrap_or(0);
            let offset = if have <= size { have } else { 0 };
            let token = new_token(st, Xfer { kind: XferKind::Upload { final_path }, path: part, offset, size, expires: Instant::now() + Duration::from_secs(60) });
            Ok(ok.bytes(F_TOKEN, token.to_vec()).u64(F_OFFSET, offset))
        }

        T_FILE_MKDIR => {
            if !can(P_MKDIR) {
                return deny("create folders");
            }
            let path = st.resolve(m.get_str(F_PATH).unwrap_or(""), false)?;
            if path.exists() {
                return Err((ERR_EXISTS, "That name is already taken.".into()));
            }
            std::fs::create_dir(&path).map_err(|e| (ERR_INTERNAL, format!("Could not create the folder: {e}")))?;
            Ok(ok)
        }

        T_FILE_DELETE => {
            if !can(P_DELETE) {
                return deny("delete files");
            }
            let path = st.resolve(m.get_str(F_PATH).unwrap_or(""), true)?;
            if path == st.root {
                return bad("The shared folder itself cannot be deleted.");
            }
            let r = if path.is_dir() { std::fs::remove_dir(&path) } else { std::fs::remove_file(&path) };
            r.map_err(|e| {
                if e.kind() == io::ErrorKind::DirectoryNotEmpty {
                    (ERR_BAD_REQUEST, "That folder is not empty.".to_string())
                } else {
                    (ERR_INTERNAL, format!("Could not delete: {e}"))
                }
            })?;
            Ok(ok)
        }

        T_NEWS_LIST => {
            if !can(P_NEWS_READ) {
                return deny("read the news board");
            }
            let g = st.inner.lock().unwrap();
            let mut r = ok;
            for p in &g.news {
                r = r.bytes(F_POST, post_blob(p));
            }
            Ok(r)
        }

        T_NEWS_GET => {
            if !can(P_NEWS_READ) {
                return deny("read the news board");
            }
            let nid = m.get_u32(F_NEWS_ID).unwrap_or(0);
            let g = st.inner.lock().unwrap();
            let p = g.news.iter().find(|p| p.id == nid).ok_or((ERR_NOT_FOUND, "That post is gone.".to_string()))?;
            Ok(ok.u32(F_NEWS_ID, p.id).str(F_AUTHOR, &p.author).str(F_SUBJECT, &p.subject).u64(F_TIME, p.time).str(F_BODY, &p.body))
        }

        T_NEWS_POST => {
            if !can(P_NEWS_POST) {
                return deny("post to the news board");
            }
            let subject = clean_line(m.get_str(F_SUBJECT).unwrap_or(""), 120);
            let body = clean_text(m.get_str(F_BODY).unwrap_or(""), 32000);
            if subject.is_empty() {
                return bad("A post needs a subject.");
            }
            let parent = m.get_u32(F_PARENT_ID).unwrap_or(0);
            let mut g = st.inner.lock().unwrap();
            if parent != 0 && !g.news.iter().any(|p| p.id == parent) {
                return Err((ERR_NOT_FOUND, "The post you are replying to is gone.".into()));
            }
            if g.news.len() >= 5000 {
                return Err((ERR_FULL, "The news board is full.".into()));
            }
            g.next_post += 1;
            let p = Post { id: g.next_post, parent, time: now(), author: author.to_string(), subject, body };
            let ev = Msg::new(E_NEWS_POSTED, 0).bytes(F_POST, post_blob(&p));
            g.news.push(p.clone());
            st.save_json("news.json", &g.news);
            State::broadcast(&g, &ev, None, P_NEWS_READ);
            Ok(ok.u32(F_NEWS_ID, p.id))
        }

        T_NEWS_DELETE => {
            if !can(P_NEWS_DELETE) {
                return deny("delete news posts");
            }
            let nid = m.get_u32(F_NEWS_ID).unwrap_or(0);
            let mut g = st.inner.lock().unwrap();
            if !g.news.iter().any(|p| p.id == nid) {
                return Err((ERR_NOT_FOUND, "That post is gone.".into()));
            }
            // Remove the post and every reply beneath it.
            let mut doomed = vec![nid];
            let mut i = 0;
            while i < doomed.len() {
                let d = doomed[i];
                doomed.extend(g.news.iter().filter(|p| p.parent == d).map(|p| p.id));
                i += 1;
            }
            g.news.retain(|p| !doomed.contains(&p.id));
            st.save_json("news.json", &g.news);
            let mut ev = Msg::new(E_NEWS_DELETED, 0);
            for d in doomed {
                ev = ev.u32(F_NEWS_ID, d);
            }
            State::broadcast(&g, &ev, None, P_NEWS_READ);
            Ok(ok)
        }

        T_KICK => {
            if !can(P_KICK) {
                return deny("disconnect users");
            }
            let who = m.get_u32(F_USER_ID).unwrap_or(0);
            let g = st.inner.lock().unwrap();
            let s = g.users.get(&who).ok_or((ERR_NOT_FOUND, "That user is no longer connected.".to_string()))?;
            let ev = Msg::new(E_KICKED, 0).str(F_TEXT, "You were disconnected by an administrator.");
            let _ = s.tx.try_send(Arc::new(ev.encode()));
            let kick = s.kick.clone();
            tokio::spawn(async move {
                tokio::time::sleep(Duration::from_millis(300)).await;
                kick.notify_one();
            });
            Ok(ok)
        }

        T_BROADCAST => {
            if !can(P_BROADCAST) {
                return deny("broadcast");
            }
            let text = clean_text(m.get_str(F_TEXT).unwrap_or(""), 2000);
            if text.trim().is_empty() {
                return bad("Empty message.");
            }
            let g = st.inner.lock().unwrap();
            State::broadcast(&g, &Msg::new(E_BROADCAST, 0).str(F_TEXT, &text), None, 0);
            Ok(ok)
        }

        _ => bad("Unknown request."),
    }
}

fn new_token(st: &Arc<State>, x: Xfer) -> [u8; 16] {
    let mut t = [0u8; 16];
    rand::rngs::OsRng.fill_bytes(&mut t);
    let mut g = st.inner.lock().unwrap();
    g.xfers.retain(|_, x| x.expires > Instant::now());
    g.xfers.insert(t, x);
    t
}

/// A transfer runs on its own connection: one T_XFER frame carrying the
/// single-use token, one reply frame, then raw file bytes.
async fn transfer(mut tls: Tls, st: Arc<State>, first: Msg) -> Res<()> {
    let token: Option<[u8; 16]> = first.get(F_TOKEN).and_then(|b| b.try_into().ok());
    let x = token.and_then(|t| st.inner.lock().unwrap().xfers.remove(&t)).filter(|x| x.expires > Instant::now());
    let Some(x) = x else {
        send_now(&mut tls, error(first.txn, ERR_DENIED, "That transfer ticket is not valid.")).await?;
        return Ok(());
    };
    let ok = Msg::new(T_XFER | T_OK, first.txn);
    let stall = Duration::from_secs(120);
    let mut buf = vec![0u8; 64 * 1024];
    match x.kind {
        XferKind::Download => {
            let mut f = tokio::fs::File::open(&x.path).await?;
            f.seek(io::SeekFrom::Start(x.offset)).await?;
            send_now(&mut tls, ok).await?;
            let mut left = x.size - x.offset;
            while left > 0 {
                let want = left.min(buf.len() as u64) as usize;
                let n = f.read(&mut buf[..want]).await?;
                if n == 0 {
                    break; // file shrank underneath us
                }
                timeout(stall, tls.write_all(&buf[..n])).await??;
                left -= n as u64;
            }
            tls.flush().await?;
            let _ = tls.shutdown().await;
        }
        XferKind::Upload { final_path } => {
            // 0644: uploads are never given an execute bit, and nothing on
            // the server ever opens them except to send the bytes back.
            let mut f = tokio::fs::OpenOptions::new().write(true).create(true).truncate(false).mode(0o644).open(&x.path).await?;
            f.set_len(x.offset).await?;
            f.seek(io::SeekFrom::Start(x.offset)).await?;
            send_now(&mut tls, ok).await?;
            let mut left = x.size - x.offset;
            while left > 0 {
                let want = left.min(buf.len() as u64) as usize;
                let n = timeout(stall, tls.read(&mut buf[..want])).await??;
                if n == 0 {
                    f.flush().await?;
                    return Err("upload interrupted; the partial file was kept for resume".into());
                }
                f.write_all(&buf[..n]).await?;
                left -= n as u64;
            }
            f.flush().await?;
            f.sync_all().await?;
            drop(f);
            let done = if final_path.exists() {
                error(0, ERR_EXISTS, "A file with that name appeared during the upload.")
            } else {
                tokio::fs::rename(&x.path, &final_path).await?;
                Msg::new(T_XFER | T_OK, 1)
            };
            send_now(&mut tls, done).await?;
            let _ = tls.shutdown().await;
        }
    }
    Ok(())
}

// ---------------------------------------------------------------- startup

fn load_json<T: for<'a> Deserialize<'a> + Default>(p: &Path) -> T {
    std::fs::read(p).ok().and_then(|d| serde_json::from_slice(&d).ok()).unwrap_or_default()
}

fn write_private(p: &Path, data: &[u8]) -> io::Result<()> {
    let mut f = std::fs::OpenOptions::new().write(true).create(true).truncate(true).mode(0o600).open(p)?;
    f.write_all(data)
}

fn fingerprint(cert: &[u8]) -> String {
    Sha256::digest(cert).iter().map(|b| format!("{b:02X}")).collect::<Vec<_>>().join(":")
}

/// Create the data folder on first use: config, certificate, shared folder.
fn init(dir: &Path) -> Res<Config> {
    std::fs::create_dir_all(dir.join("files"))?;
    let cfg_path = dir.join("config.toml");
    if !cfg_path.exists() {
        std::fs::write(&cfg_path, toml::to_string_pretty(&Config::default())?)?;
        println!("kodiakd: wrote {}", cfg_path.display());
    }
    let cfg: Config = toml::from_str(&std::fs::read_to_string(&cfg_path)?)?;
    if !dir.join("cert.der").exists() || !dir.join("key.der").exists() {
        let ck = rcgen::generate_simple_self_signed(vec!["kodiak".to_string()])?;
        write_private(&dir.join("cert.der"), ck.cert.der())?;
        write_private(&dir.join("key.der"), &ck.key_pair.serialize_der())?;
        println!("kodiakd: generated a new server certificate");
    }
    Ok(cfg)
}

fn read_password(prompt: &str) -> Res<String> {
    if let Ok(p) = std::env::var("KODIAK_PASSWORD") {
        return Ok(p);
    }
    let a = rpassword::prompt_password(prompt)?;
    let b = rpassword::prompt_password("Again: ")?;
    if a != b {
        return Err("the passwords do not match".into());
    }
    if a.len() < 8 {
        return Err("use at least 8 characters".into());
    }
    Ok(a)
}

fn user_command(dir: &Path, args: &[String]) -> Res<()> {
    let path = dir.join("accounts.json");
    let mut accounts: HashMap<String, Account> = load_json(&path);
    let name = args.get(1).map(|s| s.to_lowercase());
    match (args.first().map(String::as_str), name) {
        (Some("list"), _) => {
            let mut names: Vec<_> = accounts.iter().collect();
            names.sort_by(|a, b| a.0.cmp(b.0));
            for (n, a) in names {
                println!("{n:<24} perms=0x{:03x}{}", a.perms, if a.perms == P_ADMIN { " (admin)" } else { "" });
            }
        }
        (Some("add"), Some(n)) => {
            if n == "guest" || n.is_empty() || n.len() > 32 || n.chars().any(|c| c.is_control() || c.is_whitespace()) {
                return Err("that login name is not allowed".into());
            }
            if accounts.contains_key(&n) {
                return Err("that account already exists".into());
            }
            let mut perms = P_USER;
            let mut it = args[2..].iter();
            while let Some(a) = it.next() {
                match a.as_str() {
                    "--admin" => perms = P_ADMIN,
                    "--perms" => perms = parse_perms(it.next().ok_or("--perms needs a number")?)?,
                    other => return Err(format!("unknown option {other}").into()),
                }
            }
            let pw = read_password(&format!("Password for {n}: "))?;
            accounts.insert(n.clone(), Account { hash: hash_password(&pw), perms });
            println!("added {n}");
        }
        (Some("passwd"), Some(n)) => {
            let a = accounts.get_mut(&n).ok_or("no such account")?;
            a.hash = hash_password(&read_password(&format!("New password for {n}: "))?);
            println!("password changed for {n}");
        }
        (Some("perms"), Some(n)) => {
            let a = accounts.get_mut(&n).ok_or("no such account")?;
            a.perms = parse_perms(args.get(2).ok_or("give a permission number")?)?;
            println!("permissions changed for {n}");
        }
        (Some("del"), Some(n)) => {
            accounts.remove(&n).ok_or("no such account")?;
            println!("deleted {n}");
        }
        _ => return Err("usage: kodiakd user list | add NAME [--admin] [--perms N] | passwd NAME | perms NAME N | del NAME".into()),
    }
    write_private(&path, &serde_json::to_vec_pretty(&accounts)?)?;
    Ok(())
}

fn parse_perms(s: &str) -> Res<u32> {
    let v = if let Some(h) = s.strip_prefix("0x") { u32::from_str_radix(h, 16)? } else { s.parse()? };
    Ok(v & P_ADMIN)
}

async fn run(dir: PathBuf, cfg: Config) -> Res<()> {
    let cert = std::fs::read(dir.join("cert.der"))?;
    let key = std::fs::read(dir.join("key.der"))?;
    let fp = fingerprint(&cert);
    #[allow(deprecated)]
    let provider = Arc::new(rustls::crypto::ring::default_provider());
    let tls = rustls::ServerConfig::builder_with_provider(provider)
        .with_protocol_versions(&[&rustls::version::TLS13])?
        .with_no_client_auth()
        .with_single_cert(
            vec![rustls::pki_types::CertificateDer::from(cert)],
            rustls::pki_types::PrivateKeyDer::Pkcs8(key.into()),
        )?;
    let acceptor = TlsAcceptor::from(Arc::new(tls));

    let news: Vec<Post> = load_json(&dir.join("news.json"));
    let accounts: HashMap<String, Account> = load_json(&dir.join("accounts.json"));
    if accounts.is_empty() {
        println!("kodiakd: no accounts yet. Create one with: kodiakd user add NAME --admin");
    }
    let inner = Inner { next_post: news.iter().map(|p| p.id).max().unwrap_or(0), news, accounts, ..Default::default() };
    let st = Arc::new(State { root: dir.join("files").canonicalize()?, dir, cfg: cfg.clone(), inner: Mutex::new(inner) });

    let listener = TcpListener::bind((cfg.bind.as_str(), cfg.port)).await?;
    println!("kodiakd: \"{}\" listening on {}:{}", cfg.name, cfg.bind, cfg.port);
    println!("kodiakd: sharing {}", st.root.display());
    println!("kodiakd: certificate fingerprint (SHA-256):\n  {fp}");

    let live = Arc::new(tokio::sync::Semaphore::new(cfg.max_users * 4 + 16));
    loop {
        tokio::select! {
            _ = tokio::signal::ctrl_c() => {
                println!("kodiakd: shutting down");
                return Ok(());
            }
            acc = listener.accept() => {
                let Ok((tcp, addr)) = acc else { continue };
                let Ok(permit) = live.clone().try_acquire_owned() else { continue };
                let (a, s) = (acceptor.clone(), st.clone());
                tokio::spawn(async move {
                    handle(tcp, addr, a, s).await;
                    drop(permit);
                });
            }
        }
    }
}

fn main() {
    let mut args: Vec<String> = std::env::args().skip(1).collect();
    let mut dir = std::env::var("KODIAK_DATA").map(PathBuf::from).unwrap_or_else(|_| {
        PathBuf::from(std::env::var("HOME").unwrap_or_else(|_| ".".into())).join(".kodiakd")
    });
    if args.first().map(String::as_str) == Some("--data") && args.len() >= 2 {
        dir = PathBuf::from(&args[1]);
        args.drain(..2);
    }
    let result: Res<()> = (|| match args.first().map(String::as_str) {
        None | Some("run") => {
            let cfg = init(&dir)?;
            tokio::runtime::Runtime::new()?.block_on(run(dir.clone(), cfg))
        }
        Some("init") => init(&dir).map(|_| println!("kodiakd: data folder ready at {}", dir.display())),
        Some("user") => {
            init(&dir)?;
            user_command(&dir, &args[1..])
        }
        Some("fingerprint") => {
            init(&dir)?;
            println!("{}", fingerprint(&std::fs::read(dir.join("cert.der"))?));
            Ok(())
        }
        _ => {
            println!("kodiakd {} - Kodiak server\n\nusage: kodiakd [--data DIR] [run | init | fingerprint | user ...]\n\n  run          start the server (default)\n  init         create the data folder and certificate\n  fingerprint  print the certificate fingerprint clients will see\n  user list | add NAME [--admin] [--perms N] | passwd NAME | perms NAME N | del NAME\n\nData folder: --data DIR, or $KODIAK_DATA, or ~/.kodiakd", env!("CARGO_PKG_VERSION"));
            Ok(())
        }
    })();
    if let Err(e) = result {
        eprintln!("kodiakd: {e}");
        std::process::exit(1);
    }
}
