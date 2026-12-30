//! kodiakd: the Kodiak server. Chat, private messages, file sharing and a
//! threaded news board over TLS 1.3 with a pinned self-signed certificate.
mod backup;
mod moderation;
mod more;
mod proto;
mod sounds;
mod udp;
mod web;

use proto::*;
use rand::RngCore;
use serde::{Deserialize, Serialize};
use sha2::{Digest, Sha256};
use std::collections::{HashMap, VecDeque};
use std::io::{self, Write};
use std::net::{IpAddr, SocketAddr};
use std::os::unix::fs::{OpenOptionsExt, PermissionsExt};
use std::path::{Path, PathBuf};
use std::sync::{Arc, Mutex, RwLock};
use std::time::{Duration, Instant, SystemTime, UNIX_EPOCH};
use tokio::io::{AsyncRead, AsyncReadExt, AsyncSeekExt, AsyncWrite, AsyncWriteExt};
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
    /// Shown next to the name in tracker listings.
    description: String,
    /// Trackers to announce this server on, as "host:port".
    trackers: Vec<String>,
    /// Address clients should use, if it is not the one the tracker sees.
    public_host: String,
    /// Sent to trackers that ask for one; required from servers when this instance runs as a tracker.
    tracker_password: String,
    /// Port used by `kodiakd tracker`.
    tracker_port: u16,
    /// Let users show their own profile picture.
    allow_pictures: bool,
    /// Let users talk in rooms.
    allow_voice: bool,
    /// Let users play music into rooms.
    allow_music: bool,
    /// Lines of main-chat history kept for people who join later (0 = none).
    history_lines: usize,
    /// "closed", "open" (anyone may create an account) or "approval"
    /// (new accounts wait for an administrator).
    registration: String,
    /// Megabytes each account may upload in total (0 = no limit).
    upload_quota_mb: u64,
    /// Special folders: mode "dropbox" (upload only) or "readonly", and
    /// expire_days to delete files that many days after they arrived.
    folders: Vec<FolderRule>,
    /// Shown to everyone when they connect (rules, news); empty for none.
    welcome: String,
    /// Nobody may do anything until they have agreed to the welcome text.
    require_agreement: bool,
    /// Let users put small pictures into chat.
    allow_chat_pictures: bool,
    /// Speed limit for each download and upload, in kilobytes a second (0 = none).
    download_kbps: u64,
    upload_kbps: u64,
    /// Seconds each person must wait between lines in the main chat (0 = none).
    slow_seconds: u32,
    /// Words starred out in chat, separated by commas or spaces; "word*" also catches longer ones.
    blocked_words: String,
    /// Offer voice over UDP on the same port number (less delay on poor links).
    udp_voice: bool,
    /// Largest file one person may send to another, in megabytes (0 = none).
    drop_mb: u64,
    /// How many daily backups to keep in the backups folder (0 = make none).
    backup_keep: u32,
    /// Port of the built-in browser client (0 = off).
    web_port: u16,
    /// Certificate and key (PEM files) for the browser client; empty to use the server's own.
    web_cert: String,
    web_key: String,
}

/// Settings in the file that are not known, or stand in the wrong place. The
/// usual way to get one is to add a line at the very end, which puts it
/// inside the last [[folders]] section.
fn unknown_settings(text: &str) -> Vec<String> {
    let Ok(file) = text.parse::<toml::Table>() else { return Vec::new() };
    let known = toml::Table::try_from(Config::default()).unwrap_or_default();
    let mut out: Vec<String> = file.keys().filter(|k| !known.contains_key(*k) && *k != "folders").cloned().collect();
    for f in file.get("folders").and_then(|f| f.as_array()).into_iter().flatten().filter_map(|f| f.as_table()) {
        for k in f.keys().filter(|k| !["path", "mode", "expire_days"].contains(&k.as_str())) {
            out.push(if known.contains_key(k) { format!("{k} (move it above the first [[folders]])") } else { format!("{k} (in [[folders]])") });
        }
    }
    out
}

#[derive(Serialize, Deserialize, Clone, Default)]
#[serde(default)]
struct FolderRule {
    path: String,
    mode: String,
    expire_days: u32,
}

#[derive(PartialEq, Clone, Copy)]
enum Mode {
    Normal,
    DropBox,
    ReadOnly,
}

#[derive(Serialize, Deserialize, Clone, Default)]
#[serde(default)]
struct Line {
    time: u64,
    emote: bool,
    nick: String,
    text: String,
    /// Number used to edit, delete and answer this line (0 = from before 0.7).
    id: u64,
    /// Who wrote it: see State::person().
    by: String,
    edited: bool,
    reply_to: u64,
    /// The start of the line this one answers, as "nick: text".
    quote: String,
}

fn line_blob(l: &Line) -> Vec<u8> {
    let mut b = Vec::with_capacity(11 + l.nick.len() + l.text.len());
    b.extend_from_slice(&l.time.to_be_bytes());
    b.push(l.emote as u8);
    b.extend_from_slice(&(l.nick.len() as u16).to_be_bytes());
    b.extend_from_slice(l.nick.as_bytes());
    b.extend_from_slice(l.text.as_bytes());
    b
}

#[derive(Serialize, Deserialize, Clone)]
struct Mail {
    from: String,
    time: u64,
    text: String,
    /// A private message (0.8) rather than a note left for a member.
    #[serde(default)]
    pm: bool,
    /// The sender's name and key at the time.
    #[serde(default)]
    nick: String,
    #[serde(default)]
    key: String,
    /// The encrypted message, in hex, and the key it was encrypted for.
    #[serde(default)]
    sealed: String,
    #[serde(default)]
    to_key: String,
    /// It carries a file.
    #[serde(default)]
    file: bool,
}

#[derive(Serialize, Deserialize, Clone)]
struct Ban {
    ip: String,
    login: String,
    nick: String,
    reason: String,
    by: String,
    time: u64,
}

/// "a//b/" and "a/b" are the same folder.
fn norm(path: &str) -> String {
    path.split('/').filter(|p| !p.is_empty()).collect::<Vec<_>>().join("/")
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
            description: String::new(),
            trackers: Vec::new(),
            public_host: String::new(),
            tracker_password: String::new(),
            tracker_port: 10701,
            allow_pictures: true,
            allow_voice: true,
            allow_music: true,
            history_lines: 100,
            registration: "closed".into(),
            upload_quota_mb: 0,
            folders: Vec::new(),
            welcome: String::new(),
            require_agreement: false,
            allow_chat_pictures: true,
            download_kbps: 0,
            upload_kbps: 0,
            slow_seconds: 0,
            blocked_words: String::new(),
            udp_voice: true,
            drop_mb: 200,
            backup_keep: 7,
            web_port: 0,
            web_cert: String::new(),
            web_key: String::new(),
        }
    }
}

#[derive(Serialize, Deserialize, Clone)]
struct Account {
    hash: String,
    perms: u32,
    /// Registered by its owner and not yet approved by an administrator.
    #[serde(default)]
    pending: bool,
    /// A line about themselves, shown when someone looks them up.
    #[serde(default)]
    about: String,
    /// Keys that can log in to this account instead of the password.
    #[serde(default)]
    keys: Vec<LoginKey>,
    /// The key private messages to them are encrypted for, in hex: the one
    /// their program had the last time they were here.
    #[serde(default)]
    pubkey: String,
}

#[derive(Serialize, Deserialize, Clone)]
struct LoginKey {
    /// Ed25519 public key, in hex.
    key: String,
    name: String,
    added: u64,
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
    login: String,
    ip: IpAddr,
    nick: String,
    icon: u16,
    avatar: Option<Arc<Vec<u8>>>,
    perms: u32,
    tx: mpsc::Sender<Arc<Vec<u8>>>,
    kick: Arc<Notify>,
    /// When this user last set off a sound in chat.
    last_sound: Option<Instant>,
    away: bool,
    about: String,
    /// Has accepted the welcome text (always true when none is required).
    agreed: bool,
    since: u64,
    last_active: Instant,
    last_typing: Option<Instant>,
    last_picture: Option<Instant>,
    /// When they last wrote, per room, for slow mode.
    last_chat: HashMap<u32, Instant>,
    /// Whiteboard strokes sent in the current second.
    draws: (Instant, u32),
    /// What they said in the last few seconds, to stop floods.
    said: (Instant, u32),
    /// Their X25519 key for encrypted private messages, if their client has one.
    pubkey: Option<Vec<u8>>,
    udp: Option<udp::Peer>,
    voice_seq: u16,
}

/// One question put to a room (or the main chat), with the votes so far.
struct Poll {
    by: u32,
    by_nick: String,
    question: String,
    options: Vec<String>,
    /// voter (account name, or "#id" for a guest) -> option
    votes: HashMap<String, usize>,
    closed: bool,
}

fn poll_fields(mut m: Msg, room: u32, p: &Poll) -> Msg {
    m = m.u32(F_ROOM_ID, room).u32(F_USER_ID, p.by).str(F_NICK, &p.by_nick).str(F_TEXT, &p.question).u32(F_FLAGS, if p.closed { FL_CLOSED } else { 0 });
    for (i, o) in p.options.iter().enumerate() {
        let n = p.votes.values().filter(|v| **v == i).count() as u32;
        let mut b = n.to_be_bytes().to_vec();
        b.extend_from_slice(o.as_bytes());
        m = m.bytes(F_OPTION, b);
    }
    m
}

fn user_flags(s: &Session) -> u32 {
    if s.away { UF_AWAY } else { 0 }
}

/// A JOIN or CHANGE event for a user. FLAGS rides beside the USER blob so
/// that older clients, which do not know it, still read the blob.
fn user_event(ty: u16, id: u32, s: &Session) -> Msg {
    Msg::new(ty, 0).bytes(F_USER, user_blob(id, s)).u32(F_FLAGS, user_flags(s))
}

struct Room {
    name: String,
    members: Vec<u32>,
    password: Option<String>,
    topic: String,
    history: VecDeque<Line>,
    /// Who is playing music here and what; one person at a time.
    music: Option<(u32, String)>,
    music_seen: Instant,
    poll: Option<Poll>,
    /// Whoever runs the room: see State::person().
    owner: String,
    slow: u32,
    /// People put out of the room, and until when they stay out.
    out: HashMap<String, Instant>,
    /// Whiteboard strokes, oldest first, and their total size.
    board: VecDeque<Arc<Vec<u8>>>,
    board_bytes: usize,
    /// Stays when everyone has left, and through restarts.
    keep: bool,
    /// The drawing game, while one is going on.
    guess: Option<more::Guess>,
}

impl Room {
    fn empty() -> Room {
        Room { name: String::new(), members: Vec::new(), password: None, topic: String::new(), history: VecDeque::new(), music: None, music_seen: Instant::now(), poll: None,
            owner: String::new(), slow: 0, out: HashMap::new(), board: VecDeque::new(), board_bytes: 0, keep: false, guess: None }
    }
}

fn asset_blob(kind: u8, name: &str, time: u64) -> Vec<u8> {
    let mut b = vec![kind];
    b.extend_from_slice(&time.to_be_bytes());
    b.extend_from_slice(name.as_bytes());
    b
}

fn asset_dir(kind: u8) -> (&'static str, &'static str) {
    if kind == KIND_EMOJI { ("emoji", "rgba") } else { ("sounds", "pcm") }
}

fn valid_asset_name(n: &str) -> bool {
    !n.is_empty() && n.len() <= 24 && n.bytes().all(|c| c.is_ascii_lowercase() || c.is_ascii_digit() || c == b'_')
}

/// Emoji and sounds live as plain files in the data folder.
/// (kind, name) -> (when it was added, its bytes)
type Assets = HashMap<(u8, String), (u64, Arc<Vec<u8>>)>;

fn load_assets(dir: &Path) -> Assets {
    let mut out = HashMap::new();
    for kind in [KIND_EMOJI, KIND_SOUND] {
        let (sub, ext) = asset_dir(kind);
        let Ok(rd) = std::fs::read_dir(dir.join(sub)) else { continue };
        for e in rd.flatten() {
            let p = e.path();
            let (Some(stem), Some(x)) = (p.file_stem().and_then(|s| s.to_str()), p.extension().and_then(|s| s.to_str())) else { continue };
            let Ok(data) = std::fs::read(&p) else { continue };
            let ok = match kind {
                KIND_EMOJI => data.len() == AVATAR_BYTES,
                _ => !data.is_empty() && data.len() & 1 == 0 && data.len() <= SOUND_MAX_BYTES,
            };
            if x != ext || !valid_asset_name(stem) || !ok {
                continue;
            }
            let time = p.metadata().ok().and_then(|m| m.modified().ok()).and_then(|t| t.duration_since(UNIX_EPOCH).ok()).map(|d| d.as_secs()).unwrap_or(0);
            out.insert((kind, stem.to_string()), (time, Arc::new(data)));
        }
    }
    out
}

fn room_blob(id: u32, r: &Room) -> Vec<u8> {
    let mut b = Vec::with_capacity(8 + r.name.len());
    b.extend_from_slice(&id.to_be_bytes());
    let locked = if r.password.is_some() { FLAG_TOP } else { 0 };
    b.extend_from_slice(&(r.members.len() as u32 | locked).to_be_bytes());
    b.extend_from_slice(r.name.as_bytes());
    b
}

enum XferKind {
    Download,
    Upload { final_path: PathBuf },
}

struct Xfer {
    who: String,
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
    uploading: std::collections::HashSet<PathBuf>,
    history: VecDeque<Line>,
    history_dirty: bool,
    mail: HashMap<String, Vec<Mail>>,
    bans: Vec<Ban>,
    log: VecDeque<Line>,
    usage: HashMap<String, u64>,
    comments: HashMap<String, String>,
    regs: HashMap<IpAddr, (u32, Instant)>,
    assets: Assets,
    rooms: HashMap<u32, Room>,
    next_room: u32,
    /// Recent failed logins, per address and account name.
    fails: HashMap<(IpAddr, String), (u32, Instant)>,
    /// The poll in the main chat, if any.
    poll: Option<Poll>,
    next_msg: u64,
    /// Who may not speak, where (0 = everywhere) and until when.
    mutes: HashMap<(u32, String), Instant>,
    /// UDP voice: packet id -> user.
    udp_ids: HashMap<u64, u32>,
    invites: HashMap<String, more::Invite>,
    /// Files waiting for one person.
    drops: HashMap<[u8; 16], more::Parcel>,
    /// Permanent rooms have changed since they were saved; save them now.
    rooms_dirty: bool,
    rooms_now: bool,
}

struct State {
    /// Settings can be changed while running, so readers take a snapshot.
    cfgs: RwLock<Arc<Config>>,
    dir: PathBuf,
    root: PathBuf,
    inner: Mutex<Inner>,
    /// Different every time the server starts, so that a guest's number
    /// from an earlier run is never mistaken for a new guest's.
    boot: u64,
    udp: Option<tokio::net::UdpSocket>,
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
    fn cfg(&self) -> Arc<Config> {
        self.cfgs.read().unwrap().clone()
    }

    /// Who someone is, for things that belong to a person: their account
    /// name, or for a guest a number that is never used again.
    fn person(&self, login: &str, id: u32) -> String {
        if login.is_empty() { format!("#{id}@{:x}", self.boot) } else { login.to_string() }
    }

    fn save_history(&self, g: &Inner) {
        let keep = self.cfg().history_lines;
        let lines: Vec<&Line> = g.history.iter().skip(g.history.len().saturating_sub(keep)).collect();
        self.save_json("history.json", &lines);
    }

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

    /// Note something for the administrators: kept in memory for the
    /// client's Server Log window and appended to server.log.
    fn log(&self, g: &mut Inner, text: String) {
        println!("kodiakd: {text}");
        if let Ok(mut f) = std::fs::OpenOptions::new().append(true).create(true).mode(0o600).open(self.dir.join("server.log")) {
            let _ = writeln!(f, "{} {}", now(), text);
        }
        g.log.push_back(Line { time: now(), text, ..Default::default() });
        while g.log.len() > 500 {
            g.log.pop_front();
        }
    }

    /// The rule for a folder (or a file inside it): the longest matching path wins.
    fn mode(&self, rel: &str) -> Mode {
        let rel = norm(rel).to_lowercase();
        let mut best = (0usize, Mode::Normal);
        for r in &self.cfg().folders {
            let p = norm(&r.path).to_lowercase();
            if p.is_empty() || !(rel == p || rel.starts_with(&format!("{p}/"))) || p.len() < best.0 {
                continue;
            }
            best = (p.len(), match r.mode.as_str() {
                "dropbox" => Mode::DropBox,
                "readonly" => Mode::ReadOnly,
                _ => Mode::Normal,
            });
        }
        best.1
    }

    fn send_to(inner: &Inner, msg: &Msg, ids: &[u32]) {
        let data = Arc::new(msg.encode());
        for id in ids {
            if let Some(s) = inner.users.get(id) {
                if s.tx.try_send(data.clone()).is_err() {
                    s.kick.notify_one();
                }
            }
        }
    }

    /// Take a user out of a room. An empty room closes.
    fn leave_room(inner: &mut Inner, room: u32, user: u32) {
        let Some(r) = inner.rooms.get_mut(&room) else { return };
        let before = r.members.len();
        r.members.retain(|m| *m != user);
        if r.members.len() == before {
            return;
        }
        if r.members.is_empty() && !r.keep {
            inner.rooms.remove(&room);
            State::broadcast(inner, &Msg::new(E_ROOM_CLOSED, 0).u32(F_ROOM_ID, room), None, 0);
        } else {
            if r.music.as_ref().map(|m| m.0) == Some(user) {
                r.music = None;
                let members = r.members.clone();
                State::send_to(inner, &Msg::new(E_MUSIC_INFO, 0).u32(F_ROOM_ID, room).u32(F_USER_ID, user).str(F_TEXT, ""), &members);
            }
            moderation::pass_on(inner, room, user);
            let r = &inner.rooms[&room];
            State::send_to(inner, &Msg::new(E_ROOM_LEAVE, 0).u32(F_ROOM_ID, room).u32(F_USER_ID, user), &r.members);
            State::broadcast(inner, &Msg::new(E_ROOM_CHANGE, 0).bytes(F_ROOM, room_blob(room, r)), None, 0);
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

/// Anything a session or a transfer can run over: TLS, or the inside end
/// of a browser's WebSocket.
trait Stream: AsyncRead + AsyncWrite + Unpin + Send + 'static {}
impl<T: AsyncRead + AsyncWrite + Unpin + Send + 'static> Stream for T {}

async fn handle(tcp: TcpStream, addr: SocketAddr, acceptor: TlsAcceptor, st: Arc<State>) {
    let _ = tcp.set_nodelay(true);
    let Ok(Ok(tls)) = timeout(Duration::from_secs(10), acceptor.accept(tcp)).await else { return };
    // A value only the two ends of this very connection can know: a login
    // by key signs it, so a signature is worthless anywhere else.
    let binding = tls.get_ref().1.export_keying_material([0u8; 32], b"EXPORTER-kodiak-login", None).ok();
    serve(tls, addr, binding, st).await;
}

async fn serve<S: Stream>(mut tls: S, addr: SocketAddr, binding: Option<[u8; 32]>, st: Arc<State>) {
    let Ok(Ok(first)) = timeout(Duration::from_secs(20), read_frame(&mut tls)).await else { return };
    match first.ty {
        T_LOGIN => session(tls, addr, binding, st, first).await,
        T_REGISTER => {
            let reply = register(&st, addr, &first).await;
            let _ = send_now(&mut tls, reply).await;
            let _ = tls.shutdown().await;
        }
        T_XFER => {
            if let Err(e) = transfer(tls, st, first).await {
                eprintln!("kodiakd: transfer from {addr} ended: {e}");
            }
        }
        _ => {}
    }
}

/// A ban names an address and, when the person had one, an account.
/// Administrators are never caught by an address ban, so banning someone
/// on your own network cannot lock you out of your own server.
fn is_banned(g: &Inner, ip: IpAddr, login: &str) -> bool {
    let ip = ip.to_string();
    let admin = g.accounts.get(login).map(|a| a.perms & P_ACCOUNTS != 0).unwrap_or(false);
    g.bans.iter().any(|b| (b.ip == ip && !admin) || (!login.is_empty() && b.login == login))
}

/// Create an account for whoever asks, if the server allows that.
async fn register(st: &Arc<State>, addr: SocketAddr, m: &Msg) -> Msg {
    let fail = |code: u16, text: &str| error(m.txn, code, text);
    let invite = m.get_str(F_INVITE).filter(|c| !c.trim().is_empty()).unwrap_or("").to_string();
    let open = match st.cfg().registration.as_str() {
        _ if !invite.is_empty() => true,
        "open" => true,
        "approval" => false,
        _ => return fail(ERR_DENIED, "This server does not let you create your own account. Ask its administrator."),
    };
    let name = clean_line(m.get_str(F_LOGIN).unwrap_or(""), 32).to_lowercase();
    let pw = m.get_str(F_PASSWORD).unwrap_or("").to_string();
    if !valid_login(&name) || name.chars().any(|c| !(c.is_alphanumeric() || "-_.".contains(c))) {
        return fail(ERR_BAD_REQUEST, "Use letters, digits, dash, dot or underscore for the login name.");
    }
    if pw.len() < 8 {
        return fail(ERR_BAD_REQUEST, "Use a password of at least 8 characters.");
    }
    {
        let mut g = st.inner.lock().unwrap();
        if is_banned(&g, addr.ip(), "") {
            return fail(ERR_DENIED, "You are banned from this server.");
        }
        if g.accounts.contains_key(&name) {
            return fail(ERR_EXISTS, "That login name is taken.");
        }
        if !invite.is_empty() && !more::use_invite(&mut g, &invite, false) {
            return fail(ERR_DENIED, "That invite is not valid any more. Ask for a new one.");
        }
        g.regs.retain(|_, (_, t)| t.elapsed() < Duration::from_secs(3600));
        let e = g.regs.entry(addr.ip()).or_insert((0, Instant::now()));
        if e.0 >= 3 {
            return fail(ERR_FULL, "Too many new accounts from your address. Try again later.");
        }
        e.0 += 1;
    }
    let hash = tokio::task::spawn_blocking(move || hash_password(&pw)).await.unwrap_or_default();
    if hash.is_empty() {
        return fail(ERR_INTERNAL, "Could not create the account.");
    }
    let mut g = st.inner.lock().unwrap();
    if g.accounts.contains_key(&name) || g.accounts.len() >= 5000 {
        return fail(ERR_EXISTS, "That login name is taken.");
    }
    if !invite.is_empty() {
        if !more::use_invite(&mut g, &invite, true) {
            return fail(ERR_DENIED, "That invite is not valid any more. Ask for a new one.");
        }
        st.save_json("invites.json", &g.invites);
    }
    g.accounts.insert(name.clone(), Account { hash, perms: P_USER, pending: !open, about: String::new(), keys: Vec::new(), pubkey: String::new() });
    st.save_json("accounts.json", &g.accounts);
    st.log(&mut g, format!("{name} registered from {}{}", addr.ip(), if !invite.is_empty() { " with an invite" } else if open { "" } else { " (waiting for approval)" }));
    Msg::new(T_REGISTER | T_OK, m.txn).str(F_TEXT, if open {
        "Your account is ready. You can log in now."
    } else {
        "Your account was created. An administrator has to approve it before you can log in."
    })
}

async fn send_now<S: Stream>(tls: &mut S, m: Msg) -> io::Result<()> {
    tls.write_all(&m.encode()).await?;
    tls.flush().await
}

async fn session<S: Stream>(mut tls: S, addr: SocketAddr, binding: Option<[u8; 32]>, st: Arc<State>, first: Msg) {
    let txn = first.txn;
    if first.get_u16(F_VERSION) != Some(VERSION) {
        let _ = send_now(&mut tls, error(txn, ERR_BAD_REQUEST, "This server speaks a different protocol version.")).await;
        return;
    }
    let mut login = clean_line(first.get_str(F_LOGIN).unwrap_or(""), 32).to_lowercase();
    if login == "guest" {
        login.clear(); // every guest is a separate person, whatever they typed
    }
    let password = first.get_str(F_PASSWORD).unwrap_or("").to_string();

    // Too many recent failures from this address: refuse without checking.
    let blocked = {
        let mut g = st.inner.lock().unwrap();
        g.fails.retain(|_, (_, t)| t.elapsed() < Duration::from_secs(300));
        g.fails.get(&(addr.ip(), login.clone())).map(|f| f.0 >= 5).unwrap_or(false)
    };
    if blocked {
        let _ = send_now(&mut tls, error(txn, ERR_AUTH, "Too many failed logins. Try again in a few minutes.")).await;
        return;
    }
    let (banned, pending) = {
        let g = st.inner.lock().unwrap();
        (is_banned(&g, addr.ip(), &login), g.accounts.get(&login).map(|a| a.pending).unwrap_or(false))
    };
    if banned || pending {
        let why = if banned { "You are banned from this server." } else { "Your account is waiting for an administrator's approval." };
        let _ = send_now(&mut tls, error(txn, ERR_DENIED, why)).await;
        return;
    }

    let perms = if login.is_empty() {
        if st.cfg().allow_guest { Some(P_GUEST) } else { None }
    } else {
        let acct = st.inner.lock().unwrap().accounts.get(&login).cloned();
        match acct {
            Some(a) if first.get(F_SIGNATURE).is_some() => key_login_ok(&a, &login, binding, &first).then_some(a.perms),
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
            if g.fails.len() > 10000 {
                g.fails.clear(); // someone is spraying names; do not let the table grow without bound
            }
            let e = g.fails.entry((addr.ip(), login.clone())).or_insert((0, Instant::now()));
            e.0 += 1;
            e.1 = Instant::now();
        }
        tokio::time::sleep(Duration::from_millis(1500)).await;
        let why = if first.get(F_SIGNATURE).is_some() { "That key does not open this account." } else { "Wrong login or password." };
        let _ = send_now(&mut tls, error(txn, ERR_AUTH, why)).await;
        return;
    };

    // Getting the password right wipes the slate for that account, so one
    // typo does not count against the next few logins.
    st.inner.lock().unwrap().fails.remove(&(addr.ip(), login.clone()));
    let mut nick = clean_line(first.get_str(F_NICK).unwrap_or(""), 32);
    if nick.is_empty() {
        nick = if login.is_empty() { "guest".into() } else { login.clone() };
    }
    let avatar = first.get(F_AVATAR).filter(|a| st.cfg().allow_pictures && a.len() == AVATAR_BYTES).map(|a| Arc::new(a.to_vec()));
    let icon = match (&avatar, first.get_u16(F_ICON).unwrap_or(0)) {
        (Some(_), _) => ICON_CUSTOM,
        (None, ICON_CUSTOM) => 0,
        (None, i) => i,
    };
    let pubkey = first.get(F_PUBKEY).filter(|k| k.len() == 32).map(|k| k.to_vec());
    let (tx, mut rx) = mpsc::channel::<Arc<Vec<u8>>>(512);
    let kick = Arc::new(Notify::new());
    let cfg = st.cfg();
    let has_welcome = !cfg.welcome.trim().is_empty();
    let must_agree = has_welcome && cfg.require_agreement;

    let id = {
        let mut g = st.inner.lock().unwrap();
        if g.users.len() >= st.cfg().max_users {
            None
        } else {
            g.next_id += 1;
            let id = g.next_id;
            nick = unique_nick(&g, id, &login, nick);
            let about = g.accounts.get(&login).map(|a| a.about.clone()).unwrap_or_default();
            let s = Session { login: login.clone(), ip: addr.ip(), nick: nick.clone(), icon, avatar: avatar.clone(), perms, tx: tx.clone(), kick: kick.clone(), last_sound: None,
                away: false, about, agreed: !must_agree, since: now(), last_active: Instant::now(), last_typing: None, last_picture: None,
                last_chat: HashMap::new(), draws: (Instant::now(), 0), said: (Instant::now(), 0), pubkey, udp: None, voice_seq: 0 };
            let ev = user_event(E_USER_JOIN, id, &s);
            State::broadcast(&g, &ev, None, 0);
            g.users.insert(id, s);
            Some(id)
        }
    };
    let Some(id) = id else {
        let _ = send_now(&mut tls, error(txn, ERR_FULL, "The server is full.")).await;
        return;
    };
    {
        let mut g = st.inner.lock().unwrap();
        st.log(&mut g, format!("{nick} ({}) joined from {}", if login.is_empty() { "guest" } else { &login }, addr.ip()));
    }

    let hello = Msg::new(T_LOGIN | T_OK, txn)
        .u16(F_VERSION, VERSION)
        .str(F_SERVER_NAME, &st.cfg().name)
        .str(F_MOTD, &st.cfg().motd)
        .u32(F_USER_ID, id)
        .u32(F_PERMS, perms)
        .u32(F_FLAGS, if has_welcome { FL_WELCOME } else { 0 } | if must_agree { FL_MUST_AGREE } else { 0 })
        .str(F_NICK, &nick);
    let _ = tx.try_send(Arc::new(hello.encode()));
    if !login.is_empty() {
        // messages left while this account was away
        let mut g = st.inner.lock().unwrap();
        let key = g.users.get(&id).and_then(|s| s.pubkey.as_deref().map(hex));
        if let (Some(k), Some(a)) = (key, g.accounts.get_mut(&login)) {
            if a.pubkey != k {
                a.pubkey = k;
                st.save_json("accounts.json", &g.accounts);
            }
        }
        more::deliver(&st, &mut g, &login, id);
    }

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
    let (mut voice_window, mut voice_count) = (Instant::now(), 0u32);
    loop {
        let frame = tokio::select! {
            _ = kick.notified() => break,
            r = timeout(Duration::from_secs(300), read_frame(&mut rd)) => match r {
                Ok(Ok(m)) => m,
                _ => break,
            },
        };
        // Permissions can change while someone is connected, so they are
        // looked up for every request.
        let Some(perms) = st.inner.lock().unwrap().users.get(&id).map(|s| s.perms) else { break };
        // Until the welcome text is accepted (when the server asks for
        // that) a session can read it, accept it, and nothing else.
        if must_agree && !matches!(frame.ty, T_PING | T_BANNER_GET | T_AGREE) {
            let agreed = st.inner.lock().unwrap().users.get(&id).map(|s| s.agreed).unwrap_or(false);
            if !agreed {
                if !matches!(frame.ty, T_VOICE | T_MUSIC | T_TYPING) {
                    let e = error(frame.txn, ERR_DENIED, "Read and accept this server's welcome text first.");
                    if tx.send(Arc::new(e.encode())).await.is_err() {
                        break;
                    }
                }
                continue;
            }
        }
        if frame.ty == T_TYPING {
            typing(&st, id, perms, &frame);
            continue;
        }
        if frame.ty == T_VOICE || frame.ty == T_MUSIC {
            // Sound is fire-and-forget: no reply, and it is dropped rather
            // than queued when the sender floods or a listener falls behind.
            if voice_window.elapsed() > Duration::from_secs(1) {
                voice_window = Instant::now();
                voice_count = 0;
            }
            voice_count += 1;
            let allowed = if frame.ty == T_VOICE { st.cfg().allow_voice } else { st.cfg().allow_music };
            if allowed && voice_count <= 140 {
                relay_audio(&st, id, perms, &frame);
            }
            continue;
        }
        let txn = frame.txn;
        let reply = match dispatch(&st, id, perms, &author, &login, &frame) {
            Ok(m) => m,
            Err((code, text)) => error(txn, code, &text),
        };
        // who runs a room, and how slow it is, follow the answer to joining it
        let joined = if frame.ty == T_ROOM_JOIN && reply.ty != T_ERROR { frame.get_u32(F_ROOM_ID) } else { None };
        if reply.ty != T_ERROR && matches!(frame.ty, T_CHAT_SEND | T_CHAT_EDIT | T_CHAT_DELETE | T_ROOM_TOPIC | T_ROOM_SET | T_ROOM_OWNER | T_DRAW | T_DRAW_CLEAR) && frame.get_u32(F_ROOM_ID).unwrap_or(0) != 0 {
            st.inner.lock().unwrap().rooms_dirty = true;
        }
        if tx.send(Arc::new(reply.encode())).await.is_err() {
            break;
        }
        if let Some(room) = joined {
            let g = st.inner.lock().unwrap();
            if g.rooms.contains_key(&room) {
                State::send_to(&g, &moderation::room_info(&st, &g, room), &[id]);
            }
        }
    }

    {
        let mut g = st.inner.lock().unwrap();
        let mine: Vec<u32> = g.rooms.iter().filter(|(_, r)| r.members.contains(&id)).map(|(k, _)| *k).collect();
        for room in mine {
            State::leave_room(&mut g, room, id);
        }
        if let Some(p) = g.users.remove(&id).and_then(|s| s.udp) {
            g.udp_ids.remove(&p.id);
        }
        State::broadcast(&g, &Msg::new(E_USER_LEAVE, 0).u32(F_USER_ID, id), None, 0);
    }
    drop(tx);
    let _ = timeout(Duration::from_secs(5), writer).await;
    let mut g = st.inner.lock().unwrap();
    st.log(&mut g, format!("{nick} left"));
}

/// "X is typing": told to the room, the main chat (room 0) or one person,
/// at most once a second per sender, and never answered.
fn typing(st: &Arc<State>, id: u32, perms: u32, m: &Msg) {
    let mut g = st.inner.lock().unwrap();
    let Some(s) = g.users.get_mut(&id) else { return };
    if s.last_typing.map(|t| t.elapsed() < Duration::from_secs(1)).unwrap_or(false) {
        return;
    }
    s.last_typing = Some(Instant::now());
    let ev = Msg::new(E_TYPING, 0).u32(F_USER_ID, id);
    if let Some(to) = m.get_u32(F_USER_ID) {
        if perms & P_PM != 0 {
            State::send_to(&g, &ev.u32(F_FLAGS, FL_PRIVATE), &[to]);
        }
    } else if perms & P_CHAT != 0 {
        match m.get_u32(F_ROOM_ID).unwrap_or(0) {
            0 => State::broadcast(&g, &ev.u32(F_ROOM_ID, 0), Some(id), 0),
            room => {
                if let Some(r) = g.rooms.get(&room).filter(|r| r.members.contains(&id)) {
                    let others: Vec<u32> = r.members.iter().copied().filter(|u| *u != id).collect();
                    State::send_to(&g, &ev.u32(F_ROOM_ID, room), &others);
                }
            }
        }
    }
}

/// Sound that arrived over the normal connection.
fn relay_audio(st: &Arc<State>, id: u32, perms: u32, m: &Msg) {
    let Some(audio) = m.get(F_AUDIO) else { return };
    if audio.is_empty() || audio.len() > 1500 {
        return;
    }
    if m.ty == T_VOICE {
        let target = match (m.get_u32(F_ROOM_ID), m.get_u32(F_USER_ID)) {
            (Some(room), _) => udp::Target::Room(room),
            (None, Some(to)) => udp::Target::User(to),
            _ => return,
        };
        udp::relay_voice(st, id, perms, target, audio, None);
        return;
    }
    let Some(room) = m.get_u32(F_ROOM_ID) else { return };
    let mut g = st.inner.lock().unwrap();
    if moderation::silenced(&mut g, id, room).is_some() {
        return;
    }
    let Some(r) = g.rooms.get_mut(&room) else { return };
    // only the person who announced a track may send music
    if !r.members.contains(&id) || r.music.as_ref().map(|x| x.0) != Some(id) {
        return;
    }
    r.music_seen = Instant::now();
    let data = Arc::new(Msg::new(E_MUSIC, 0).u32(F_ROOM_ID, room).u32(F_USER_ID, id).bytes(F_AUDIO, audio.to_vec()).encode());
    let r = &g.rooms[&room];
    for u in r.members.iter().filter(|u| **u != id) {
        if let Some(s) = g.users.get(u) {
            if s.tx.capacity() > 128 {
                let _ = s.tx.try_send(data.clone());
            }
        }
    }
}

/// Is this login signed by one of the account's keys, for this connection?
fn key_login_ok(a: &Account, login: &str, binding: Option<[u8; 32]>, m: &Msg) -> bool {
    let (Some(bind), Some(key), Some(sig)) = (binding, m.get(F_SIGN_KEY), m.get(F_SIGNATURE)) else { return false };
    let text = hex(key);
    if key.len() != 32 || !a.keys.iter().any(|k| k.key == text) {
        return false;
    }
    let mut signed = b"kodiak-login-1\0".to_vec();
    signed.extend_from_slice(&bind);
    signed.extend_from_slice(login.as_bytes());
    ring::signature::UnparsedPublicKey::new(&ring::signature::ED25519, key).verify(&signed, sig).is_ok()
}

fn hex(b: &[u8]) -> String {
    b.iter().map(|x| format!("{x:02x}")).collect()
}

fn dispatch(st: &Arc<State>, id: u32, perms: u32, author: &str, login: &str, m: &Msg) -> Reply {
    let ok = Msg::new(m.ty | T_OK, m.txn);
    let can = |p: u32| perms & p != 0;
    if let Some(r) = moderation::dispatch(st, id, perms, author, login, m) {
        return r;
    }
    if let Some(r) = more::dispatch(st, id, perms, login, m) {
        return r;
    }
    match m.ty {
        T_PING => Ok(ok),

        T_SET_NICK => {
            let nick = clean_line(m.get_str(F_NICK).unwrap_or(""), 32);
            if nick.is_empty() {
                return bad("A nickname cannot be empty.");
            }
            let mut g = st.inner.lock().unwrap();
            let nick = unique_nick(&g, id, login, nick);
            if let Some(s) = g.users.get_mut(&id) {
                s.nick = nick;
                match m.get_u16(F_ICON) {
                    Some(ICON_CUSTOM) | None => {} // keep whatever picture or icon is set
                    Some(i) => {
                        s.icon = i; // choosing a built-in icon drops the picture
                        s.avatar = None;
                    }
                }
            }
            if let Some(s) = g.users.get(&id) {
                let ev = user_event(E_USER_CHANGE, id, s);
                State::broadcast(&g, &ev, None, 0);
            }
            Ok(ok)
        }

        T_SET_AVATAR => {
            if !st.cfg().allow_pictures {
                return deny("use a profile picture on this server");
            }
            let data = m.get(F_AVATAR).unwrap_or(&[]);
            if !data.is_empty() && data.len() != AVATAR_BYTES {
                return bad("A profile picture must be 32 by 32 pixels.");
            }
            let mut g = st.inner.lock().unwrap();
            if let Some(s) = g.users.get_mut(&id) {
                if data.is_empty() {
                    s.avatar = None;
                    if s.icon == ICON_CUSTOM {
                        s.icon = 0;
                    }
                } else {
                    s.avatar = Some(Arc::new(data.to_vec()));
                    s.icon = ICON_CUSTOM;
                }
            }
            if let Some(s) = g.users.get(&id) {
                State::broadcast(&g, &user_event(E_USER_CHANGE, id, s), None, 0);
            }
            Ok(ok)
        }

        T_AVATAR_GET => {
            let who = m.get_u32(F_USER_ID).unwrap_or(0);
            let g = st.inner.lock().unwrap();
            match g.users.get(&who).and_then(|s| s.avatar.clone()) {
                Some(a) => Ok(ok.u32(F_USER_ID, who).bytes(F_AVATAR, a.as_ref().clone())),
                None => Err((ERR_NOT_FOUND, "That user has no picture.".into())),
            }
        }

        T_USER_LIST => {
            let g = st.inner.lock().unwrap();
            let mut ids: Vec<_> = g.users.keys().copied().collect();
            ids.sort();
            let mut r = ok;
            for i in &ids {
                r = r.bytes(F_USER, user_blob(*i, &g.users[i]));
            }
            for i in ids {
                // beside the blobs, for clients that know about it: id, flags
                let mut b = i.to_be_bytes().to_vec();
                b.extend_from_slice(&user_flags(&g.users[&i]).to_be_bytes());
                r = r.bytes(F_STATUS, b);
            }
            Ok(r)
        }

        T_CHAT_SEND => {
            if !can(P_CHAT) {
                return deny("chat");
            }
            let text = moderation::censor(&st.cfg().blocked_words, &clean_line(m.get_str(F_TEXT).unwrap_or(""), 2000));
            if text.is_empty() {
                return bad("Empty message.");
            }
            let room = m.get_u32(F_ROOM_ID).unwrap_or(0);
            let emote = m.get(F_EMOTE).map(|b| b == [1]).unwrap_or(false);
            let mut g = st.inner.lock().unwrap();
            if room != 0 && !g.rooms.get(&room).map(|r| r.members.contains(&id)).unwrap_or(false) {
                return Err((ERR_DENIED, "You are not in that room.".into()));
            }
            moderation::slow(st, &mut g, id, perms, login, room)?;
            match more::guessed(&mut g, id, room, &text) {
                Some(true) => return Ok(ok), // told to the room as a point, not as the answer
                Some(false) => return bad("That would give the answer away."),
                None => {}
            }
            if let Some(s) = g.users.get_mut(&id) {
                s.last_active = Instant::now();
            }
            let nick = g.users.get(&id).map(|s| s.nick.clone()).unwrap_or_default();
            g.next_msg += 1;
            let mut line = Line { time: now(), emote, nick: nick.clone(), text: text.clone(), id: g.next_msg, by: st.person(login, id), ..Default::default() };
            if let Some(to) = m.get_u64(F_REPLY_TO).filter(|n| *n != 0) {
                let lines = if room == 0 { &g.history } else { &g.rooms[&room].history };
                if let Some(l) = lines.iter().find(|l| l.id == to) {
                    line.reply_to = to;
                    line.quote = format!("{}: {}", l.nick, l.text.chars().take(100).collect::<String>());
                }
            }
            let msg_id = line.id;
            let mut ev = Msg::new(E_CHAT, 0).u32(F_USER_ID, id).str(F_NICK, &nick).str(F_TEXT, &text).u8(F_EMOTE, emote as u8).u64(F_TIME, line.time).u64(F_MSG_ID, msg_id);
            if line.reply_to != 0 {
                ev = ev.u64(F_REPLY_TO, line.reply_to).str(F_QUOTE, &line.quote);
            }
            if let Some(sound) = m.get_str(F_NAME) {
                // one of the server's sounds; in the main chat at most every five seconds per person
                let known = g.assets.contains_key(&(KIND_SOUND, sound.to_string()));
                if let Some(s) = g.users.get_mut(&id) {
                    if known && s.last_sound.map(|t| t.elapsed() > Duration::from_secs(if room == 0 { 5 } else { 2 })).unwrap_or(true) {
                        s.last_sound = Some(Instant::now());
                        ev = ev.str(F_NAME, sound);
                    }
                }
            }
            if room == 0 {
                State::broadcast(&g, &ev, None, 0);
                // at least a hundred lines stay in memory, so that they can be
                // edited, deleted and answered even where history is off
                g.history.push_back(line);
                while g.history.len() > st.cfg().history_lines.max(100) {
                    g.history.pop_front();
                }
                g.history_dirty = true;
            } else {
                match g.rooms.get_mut(&room) {
                    Some(r) if r.members.contains(&id) => {
                        r.history.push_back(line);
                        while r.history.len() > 50 {
                            r.history.pop_front();
                        }
                    }
                    _ => return Err((ERR_DENIED, "You are not in that room.".into())),
                }
                State::send_to(&g, &ev.u32(F_ROOM_ID, room), &g.rooms[&room].members);
            }
            Ok(ok.u64(F_MSG_ID, msg_id))
        }

        T_CHAT_HISTORY => {
            let room = m.get_u32(F_ROOM_ID).unwrap_or(0);
            let g = st.inner.lock().unwrap();
            let lines = if room == 0 {
                &g.history
            } else {
                match g.rooms.get(&room) {
                    Some(r) if r.members.contains(&id) => &r.history,
                    _ => return Err((ERR_DENIED, "You are not in that room.".into())),
                }
            };
            let mut r = ok.u32(F_ROOM_ID, room);
            let me = st.person(login, id);
            let skip = if room == 0 { lines.len().saturating_sub(st.cfg().history_lines) } else { 0 };
            for l in lines.iter().skip(skip) {
                let flags = if l.by == me { LF_MINE } else { 0 } | if l.edited { LF_EDITED } else { 0 };
                r = r.bytes(F_LINE, line_blob(l)).u64(F_MSG_ID, l.id).u32(F_FLAGS, flags);
                if l.reply_to != 0 {
                    r = r.u64(F_REPLY_TO, l.reply_to).str(F_QUOTE, &l.quote);
                }
            }
            Ok(r)
        }

        T_ROOM_TOPIC => {
            let rid = m.get_u32(F_ROOM_ID).unwrap_or(0);
            let topic = moderation::censor(&st.cfg().blocked_words, &clean_line(m.get_str(F_TEXT).unwrap_or(""), 120));
            let mut g = st.inner.lock().unwrap();
            moderation::in_charge(st, &g, id, perms, login, rid)?;
            if more::gives_away(&g, rid, &topic) {
                return bad("That would give the answer away.");
            }
            let nick = g.users.get(&id).map(|s| s.nick.clone()).unwrap_or_default();
            match g.rooms.get_mut(&rid) {
                Some(r) if r.members.contains(&id) => r.topic = topic.clone(),
                _ => return Err((ERR_DENIED, "You are not in that room.".into())),
            }
            let ev = Msg::new(E_ROOM_TOPIC, 0).u32(F_ROOM_ID, rid).str(F_TEXT, &topic).str(F_NICK, &nick);
            State::send_to(&g, &ev, &g.rooms[&rid].members);
            Ok(ok)
        }

        T_MUSIC_INFO => {
            if !st.cfg().allow_music {
                return deny("play music on this server");
            }
            let rid = m.get_u32(F_ROOM_ID).unwrap_or(0);
            let title = clean_line(m.get_str(F_TEXT).unwrap_or(""), 120);
            let mut g = st.inner.lock().unwrap();
            let other = match g.rooms.get(&rid) {
                Some(r) if r.members.contains(&id) => r.music.as_ref().filter(|x| x.0 != id && r.music_seen.elapsed() < Duration::from_secs(15)).map(|x| x.0),
                _ => return Err((ERR_DENIED, "You are not in that room.".into())),
            };
            if let Some(dj) = other {
                if title.is_empty() {
                    return Ok(ok); // nothing of ours to stop
                }
                let who = g.users.get(&dj).map(|s| s.nick.clone()).unwrap_or_default();
                return Err((ERR_EXISTS, format!("{who} is already playing music in this room.")));
            }
            let r = g.rooms.get_mut(&rid).unwrap();
            r.music = if title.is_empty() { None } else { Some((id, title.clone())) };
            r.music_seen = Instant::now();
            let ev = Msg::new(E_MUSIC_INFO, 0).u32(F_ROOM_ID, rid).u32(F_USER_ID, id).str(F_TEXT, &title);
            State::send_to(&g, &ev, &g.rooms[&rid].members);
            Ok(ok)
        }

        T_ASSET_LIST => {
            let want = m.get(F_KIND).and_then(|k| k.first().copied());
            let g = st.inner.lock().unwrap();
            let mut keys: Vec<_> = g.assets.keys().filter(|k| want.map(|w| w == k.0).unwrap_or(true)).collect();
            keys.sort();
            let mut r = ok;
            for k in keys {
                r = r.bytes(F_ASSET, asset_blob(k.0, &k.1, g.assets[k].0));
            }
            Ok(r)
        }

        T_ASSET_GET => {
            let kind = m.get(F_KIND).and_then(|k| k.first().copied()).unwrap_or(0);
            let name = m.get_str(F_NAME).unwrap_or("").to_string();
            let g = st.inner.lock().unwrap();
            match g.assets.get(&(kind, name.clone())) {
                Some((_, data)) => Ok(ok.u8(F_KIND, kind).str(F_NAME, &name).bytes(F_DATA, data.as_ref().clone())),
                None => Err((ERR_NOT_FOUND, "That is no longer on the server.".into())),
            }
        }

        T_ASSET_SET => {
            if !can(P_ACCOUNTS) {
                return deny("change the server's emoji and sounds");
            }
            let kind = m.get(F_KIND).and_then(|k| k.first().copied()).unwrap_or(0);
            let name = m.get_str(F_NAME).unwrap_or("").to_string();
            let data = m.get(F_DATA).unwrap_or(&[]);
            if !(kind == KIND_EMOJI || kind == KIND_SOUND) || !valid_asset_name(&name) {
                return bad("Names use lower-case letters, digits and underscore, 24 at most.");
            }
            let fits = match kind {
                KIND_EMOJI => data.len() == AVATAR_BYTES,
                _ => data.len() & 1 == 0 && data.len() >= 320 && data.len() <= SOUND_MAX_BYTES,
            };
            if !data.is_empty() && !fits {
                return bad(if kind == KIND_EMOJI { "An emoji must be 32 by 32 pixels." } else { "A sound may be at most four seconds long." });
            }
            let (sub, ext) = asset_dir(kind);
            let file = st.dir.join(sub).join(format!("{name}.{ext}"));
            let mut g = st.inner.lock().unwrap();
            let key = (kind, name.clone());
            if data.is_empty() {
                if g.assets.remove(&key).is_none() {
                    return Err((ERR_NOT_FOUND, "That is already gone.".into()));
                }
                let _ = std::fs::remove_file(&file);
            } else {
                let limit = if kind == KIND_EMOJI { 200 } else { 50 };
                if !g.assets.contains_key(&key) && g.assets.keys().filter(|k| k.0 == kind).count() >= limit {
                    return Err((ERR_FULL, "The server already has as many of those as it can hold.".into()));
                }
                let _ = std::fs::create_dir_all(st.dir.join(sub));
                std::fs::write(&file, data).map_err(|e| (ERR_INTERNAL, format!("Could not save it: {e}")))?;
                g.assets.insert(key, (now(), Arc::new(data.to_vec())));
            }
            let ev = Msg::new(E_ASSET_CHANGE, 0).u8(F_KIND, kind).str(F_NAME, &name).u32(F_COUNT, !data.is_empty() as u32).u64(F_TIME, now());
            State::broadcast(&g, &ev, None, 0);
            let what = if kind == KIND_EMOJI { "emoji" } else { "sound" };
            st.log(&mut g, format!("{author} {} the {what} {name}", if data.is_empty() { "removed" } else { "added" }));
            Ok(ok)
        }

        T_MEMBER_LIST => {
            if login.is_empty() {
                return deny("see the member list as a guest");
            }
            let g = st.inner.lock().unwrap();
            let online: std::collections::HashSet<&str> = g.users.values().map(|s| s.login.as_str()).collect();
            let mut names: Vec<_> = g.accounts.iter().filter(|(_, a)| !a.pending).map(|(n, _)| n).collect();
            names.sort();
            let mut r = ok;
            for n in names {
                let mut b = (online.contains(n.as_str()) as u32).to_be_bytes().to_vec();
                b.extend_from_slice(n.as_bytes());
                r = r.bytes(F_ACCOUNT, b);
            }
            Ok(r)
        }

        T_MAIL_SEND => {
            if login.is_empty() || !can(P_PM) {
                return deny("leave messages (you need an account)");
            }
            let target = m.get_str(F_LOGIN).unwrap_or("").trim().to_lowercase();
            let text = clean_text(m.get_str(F_TEXT).unwrap_or(""), 4000);
            if text.trim().is_empty() {
                return bad("Empty message.");
            }
            let mut g = st.inner.lock().unwrap();
            if !g.accounts.get(&target).map(|a| !a.pending).unwrap_or(false) {
                return Err((ERR_NOT_FOUND, "There is no member with that name.".into()));
            }
            let online: Vec<u32> = g.users.iter().filter(|(_, s)| s.login == target).map(|(k, _)| *k).collect();
            if !online.is_empty() {
                let ev = Msg::new(E_MAIL, 0).str(F_AUTHOR, login).str(F_TEXT, &text).u64(F_TIME, now());
                State::send_to(&g, &ev, &online);
            } else {
                let boxed = g.mail.entry(target).or_default();
                if boxed.len() >= 50 {
                    return Err((ERR_FULL, "Their message box is full.".into()));
                }
                boxed.push(Mail { from: login.to_string(), time: now(), text, pm: false, nick: String::new(), key: String::new(), sealed: String::new(), to_key: String::new(), file: false });
                st.save_json("mail.json", &g.mail);
            }
            Ok(ok)
        }

        T_PASSWD => {
            if login.is_empty() {
                return deny("change a password as a guest");
            }
            let new = m.get_str(F_NEW_PASSWORD).unwrap_or("");
            if new.len() < 8 {
                return bad("Use a password of at least 8 characters.");
            }
            let hash = st.inner.lock().unwrap().accounts.get(login).map(|a| a.hash.clone()).unwrap_or_default();
            let right = verify_password(&hash, m.get_str(F_PASSWORD).unwrap_or(""));
            moderation::password_try(&mut st.inner.lock().unwrap(), id, login, right, "The current password is not right.")?;
            let fresh = hash_password(new);
            let mut g = st.inner.lock().unwrap();
            if let Some(a) = g.accounts.get_mut(login) {
                a.hash = fresh;
            }
            st.save_json("accounts.json", &g.accounts);
            st.log(&mut g, format!("{login} changed their password"));
            Ok(ok)
        }

        T_ROOM_LIST => {
            let g = st.inner.lock().unwrap();
            let mut ids: Vec<_> = g.rooms.keys().copied().collect();
            ids.sort();
            let mut r = ok;
            for i in ids {
                r = r.bytes(F_ROOM, room_blob(i, &g.rooms[&i]));
            }
            Ok(r)
        }

        T_ROOM_CREATE => {
            if !can(P_ROOMS) {
                return deny("create rooms");
            }
            let name = clean_line(m.get_str(F_NAME).unwrap_or(""), 40);
            if name.is_empty() {
                return bad("A room needs a name.");
            }
            let mut g = st.inner.lock().unwrap();
            if g.rooms.values().any(|r| r.name.to_lowercase() == name.to_lowercase()) {
                return Err((ERR_EXISTS, "There is already a room with that name.".into()));
            }
            if g.rooms.len() >= 200 {
                return Err((ERR_FULL, "There are too many rooms open.".into()));
            }
            g.next_room += 1;
            let rid = g.next_room;
            let password = m.get_str(F_PASSWORD).filter(|p| !p.is_empty()).map(|p| p.chars().take(64).collect::<String>());
            let room = Room { name, members: vec![id], password, owner: st.person(login, id), ..Room::empty() };
            State::broadcast(&g, &Msg::new(E_ROOM_CHANGE, 0).bytes(F_ROOM, room_blob(rid, &room)), None, 0);
            g.rooms.insert(rid, room);
            Ok(ok.u32(F_ROOM_ID, rid))
        }

        T_ROOM_JOIN => {
            if !can(P_CHAT) {
                return deny("chat");
            }
            let rid = m.get_u32(F_ROOM_ID).unwrap_or(0);
            let mut g = st.inner.lock().unwrap();
            let moderation_key = moderation::key(&g, id);
            let Some(r) = g.rooms.get_mut(&rid) else {
                return Err((ERR_NOT_FOUND, "That room has closed.".into()));
            };
            let joined = !r.members.contains(&id);
            r.out.retain(|_, t| *t > Instant::now());
            if joined {
                if perms & P_KICK == 0 && r.out.contains_key(&moderation_key) {
                    return Err((ERR_DENIED, "You were put out of that room. Try again later.".into()));
                }
                if let Some(pw) = &r.password {
                    if m.get_str(F_PASSWORD) != Some(pw.as_str()) {
                        return Err((ERR_AUTH, "That room needs a password.".into()));
                    }
                }
                if r.members.len() >= 500 {
                    return Err((ERR_FULL, "That room is full.".into()));
                }
                r.members.push(id);
            }
            let r = &g.rooms[&rid];
            if joined {
                let others: Vec<u32> = r.members.iter().copied().filter(|u| *u != id).collect();
                State::send_to(&g, &Msg::new(E_ROOM_JOIN, 0).u32(F_ROOM_ID, rid).u32(F_USER_ID, id), &others);
                State::broadcast(&g, &Msg::new(E_ROOM_CHANGE, 0).bytes(F_ROOM, room_blob(rid, r)), None, 0);
            }
            let mut rep = ok.u32(F_ROOM_ID, rid).str(F_NAME, &r.name).str(F_TEXT, &r.topic);
            if let Some((dj, title)) = &r.music {
                rep = rep.str(F_SUBJECT, title).u32(F_PARENT_ID, *dj); // what is playing, and who is playing it
            }
            for u in &r.members {
                rep = rep.u32(F_USER_ID, *u);
            }
            if joined {
                // the person who runs it may just have come back
                let others: Vec<u32> = g.rooms[&rid].members.iter().copied().filter(|u| *u != id).collect();
                State::send_to(&g, &moderation::room_info(st, &g, rid), &others);
            }
            if !g.rooms[&rid].board.is_empty() {
                rep = rep.u32(F_COUNT, g.rooms[&rid].board.len() as u32); // there is something on the whiteboard
            }
            Ok(rep)
        }

        T_ROOM_LEAVE => {
            let rid = m.get_u32(F_ROOM_ID).unwrap_or(0);
            let mut g = st.inner.lock().unwrap();
            State::leave_room(&mut g, rid, id);
            Ok(ok)
        }

        T_ACCT_LIST => {
            if !can(P_ACCOUNTS) {
                return deny("manage accounts");
            }
            let g = st.inner.lock().unwrap();
            let mut names: Vec<_> = g.accounts.iter().collect();
            names.sort_by(|a, b| a.0.cmp(b.0));
            let mut r = ok;
            for (n, a) in names {
                let mut b = (a.perms | if a.pending { FLAG_TOP } else { 0 }).to_be_bytes().to_vec();
                b.extend_from_slice(n.as_bytes());
                r = r.bytes(F_ACCOUNT, b);
            }
            Ok(r)
        }

        T_ACCT_SET => {
            if !can(P_ACCOUNTS) {
                return deny("manage accounts");
            }
            let name = m.get_str(F_LOGIN).unwrap_or("").trim().to_lowercase();
            if !valid_login(&name) {
                return bad("That login name is not allowed.");
            }
            let pw = m.get_str(F_PASSWORD).unwrap_or("");
            if !pw.is_empty() && pw.len() < 8 {
                return bad("Use a password of at least 8 characters.");
            }
            // Hashing is deliberately slow, so do it before taking the lock.
            let hash = (!pw.is_empty()).then(|| hash_password(pw));
            let perms = m.get_u32(F_PERMS).map(|p| p & P_ADMIN);
            let mut g = st.inner.lock().unwrap();
            match g.accounts.get_mut(&name) {
                Some(a) => {
                    if name == login && perms.map(|p| p & P_ACCOUNTS == 0).unwrap_or(false) {
                        return bad("You cannot take account management away from yourself.");
                    }
                    if let Some(p) = perms {
                        a.perms = p;
                    }
                    if let Some(h) = hash {
                        a.hash = h;
                        if name != login {
                            // Given a new password by someone else: whoever had the
                            // old one must not keep a way in through a key.
                            a.keys.clear();
                        }
                    }
                    a.pending = false; // saving a waiting account approves it
                }
                None => {
                    let Some(h) = hash else { return bad("A new account needs a password.") };
                    if g.accounts.len() >= 5000 {
                        return Err((ERR_FULL, "There are too many accounts.".into()));
                    }
                    g.accounts.insert(name.clone(), Account { hash: h, perms: perms.unwrap_or(P_USER), pending: false, about: String::new(), keys: Vec::new(), pubkey: String::new() });
                }
            }
            st.save_json("accounts.json", &g.accounts);
            let p = g.accounts[&name].perms;
            let on: Vec<u32> = g.users.iter().filter(|(_, s)| s.login == name && s.perms != p).map(|(i, _)| *i).collect();
            for u in on {
                if let Some(s) = g.users.get_mut(&u) {
                    s.perms = p;
                }
                State::send_to(&g, &Msg::new(E_PERMS, 0).u32(F_PERMS, p), &[u]);
                State::broadcast(&g, &user_event(E_USER_CHANGE, u, &g.users[&u]), None, 0);
            }
            st.log(&mut g, format!("{author} saved the account {name}"));
            Ok(ok)
        }

        T_ACCT_DELETE => {
            if !can(P_ACCOUNTS) {
                return deny("manage accounts");
            }
            let name = m.get_str(F_LOGIN).unwrap_or("").trim().to_lowercase();
            if name == login {
                return bad("You cannot delete the account you are logged in with.");
            }
            let mut g = st.inner.lock().unwrap();
            if g.accounts.remove(&name).is_none() {
                return Err((ERR_NOT_FOUND, "There is no such account.".into()));
            }
            if g.mail.remove(&name).is_some() {
                st.save_json("mail.json", &g.mail);
            }
            more::forget(&mut g, &name);
            st.save_json("accounts.json", &g.accounts);
            for s in g.users.values().filter(|s| s.login == name) {
                let _ = s.tx.try_send(Arc::new(Msg::new(E_KICKED, 0).str(F_TEXT, "Your account was deleted.").encode()));
                let kick = s.kick.clone();
                tokio::spawn(async move {
                    tokio::time::sleep(Duration::from_millis(300)).await;
                    kick.notify_one();
                });
            }
            st.log(&mut g, format!("{author} deleted the account {name}"));
            Ok(ok)
        }

        T_PM_SEND => {
            if !can(P_PM) {
                return deny("send private messages");
            }
            // An encrypted message is passed on as it is; the server cannot
            // read it and does not try.
            let sealed = m.get(F_SEALED).filter(|b| (60..=20000).contains(&b.len())).map(|b| b.to_vec());
            let text = clean_text(m.get_str(F_TEXT).unwrap_or(""), 4000);
            if sealed.is_none() && text.trim().is_empty() {
                return bad("Empty message.");
            }
            if let Some(name) = m.get_str(F_LOGIN) {
                return more::pm_to_member(st, id, login, name, m, sealed, text);
            }
            let to = m.get_u32(F_USER_ID).ok_or((ERR_BAD_REQUEST, "Missing user.".to_string()))?;
            let mut g = st.inner.lock().unwrap();
            if let Some(s) = g.users.get_mut(&id) {
                s.last_active = Instant::now();
            }
            let nick = g.users.get(&id).map(|s| s.nick.clone()).unwrap_or_default();
            let Some(dest) = g.users.get(&to) else {
                return Err((ERR_NOT_FOUND, "That user is no longer connected.".into()));
            };
            let mut ev = Msg::new(E_PM, 0).u32(F_USER_ID, id).str(F_NICK, &nick).u64(F_TIME, now());
            ev = match sealed {
                Some(b) => ev.bytes(F_SEALED, b),
                None => ev.str(F_TEXT, &text),
            };
            if let Some(k) = g.users.get(&id).and_then(|s| s.pubkey.as_ref()) {
                ev = ev.bytes(F_PUBKEY, k.clone());
            }
            if m.get(F_KIND) == Some(&[1]) {
                ev = ev.u8(F_KIND, 1); // it carries a file
            }
            if !login.is_empty() && !dest.login.is_empty() {
                ev = ev.str(F_AUTHOR, login); // so that it can be answered after they have left
            }
            if dest.tx.try_send(Arc::new(ev.encode())).is_err() {
                dest.kick.notify_one();
            }
            Ok(ok)
        }

        T_FILE_LIST => {
            if !can(P_DOWNLOAD) && !can(P_UPLOAD) {
                return deny("browse files");
            }
            let rel = m.get_str(F_PATH).unwrap_or("");
            let dir = st.resolve(rel, true)?;
            let mode = st.mode(rel);
            if mode == Mode::DropBox && !can(P_DELETE) {
                return Ok(ok.str(F_TEXT, "Drop box: you can upload here, but only administrators see what is inside."));
            }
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
            match mode {
                Mode::DropBox => r = r.str(F_TEXT, "Drop box"),
                Mode::ReadOnly if !can(P_DELETE) => r = r.str(F_TEXT, "Read-only"),
                _ => {}
            }
            Ok(r)
        }

        T_FILE_SEARCH => {
            if !can(P_DOWNLOAD) {
                return deny("search files");
            }
            let q = clean_line(m.get_str(F_TEXT).unwrap_or(""), 60).to_lowercase();
            if q.chars().count() < 2 {
                return bad("Type at least two letters to search for.");
            }
            let admin = can(P_DELETE);
            let mut found: Vec<(u8, u64, u64, String)> = Vec::new();
            let mut stack = vec![(st.root.clone(), String::new(), 0u32)];
            let mut seen = 0u32;
            'walk: while let Some((dir, rel, depth)) = stack.pop() {
                if st.mode(&rel) == Mode::DropBox && !admin {
                    continue;
                }
                let Ok(rd) = std::fs::read_dir(&dir) else { continue };
                for e in rd.flatten() {
                    seen += 1;
                    if seen > 50000 {
                        break 'walk;
                    }
                    let Ok(name) = e.file_name().into_string() else { continue };
                    if name.starts_with('.') {
                        continue;
                    }
                    let Ok(md) = e.path().symlink_metadata() else { continue };
                    let kind = if md.is_dir() { 1 } else if md.is_file() { 0 } else { continue };
                    let path = if rel.is_empty() { name.clone() } else { format!("{rel}/{name}") };
                    if name.to_lowercase().contains(&q) {
                        let mtime = md.modified().ok().and_then(|t| t.duration_since(UNIX_EPOCH).ok()).map(|d| d.as_secs()).unwrap_or(0);
                        found.push((kind, if kind == 1 { 0 } else { md.len() }, mtime, path.clone()));
                        if found.len() >= 300 {
                            break 'walk;
                        }
                    }
                    if kind == 1 && depth < 32 {
                        stack.push((e.path(), path, depth + 1));
                    }
                }
            }
            found.sort_by_key(|a| a.3.to_lowercase());
            let mut r = ok;
            for (kind, size, mtime, path) in found {
                let mut b = Vec::with_capacity(17 + path.len());
                b.push(kind);
                b.extend_from_slice(&size.to_be_bytes());
                b.extend_from_slice(&mtime.to_be_bytes());
                b.extend_from_slice(path.as_bytes());
                r = r.bytes(F_ENTRY, b);
            }
            Ok(r)
        }

        T_FILE_INFO => {
            if !can(P_DOWNLOAD) && !can(P_UPLOAD) {
                return deny("browse files");
            }
            let rel = m.get_str(F_PATH).unwrap_or("");
            let path = st.resolve(rel, true)?;
            if st.mode(rel) == Mode::DropBox && !can(P_DELETE) {
                return deny("look inside a drop box");
            }
            let md = path.metadata().map_err(|_| (ERR_NOT_FOUND, "No such file or folder.".to_string()))?;
            let mtime = md.modified().ok().and_then(|t| t.duration_since(UNIX_EPOCH).ok()).map(|d| d.as_secs()).unwrap_or(0);
            let g = st.inner.lock().unwrap();
            let comment = g.comments.get(&norm(rel)).cloned().unwrap_or_default();
            Ok(ok.str(F_TEXT, &comment).u64(F_SIZE, if md.is_dir() { 0 } else { md.len() }).u64(F_TIME, mtime))
        }

        T_FILE_COMMENT => {
            if !can(P_UPLOAD) && !can(P_DELETE) {
                return deny("describe files");
            }
            let rel = m.get_str(F_PATH).unwrap_or("");
            st.resolve(rel, true)?;
            if st.mode(rel) != Mode::Normal && !can(P_DELETE) {
                return deny("change anything in that folder");
            }
            let key = norm(rel);
            if key.is_empty() {
                return bad("Pick a file or folder first.");
            }
            let text = clean_text(m.get_str(F_TEXT).unwrap_or(""), 500);
            let mut g = st.inner.lock().unwrap();
            if text.trim().is_empty() {
                g.comments.remove(&key);
            } else {
                if g.comments.len() >= 20000 && !g.comments.contains_key(&key) {
                    return Err((ERR_FULL, "There are too many file descriptions.".into()));
                }
                g.comments.insert(key, text);
            }
            st.save_json("comments.json", &g.comments);
            Ok(ok)
        }

        T_FILE_DOWNLOAD => {
            if !can(P_DOWNLOAD) {
                return deny("download files");
            }
            let rel = m.get_str(F_PATH).unwrap_or("");
            if st.mode(rel) == Mode::DropBox && !can(P_DELETE) {
                return deny("download from a drop box");
            }
            let path = st.resolve(rel, true)?;
            let md = path.metadata().map_err(|_| (ERR_NOT_FOUND, "No such file.".to_string()))?;
            if !md.is_file() {
                return bad("Only files can be downloaded.");
            }
            let offset = m.get_u64(F_OFFSET).unwrap_or(0).min(md.len());
            {
                let mut g = st.inner.lock().unwrap();
                st.log(&mut g, format!("{author} downloaded {}", norm(rel)));
            }
            let token = new_token(st, Xfer { who: author.to_string(), kind: XferKind::Download, path, offset, size: md.len(), expires: Instant::now() + Duration::from_secs(60) });
            Ok(ok.bytes(F_TOKEN, token.to_vec()).u64(F_SIZE, md.len()).u64(F_OFFSET, offset))
        }

        T_FILE_UPLOAD => {
            if !can(P_UPLOAD) {
                return deny("upload files");
            }
            let size = m.get_u64(F_SIZE).ok_or((ERR_BAD_REQUEST, "Missing size.".to_string()))?;
            if size > st.cfg().max_upload_bytes {
                return bad("That file is larger than this server accepts.");
            }
            let rel = m.get_str(F_PATH).unwrap_or("");
            if st.mode(rel) == Mode::ReadOnly && !can(P_DELETE) {
                return Err((ERR_DENIED, "That folder is read-only.".into()));
            }
            let who = if login.is_empty() { "guest" } else { login };
            if st.cfg().upload_quota_mb > 0 && !can(P_DELETE) {
                let used = st.inner.lock().unwrap().usage.get(who).copied().unwrap_or(0);
                if used.saturating_add(size) > st.cfg().upload_quota_mb.saturating_mul(1024 * 1024) {
                    return Err((ERR_FULL, format!("That would go over your upload allowance of {} MB.", st.cfg().upload_quota_mb)));
                }
            }
            let final_path = st.resolve(rel, false)?;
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
            let token = new_token(st, Xfer { who: who.to_string(), kind: XferKind::Upload { final_path }, path: part, offset, size, expires: Instant::now() + Duration::from_secs(60) });
            Ok(ok.bytes(F_TOKEN, token.to_vec()).u64(F_OFFSET, offset))
        }

        T_FILE_MKDIR => {
            if !can(P_MKDIR) {
                return deny("create folders");
            }
            let rel = m.get_str(F_PATH).unwrap_or("");
            if st.mode(rel) == Mode::ReadOnly && !can(P_DELETE) {
                return Err((ERR_DENIED, "That folder is read-only.".into()));
            }
            let path = st.resolve(rel, false)?;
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
            if path.is_dir() {
                // Abandoned partial uploads are hidden from listings; do not
                // let them make a folder that looks empty undeletable.
                if let Ok(rd) = std::fs::read_dir(&path) {
                    let names: Vec<_> = rd.flatten().map(|e| e.path()).collect();
                    if !names.is_empty() && names.iter().all(|p| is_part_file(p)) {
                        for p in names {
                            let _ = std::fs::remove_file(p);
                        }
                    }
                }
            }
            let r = if path.is_dir() { std::fs::remove_dir(&path) } else { std::fs::remove_file(&path) };
            r.map_err(|e| {
                if e.kind() == io::ErrorKind::DirectoryNotEmpty {
                    (ERR_BAD_REQUEST, "That folder is not empty.".to_string())
                } else {
                    (ERR_INTERNAL, format!("Could not delete: {e}"))
                }
            })?;
            let rel = norm(m.get_str(F_PATH).unwrap_or(""));
            let mut g = st.inner.lock().unwrap();
            if g.comments.remove(&rel).is_some() {
                st.save_json("comments.json", &g.comments);
            }
            st.log(&mut g, format!("{author} deleted {rel}"));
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

        T_BAN => {
            if !can(P_KICK) {
                return deny("ban users");
            }
            let who = m.get_u32(F_USER_ID).unwrap_or(0);
            let reason = clean_line(m.get_str(F_TEXT).unwrap_or(""), 200);
            let mut g = st.inner.lock().unwrap();
            let Some(s) = g.users.get(&who) else {
                return Err((ERR_NOT_FOUND, "That user is no longer connected.".into()));
            };
            if who == id || s.perms & P_ACCOUNTS != 0 {
                return bad("Administrators cannot be banned. Change their account first.");
            }
            let ban = Ban { ip: s.ip.to_string(), login: s.login.clone(), nick: s.nick.clone(), reason, by: author.to_string(), time: now() };
            // everyone connected from that address or account goes
            for s in g.users.values().filter(|s| {
                s.perms & P_ACCOUNTS == 0 && (s.ip.to_string() == ban.ip || (!ban.login.is_empty() && s.login == ban.login))
            }) {
                let ev = Msg::new(E_KICKED, 0).str(F_TEXT, "You were banned from this server.");
                let _ = s.tx.try_send(Arc::new(ev.encode()));
                let kick = s.kick.clone();
                tokio::spawn(async move {
                    tokio::time::sleep(Duration::from_millis(300)).await;
                    kick.notify_one();
                });
            }
            st.log(&mut g, format!("{author} banned {} ({}{})", ban.nick, ban.ip, if ban.login.is_empty() { String::new() } else { format!(", account {}", ban.login) }));
            g.bans.push(ban);
            st.save_json("bans.json", &g.bans);
            Ok(ok)
        }

        T_BAN_LIST => {
            if !can(P_KICK) {
                return deny("see the ban list");
            }
            let g = st.inner.lock().unwrap();
            let mut r = ok;
            for b in &g.bans {
                let mut blob = b.time.to_be_bytes().to_vec();
                blob.extend_from_slice(format!("{}\n{}\n{}\n{}\n{}", b.ip, b.login, b.nick, b.reason, b.by).as_bytes());
                r = r.bytes(F_BAN, blob);
            }
            Ok(r)
        }

        T_UNBAN => {
            if !can(P_KICK) {
                return deny("lift bans");
            }
            let when = m.get_u64(F_TIME).unwrap_or(0);
            let mut g = st.inner.lock().unwrap();
            let before = g.bans.len();
            g.bans.retain(|b| b.time != when);
            if g.bans.len() == before {
                return Err((ERR_NOT_FOUND, "That ban is already gone.".into()));
            }
            st.save_json("bans.json", &g.bans);
            st.log(&mut g, format!("{author} lifted a ban"));
            Ok(ok)
        }

        T_LOG_GET => {
            if !can(P_ACCOUNTS) {
                return deny("read the server log");
            }
            let g = st.inner.lock().unwrap();
            let mut r = ok;
            for l in g.log.iter().rev().take(300).collect::<Vec<_>>().into_iter().rev() {
                r = r.bytes(F_LINE, line_blob(l));
            }
            Ok(r)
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

        T_SET_STATUS => {
            let mut g = st.inner.lock().unwrap();
            let about = m.get_str(F_TEXT).map(|t| clean_line(t, 200));
            if let Some(s) = g.users.get_mut(&id) {
                if let Some(f) = m.get_u32(F_FLAGS) {
                    s.away = f & UF_AWAY != 0;
                    if !s.away {
                        s.last_active = Instant::now();
                    }
                }
                if let Some(a) = &about {
                    s.about = a.clone();
                }
            }
            if let (Some(a), false) = (about, login.is_empty()) {
                if let Some(acct) = g.accounts.get_mut(login) {
                    if acct.about != a {
                        acct.about = a;
                        st.save_json("accounts.json", &g.accounts);
                    }
                }
            }
            if let Some(s) = g.users.get(&id) {
                State::broadcast(&g, &user_event(E_USER_CHANGE, id, s), None, 0);
            }
            Ok(ok)
        }

        T_USER_INFO => {
            let who = m.get_u32(F_USER_ID).ok_or((ERR_BAD_REQUEST, "Missing user.".to_string()))?;
            let g = st.inner.lock().unwrap();
            let Some(s) = g.users.get(&who) else {
                return Err((ERR_NOT_FOUND, "That user is no longer connected.".into()));
            };
            let mut r = ok
                .u32(F_USER_ID, who)
                .str(F_NICK, &s.nick)
                .str(F_TEXT, &s.about)
                .u64(F_TIME, s.since)
                .u32(F_COUNT, s.last_active.elapsed().as_secs().min(u32::MAX as u64) as u32)
                .u32(F_FLAGS, user_flags(s))
                .u8(F_KIND, if s.login.is_empty() { 0 } else { 1 }); // 0 guest, 1 has an account
            if let Some(k) = &s.pubkey {
                r = r.bytes(F_PUBKEY, k.clone());
            }
            if !login.is_empty() && !s.login.is_empty() {
                r = r.str(F_AUTHOR, &s.login); // members can see each other's names anyway
            }
            if can(P_KICK) || can(P_ACCOUNTS) {
                r = r.str(F_LOGIN, &s.login).str(F_HOST, &s.ip.to_string());
            }
            Ok(r)
        }

        T_BANNER_GET => {
            let cfg = st.cfg();
            let must = cfg.require_agreement && !cfg.welcome.trim().is_empty();
            Ok(ok.str(F_TEXT, &cfg.welcome).u32(F_FLAGS, if must { FL_MUST_AGREE } else { 0 }))
        }

        T_AGREE => {
            let mut g = st.inner.lock().unwrap();
            if let Some(s) = g.users.get_mut(&id) {
                s.agreed = true;
            }
            Ok(ok)
        }

        T_PICTURE => {
            if !st.cfg().allow_chat_pictures {
                return deny("put pictures in chat on this server");
            }
            let data = m.get(F_DATA).unwrap_or(&[]);
            let fits = data.len() >= 4 && {
                let (w, h) = (u16::from_be_bytes([data[0], data[1]]) as usize, u16::from_be_bytes([data[2], data[3]]) as usize);
                (1..=PICTURE_MAX_SIDE).contains(&w) && (1..=PICTURE_MAX_SIDE).contains(&h) && data.len() == 4 + w * h * 3
            };
            if !fits {
                return bad("That is not a picture this server can pass on.");
            }
            let mut g = st.inner.lock().unwrap();
            let Some(s) = g.users.get_mut(&id) else { return bad("Not connected.") };
            if s.last_picture.map(|t| t.elapsed() < Duration::from_secs(3)).unwrap_or(false) {
                return Err((ERR_DENIED, "One picture every few seconds, please.".into()));
            }
            s.last_picture = Some(Instant::now());
            s.last_active = Instant::now();
            let nick = s.nick.clone();
            let ev = Msg::new(E_PICTURE, 0).u32(F_USER_ID, id).str(F_NICK, &nick).u64(F_TIME, now()).bytes(F_DATA, data.to_vec());
            // Pictures are big: someone whose queue is filling misses the
            // picture rather than being dropped from the server.
            let send = |g: &Inner, ev: Msg, ids: Vec<u32>| {
                let data = Arc::new(ev.encode());
                for u in ids {
                    if let Some(s) = g.users.get(&u) {
                        if s.tx.capacity() > 64 {
                            let _ = s.tx.try_send(data.clone());
                        }
                    }
                }
            };
            if let Some(to) = m.get_u32(F_USER_ID) {
                if !can(P_PM) {
                    return deny("send private messages");
                }
                if !g.users.contains_key(&to) {
                    return Err((ERR_NOT_FOUND, "That user is no longer connected.".into()));
                }
                send(&g, ev.u32(F_FLAGS, FL_PRIVATE), vec![to]);
            } else {
                if !can(P_CHAT) {
                    return deny("chat");
                }
                match m.get_u32(F_ROOM_ID).unwrap_or(0) {
                    0 => {
                        let all: Vec<u32> = g.users.keys().copied().collect();
                        send(&g, ev.u32(F_ROOM_ID, 0), all);
                    }
                    room => match g.rooms.get(&room) {
                        Some(r) if r.members.contains(&id) => send(&g, ev.u32(F_ROOM_ID, room), r.members.clone()),
                        _ => return Err((ERR_DENIED, "You are not in that room.".into())),
                    },
                }
            }
            Ok(ok)
        }

        T_POLL_CREATE | T_POLL_VOTE | T_POLL_CLOSE | T_POLL_GET => {
            if !can(P_CHAT) {
                return deny("chat");
            }
            let room = m.get_u32(F_ROOM_ID).unwrap_or(0);
            let mut g = st.inner.lock().unwrap();
            let members: Vec<u32> = match room {
                0 => g.users.keys().copied().collect(),
                _ => match g.rooms.get(&room) {
                    Some(r) if r.members.contains(&id) => r.members.clone(),
                    _ => return Err((ERR_DENIED, "You are not in that room.".into())),
                },
            };
            let nick = g.users.get(&id).map(|s| s.nick.clone()).unwrap_or_default();
            let voter = if login.is_empty() { format!("#{id}") } else { login.to_string() };
            let g = &mut *g;
            let slot = if room == 0 { &mut g.poll } else { &mut g.rooms.get_mut(&room).unwrap().poll };
            match m.ty {
                T_POLL_CREATE => {
                    if let Some(p) = slot.as_ref() {
                        if !p.closed && p.by != id && !can(P_KICK) {
                            return Err((ERR_EXISTS, "There is already a poll running here.".into()));
                        }
                    }
                    let words = st.cfg().blocked_words.clone();
                    let question = moderation::censor(&words, &clean_line(m.get_str(F_TEXT).unwrap_or(""), 200));
                    let options: Vec<String> = m.fields.iter().filter(|(i, _)| *i == F_NAME)
                        .filter_map(|(_, v)| std::str::from_utf8(v).ok()).map(|o| moderation::censor(&words, &clean_line(o, 80))).filter(|o| !o.is_empty()).collect();
                    if question.is_empty() || !(2..=8).contains(&options.len()) {
                        return bad("A poll needs a question and two to eight choices.");
                    }
                    *slot = Some(Poll { by: id, by_nick: nick, question, options, votes: HashMap::new(), closed: false });
                }
                T_POLL_VOTE => {
                    let Some(p) = slot.as_mut().filter(|p| !p.closed) else {
                        return Err((ERR_NOT_FOUND, "There is no poll running here.".into()));
                    };
                    let choice = m.get_u32(F_COUNT).unwrap_or(u32::MAX) as usize;
                    if choice >= p.options.len() {
                        return bad("That is not one of the choices.");
                    }
                    p.votes.insert(voter, choice);
                }
                T_POLL_CLOSE => {
                    let Some(p) = slot.as_mut().filter(|p| !p.closed) else {
                        return Err((ERR_NOT_FOUND, "There is no poll running here.".into()));
                    };
                    if p.by != id && !can(P_KICK) {
                        return deny("close someone else's poll");
                    }
                    p.closed = true;
                }
                _ => {
                    // GET: the poll as it stands, and which choice is yours
                    return Ok(match slot.as_ref() {
                        Some(p) => {
                            let r = poll_fields(ok, room, p);
                            match p.votes.get(&voter) {
                                Some(v) => r.u32(F_COUNT, *v as u32),
                                None => r,
                            }
                        }
                        None => ok,
                    });
                }
            }
            let ev = poll_fields(Msg::new(E_POLL, 0), room, slot.as_ref().unwrap());
            State::send_to(g, &ev, &members);
            Ok(ok)
        }

        T_CONFIG_GET => {
            if !can(P_ACCOUNTS) {
                return deny("see the server's settings");
            }
            let cfg = st.cfg();
            let mut r = ok;
            for (key, value, kind, help) in settings(&cfg) {
                r = r.str(F_SETTING, &format!("{key}\n{kind}\n{help}\n{value}"));
            }
            Ok(r)
        }

        T_CONFIG_SET => {
            if !can(P_ACCOUNTS) {
                return deny("change the server's settings");
            }
            let key = m.get_str(F_NAME).unwrap_or("");
            let value = m.get_str(F_TEXT).unwrap_or("");
            let mut cfg = (*st.cfg()).clone();
            set_setting(&mut cfg, key, value).map_err(|e| (ERR_BAD_REQUEST, e))?;
            let text = toml::to_string_pretty(&cfg).map_err(|e| (ERR_INTERNAL, e.to_string()))?;
            let path = st.dir.join("config.toml");
            let tmp = st.dir.join("config.toml.tmp");
            std::fs::write(&tmp, text).and_then(|_| std::fs::rename(&tmp, &path)).map_err(|e| (ERR_INTERNAL, format!("Could not save the settings: {e}")))?;
            *st.cfgs.write().unwrap() = Arc::new(cfg);
            let mut g = st.inner.lock().unwrap();
            st.log(&mut g, format!("{author} changed the setting \"{key}\""));
            Ok(ok)
        }

        _ => bad("Unknown request."),
    }
}

/// Nobody may wear someone else's name: a nickname already used by another
/// connected user, or equal to an account name that is not the wearer's
/// own, gets the user's number appended.
fn unique_nick(g: &Inner, id: u32, login: &str, nick: String) -> String {
    let low = nick.to_lowercase();
    let taken = g.users.iter().any(|(uid, s)| *uid != id && s.nick.to_lowercase() == low)
        || (low != login && (low == "guest" && !login.is_empty() || g.accounts.contains_key(&low)));
    if taken {
        let short: String = nick.chars().take(26).collect();
        format!("{short}-{id}")
    } else {
        nick
    }
}

fn is_part_file(p: &Path) -> bool {
    let name = p.file_name().and_then(|n| n.to_str()).unwrap_or("");
    name.starts_with('.') && name.ends_with(".part") && p.symlink_metadata().map(|m| m.is_file()).unwrap_or(false)
}

/// Partial uploads nobody came back for within a week are removed at startup.
fn sweep_parts(dir: &Path, depth: u32) -> u32 {
    let mut removed = 0;
    let Ok(rd) = std::fs::read_dir(dir) else { return 0 };
    for e in rd.flatten() {
        let p = e.path();
        let Ok(md) = p.symlink_metadata() else { continue };
        if md.is_dir() && depth < 32 {
            removed += sweep_parts(&p, depth + 1);
        } else if is_part_file(&p) {
            let old = md.modified().ok().and_then(|t| t.elapsed().ok()).map(|a| a > Duration::from_secs(7 * 86400)).unwrap_or(false);
            if old && std::fs::remove_file(&p).is_ok() {
                removed += 1;
            }
        }
    }
    removed
}

fn valid_login(n: &str) -> bool {
    !(n == "guest" || n.is_empty() || n.len() > 32 || n.chars().any(|c| c.is_control() || c.is_whitespace()))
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
/// Keeps one transfer under a speed limit by sleeping between pieces.
struct Pace {
    limit: u64, // bytes a second, 0 = none
    start: Instant,
    done: u64,
}

impl Pace {
    fn new(kbps: u64) -> Pace {
        Pace { limit: kbps.saturating_mul(1024), start: Instant::now(), done: 0 }
    }
    /// Pieces of about a quarter second each, so a slow limit is smooth.
    fn chunk(&self, max: usize) -> usize {
        if self.limit == 0 { max } else { ((self.limit / 4).max(1024) as usize).min(max) }
    }
    async fn sent(&mut self, n: usize) {
        self.done += n as u64;
        if self.limit > 0 {
            let due = Duration::from_secs_f64(self.done as f64 / self.limit as f64);
            if let Some(wait) = due.checked_sub(self.start.elapsed()) {
                tokio::time::sleep(wait.min(Duration::from_secs(5))).await;
            }
        }
    }
}

/// The settings an administrator can change from a client, in the order
/// shown: (name, value, kind, what it does). Kinds: text, lines, yesno,
/// number, or a list of choices separated by "|".
fn settings(c: &Config) -> Vec<(&'static str, String, &'static str, &'static str)> {
    let yn = |b: bool| if b { "yes".to_string() } else { "no".to_string() };
    vec![
        ("name", c.name.clone(), "text", "The server's name."),
        ("motd", c.motd.clone(), "text", "One line shown in chat when someone connects."),
        ("description", c.description.clone(), "text", "Shown next to the name on trackers."),
        ("welcome", c.welcome.clone(), "lines", "Welcome text or rules shown in a window on connecting. Empty for none."),
        ("require_agreement", yn(c.require_agreement), "yesno", "People must accept the welcome text before they can do anything."),
        ("allow_guest", yn(c.allow_guest), "yesno", "Let people in without an account."),
        ("registration", c.registration.clone(), "closed|open|approval", "Whether people may create their own account."),
        ("max_users", c.max_users.to_string(), "number", "How many people may be connected at once."),
        ("allow_pictures", yn(c.allow_pictures), "yesno", "Profile pictures."),
        ("allow_chat_pictures", yn(c.allow_chat_pictures), "yesno", "Small pictures in chat."),
        ("allow_voice", yn(c.allow_voice), "yesno", "Voice in rooms and private calls."),
        ("allow_music", yn(c.allow_music), "yesno", "Music in rooms."),
        ("history_lines", c.history_lines.to_string(), "number", "Lines of main chat kept for people who connect later."),
        ("upload_quota_mb", c.upload_quota_mb.to_string(), "number", "Megabytes each account may upload in total (0 = no limit)."),
        ("download_kbps", c.download_kbps.to_string(), "number", "Speed limit for each download, in kB/s (0 = none)."),
        ("upload_kbps", c.upload_kbps.to_string(), "number", "Speed limit for each upload, in kB/s (0 = none)."),
        ("slow_seconds", c.slow_seconds.to_string(), "number", "Slow mode: seconds between lines from one person in the main chat (0 = off)."),
        ("blocked_words", c.blocked_words.clone(), "text", "Words starred out in chat, separated by commas. word* also catches longer ones."),
        ("udp_voice", yn(c.udp_voice), "yesno", "Offer voice over UDP, for less delay on poor connections."),
        ("drop_mb", c.drop_mb.to_string(), "number", "Largest file one person may send straight to another, in MB (0 = none)."),
        ("backup_keep", c.backup_keep.to_string(), "number", "Daily backups to keep on the server (0 = make none)."),
    ]
}

fn set_setting(c: &mut Config, key: &str, value: &str) -> Result<(), String> {
    let yn = |v: &str| match v.trim().to_lowercase().as_str() {
        "yes" | "true" | "on" | "1" => Ok(true),
        "no" | "false" | "off" | "0" => Ok(false),
        _ => Err("Answer yes or no.".to_string()),
    };
    let num = |v: &str, max: u64| v.trim().parse::<u64>().ok().filter(|n| *n <= max).ok_or(format!("Give a whole number up to {max}."));
    match key {
        "name" => {
            c.name = clean_line(value, 64);
            if c.name.is_empty() {
                return Err("The server needs a name.".into());
            }
        }
        "motd" => c.motd = clean_line(value, 300),
        "description" => c.description = clean_line(value, 200),
        "welcome" => c.welcome = clean_text(value, 8000),
        "require_agreement" => c.require_agreement = yn(value)?,
        "allow_guest" => c.allow_guest = yn(value)?,
        "registration" => match value.trim() {
            v @ ("closed" | "open" | "approval") => c.registration = v.to_string(),
            _ => return Err("Use closed, open or approval.".into()),
        },
        "max_users" => c.max_users = num(value, 100_000)?.max(1) as usize,
        "allow_pictures" => c.allow_pictures = yn(value)?,
        "allow_chat_pictures" => c.allow_chat_pictures = yn(value)?,
        "allow_voice" => c.allow_voice = yn(value)?,
        "allow_music" => c.allow_music = yn(value)?,
        "history_lines" => c.history_lines = num(value, 10_000)? as usize,
        "upload_quota_mb" => c.upload_quota_mb = num(value, 100_000_000)?,
        "download_kbps" => c.download_kbps = num(value, 100_000_000)?,
        "upload_kbps" => c.upload_kbps = num(value, 100_000_000)?,
        "slow_seconds" => c.slow_seconds = num(value, 3600)? as u32,
        "blocked_words" => c.blocked_words = clean_line(value, 2000),
        "udp_voice" => c.udp_voice = yn(value)?,
        "drop_mb" => c.drop_mb = num(value, 100_000)?,
        "backup_keep" => c.backup_keep = num(value, 365)? as u32,
        _ => return Err("That setting cannot be changed from here.".into()),
    }
    Ok(())
}

/// Delete files older than their folder's expire_days. Returns how many went.
fn expire_files(st: &State) -> u32 {
    fn walk(dir: &Path, cutoff: SystemTime, depth: u32) -> u32 {
        let mut n = 0;
        let Ok(rd) = std::fs::read_dir(dir) else { return 0 };
        for e in rd.flatten() {
            let p = e.path();
            let Ok(meta) = p.symlink_metadata() else { continue };
            if meta.is_dir() {
                if depth < 32 {
                    n += walk(&p, cutoff, depth + 1);
                }
            } else if meta.is_file() && !is_part_file(&p) && meta.modified().map(|t| t < cutoff).unwrap_or(false) && std::fs::remove_file(&p).is_ok() {
                n += 1;
            }
        }
        n
    }
    let mut n = 0;
    for r in st.cfg().folders.iter().filter(|r| r.expire_days > 0) {
        let Ok(dir) = st.resolve(&r.path, true) else { continue };
        if dir == st.root && norm(&r.path).is_empty() {
            continue; // a rule with no folder named never empties the whole share
        }
        if let Some(cutoff) = SystemTime::now().checked_sub(Duration::from_secs(r.expire_days as u64 * 86400)) {
            n += walk(&dir, cutoff, 0);
        }
    }
    n
}

async fn transfer<S: Stream>(mut tls: S, st: Arc<State>, first: Msg) -> Res<()> {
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
            let mut pace = Pace::new(st.cfg().download_kbps);
            while left > 0 {
                let want = left.min(pace.chunk(buf.len()) as u64) as usize;
                let n = f.read(&mut buf[..want]).await?;
                if n == 0 {
                    break; // file shrank underneath us
                }
                timeout(stall, tls.write_all(&buf[..n])).await??;
                left -= n as u64;
                pace.sent(n).await;
            }
            tls.flush().await?;
            let _ = tls.shutdown().await;
        }
        XferKind::Upload { final_path } => {
            let is_drop = final_path.parent() == Some(st.dir.join("drops").as_path());
            // Two uploads writing the same partial file would corrupt it.
            if !st.inner.lock().unwrap().uploading.insert(x.path.clone()) {
                send_now(&mut tls, error(first.txn, ERR_EXISTS, "That file is already being uploaded.")).await?;
                return Ok(());
            }
            struct Busy(Arc<State>, PathBuf);
            impl Drop for Busy {
                fn drop(&mut self) {
                    self.0.inner.lock().unwrap().uploading.remove(&self.1);
                }
            }
            let _busy = Busy(st.clone(), x.path.clone());
            // 0644: uploads are never given an execute bit, and nothing on
            // the server ever opens them except to send the bytes back.
            let mut f = tokio::fs::OpenOptions::new().write(true).create(true).truncate(false).mode(if is_drop { 0o600 } else { 0o644 }).open(&x.path).await?;
            f.set_len(x.offset).await?;
            f.seek(io::SeekFrom::Start(x.offset)).await?;
            send_now(&mut tls, ok).await?;
            let mut left = x.size - x.offset;
            let mut pace = Pace::new(st.cfg().upload_kbps);
            while left > 0 {
                let want = left.min(pace.chunk(buf.len()) as u64) as usize;
                let n = timeout(stall, tls.read(&mut buf[..want])).await??;
                if n == 0 && is_drop {
                    let _ = tokio::fs::remove_file(&x.path).await; // sent again from the start
                    return Err("a file for one person was interrupted".into());
                }
                if n == 0 {
                    f.flush().await?;
                    return Err("upload interrupted; the partial file was kept for resume".into());
                }
                f.write_all(&buf[..n]).await?;
                left -= n as u64;
                pace.sent(n).await; // reading slowly is what slows the sender down
            }
            f.flush().await?;
            f.sync_all().await?;
            drop(f);
            let done = if final_path.exists() {
                error(0, ERR_EXISTS, "A file with that name appeared during the upload.")
            } else {
                tokio::fs::rename(&x.path, &final_path).await?;
                if is_drop {
                    send_now(&mut tls, Msg::new(T_XFER | T_OK, 1)).await?;
                    let _ = tls.shutdown().await;
                    return Ok(());
                }
                let mut g = st.inner.lock().unwrap();
                *g.usage.entry(x.who.clone()).or_insert(0) += x.size;
                st.save_json("usage.json", &g.usage);
                let shown = final_path.strip_prefix(&st.root).unwrap_or(&final_path).display().to_string();
                st.log(&mut g, format!("{} uploaded {shown}", x.who));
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
    let written = std::fs::read_to_string(&cfg_path)?;
    let cfg: Config = toml::from_str(&written)?;
    for name in unknown_settings(&written) {
        eprintln!("kodiakd: {} has a setting that means nothing where it stands and is ignored: {name}", cfg_path.display());
    }
    if !dir.join("cert.der").exists() || !dir.join("key.der").exists() {
        let ck = rcgen::generate_simple_self_signed(vec!["kodiak".to_string()])?;
        write_private(&dir.join("cert.der"), ck.cert.der())?;
        write_private(&dir.join("key.der"), &ck.key_pair.serialize_der())?;
        println!("kodiakd: generated a new server certificate");
    }
    // A server that has never had sounds gets the built-in set. Once the
    // folder exists it is the administrators' to change: nothing they
    // remove comes back by itself ("kodiakd sounds" puts back what is missing).
    if !dir.join("sounds").exists() {
        let n = install_sounds(dir)?;
        println!("kodiakd: added {n} default sounds");
    }
    Ok(cfg)
}

/// Write each built-in sound that is not already there. Never overwrites.
fn install_sounds(dir: &Path) -> Res<usize> {
    let folder = dir.join("sounds");
    std::fs::create_dir_all(&folder)?;
    let mut added = 0;
    for (name, pcm) in sounds::defaults() {
        let path = folder.join(format!("{name}.pcm"));
        if !path.exists() {
            std::fs::write(path, pcm)?;
            added += 1;
        }
    }
    Ok(added)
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
            if !valid_login(&n) {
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
            accounts.insert(n.clone(), Account { hash: hash_password(&pw), perms, pending: false, about: String::new(), keys: Vec::new(), pubkey: String::new() });
            println!("added {n}");
        }
        (Some("passwd"), Some(n)) => {
            let a = accounts.get_mut(&n).ok_or("no such account")?;
            a.hash = hash_password(&read_password(&format!("New password for {n}: "))?);
            a.keys.clear(); // see T_ACCT_SET
            println!("password changed for {n}; its login keys were removed");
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
    let mut accounts: HashMap<String, Account> = load_json(&dir.join("accounts.json"));
    for a in accounts.values_mut() {
        if a.perms == P_ADMIN_V0 {
            a.perms = P_ADMIN; // admins made before 0.2 get the permissions added since
        }
    }
    if accounts.is_empty() {
        println!("kodiakd: no accounts yet. Create one with: kodiakd user add NAME --admin");
    }
    let mut inner = Inner {
        next_msg: now() * 1000, // carries on above every number given out before
        next_post: news.iter().map(|p| p.id).max().unwrap_or(0),
        news,
        accounts,
        history: load_json(&dir.join("history.json")),
        mail: load_json(&dir.join("mail.json")),
        bans: load_json(&dir.join("bans.json")),
        usage: load_json(&dir.join("usage.json")),
        comments: load_json(&dir.join("comments.json")),
        assets: load_assets(&dir),
        invites: load_json(&dir.join("invites.json")),
        drops: more::load_drops(&dir),
        ..Default::default()
    };
    more::load_rooms(&dir, &mut inner);
    let Inner { mail, accounts, .. } = &mut inner;
    mail.retain(|name, _| accounts.contains_key(name)); // deleted from the command line
    let udp = match tokio::net::UdpSocket::bind((cfg.bind.as_str(), cfg.port)).await {
        Ok(s) => Some(s),
        Err(e) => {
            println!("kodiakd: no UDP voice ({e}); voice uses the normal connection");
            None
        }
    };
    let mut boot = [0u8; 8];
    rand::thread_rng().fill_bytes(&mut boot);
    let st = Arc::new(State { boot: u64::from_be_bytes(boot), udp, root: dir.join("files").canonicalize()?, dir, cfgs: RwLock::new(Arc::new(cfg.clone())), inner: Mutex::new(inner) });

    if st.udp.is_some() {
        tokio::spawn(udp::serve(st.clone()));
    }
    if cfg.web_port != 0 {
        web::start(st.clone(), &cfg).await?;
    }

    let swept = sweep_parts(&st.root, 0);
    if swept > 0 {
        println!("kodiakd: removed {swept} abandoned partial upload(s)");
    }
    let listener = TcpListener::bind((cfg.bind.as_str(), cfg.port)).await?;
    println!("kodiakd: \"{}\" listening on {}:{}", cfg.name, cfg.bind, cfg.port);
    println!("kodiakd: sharing {}", st.root.display());
    println!("kodiakd: certificate fingerprint (SHA-256):\n  {fp}");

    {
        // chat history is written out once a minute, when it has changed
        let st = st.clone();
        tokio::spawn(async move {
            loop {
                tokio::time::sleep(Duration::from_secs(60)).await;
                let mut g = st.inner.lock().unwrap();
                if g.history_dirty {
                    g.history_dirty = false;
                    st.save_history(&g);
                }
            }
        });
    }

    {
        // files in folders with expire_days are removed once they are that old
        let st = st.clone();
        tokio::spawn(async move {
            loop {
                let st2 = st.clone();
                let n = tokio::task::spawn_blocking(move || expire_files(&st2)).await.unwrap_or(0);
                if n > 0 {
                    let mut g = st.inner.lock().unwrap();
                    st.log(&mut g, format!("removed {n} expired file(s)"));
                }
                tokio::time::sleep(Duration::from_secs(3600)).await;
            }
        });
    }

    {
        // the drawing game moves on by the second; permanent rooms are
        // written out by this one task, so an older copy never wins
        let st = st.clone();
        tokio::spawn(async move {
            let mut saved = Instant::now();
            loop {
                tokio::time::sleep(Duration::from_secs(1)).await;
                let rooms = {
                    let mut g = st.inner.lock().unwrap();
                    more::tick(&mut g);
                    let due = g.rooms_now || (g.rooms_dirty && saved.elapsed() > Duration::from_secs(60));
                    if due {
                        g.rooms_now = false;
                        g.rooms_dirty = false;
                        saved = Instant::now();
                    }
                    due.then(|| more::kept_rooms(&g))
                };
                if let Some(rooms) = rooms {
                    let st = st.clone();
                    let _ = tokio::task::spawn_blocking(move || st.save_json("rooms.json", &rooms)).await;
                }
            }
        });
    }

    {
        // the daily backup, and files nobody came for
        let st = st.clone();
        tokio::spawn(async move {
            loop {
                let st2 = st.clone();
                let made = tokio::task::spawn_blocking(move || {
                    more::sweep_drops(&st2);
                    more::nightly(&st2.dir, st2.cfg().backup_keep).map_err(|e| e.to_string())
                }).await.unwrap_or(Ok(None));
                let text = match made {
                    Ok(None) => None,
                    Ok(Some(name)) => Some(format!("made the daily backup, {name}")),
                    Err(e) => Some(format!("could not make the daily backup: {e}")),
                };
                if let Some(text) = text {
                    println!("kodiakd: {text}");
                    st.log(&mut st.inner.lock().unwrap(), text);
                }
                tokio::time::sleep(Duration::from_secs(900)).await;
            }
        });
    }

    for entry in cfg.trackers.clone() {
        let st = st.clone();
        tokio::spawn(async move {
            let mut said = String::new();
            loop {
                let now = match announce(&st, &entry).await {
                    Ok(()) => format!("listed on tracker {entry}"),
                    Err(e) => format!("could not reach tracker {entry}: {e}"),
                };
                if now != said {
                    println!("kodiakd: {now}");
                    said = now;
                }
                // announce every two minutes; try again sooner after a failure
                let wait = if said.starts_with("listed") { 120 } else { 20 };
                tokio::time::sleep(Duration::from_secs(wait)).await;
            }
        });
    }

    // systemd stops services with SIGTERM
    let mut term = tokio::signal::unix::signal(tokio::signal::unix::SignalKind::terminate())?;
    let live = Arc::new(tokio::sync::Semaphore::new(cfg.max_users * 4 + 16));
    loop {
        tokio::select! {
            _ = async { tokio::select! { _ = tokio::signal::ctrl_c() => {}, _ = term.recv() => {} } } => {
                println!("kodiakd: shutting down");
                let g = st.inner.lock().unwrap();
                st.save_history(&g);
                st.save_json("rooms.json", &more::kept_rooms(&g));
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

// ---------------------------------------------------------------- tracker

/// Accepts any certificate, or only the one with a given SHA-256
/// fingerprint when the tracker entry is written "host:port#FINGERPRINT".
/// Announcing to a tracker only sends information that is public anyway.
#[derive(Debug)]
struct PinVerifier {
    pin: Option<Vec<u8>>,
    algs: rustls::crypto::WebPkiSupportedAlgorithms,
}

impl rustls::client::danger::ServerCertVerifier for PinVerifier {
    fn verify_server_cert(
        &self,
        end_entity: &rustls::pki_types::CertificateDer<'_>,
        _intermediates: &[rustls::pki_types::CertificateDer<'_>],
        _server_name: &rustls::pki_types::ServerName<'_>,
        _ocsp: &[u8],
        _now: rustls::pki_types::UnixTime,
    ) -> Result<rustls::client::danger::ServerCertVerified, rustls::Error> {
        match &self.pin {
            Some(p) if Sha256::digest(end_entity.as_ref()).as_slice() != p.as_slice() => {
                Err(rustls::Error::General("tracker fingerprint does not match".into()))
            }
            _ => Ok(rustls::client::danger::ServerCertVerified::assertion()),
        }
    }
    fn verify_tls12_signature(
        &self,
        message: &[u8],
        cert: &rustls::pki_types::CertificateDer<'_>,
        dss: &rustls::DigitallySignedStruct,
    ) -> Result<rustls::client::danger::HandshakeSignatureValid, rustls::Error> {
        rustls::crypto::verify_tls12_signature(message, cert, dss, &self.algs)
    }
    fn verify_tls13_signature(
        &self,
        message: &[u8],
        cert: &rustls::pki_types::CertificateDer<'_>,
        dss: &rustls::DigitallySignedStruct,
    ) -> Result<rustls::client::danger::HandshakeSignatureValid, rustls::Error> {
        rustls::crypto::verify_tls13_signature(message, cert, dss, &self.algs)
    }
    fn supported_verify_schemes(&self) -> Vec<rustls::SignatureScheme> {
        self.algs.supported_schemes()
    }
}

/// Tell one tracker about this server. Called every two minutes.
async fn announce(st: &Arc<State>, entry: &str) -> Res<()> {
    let (addr, pin) = match entry.split_once('#') {
        Some((a, f)) => {
            let bytes: Result<Vec<u8>, _> = f.split(':').map(|h| u8::from_str_radix(h, 16)).collect();
            (a, Some(bytes.map_err(|_| "bad tracker fingerprint")?))
        }
        None => (entry, None),
    };
    let addr = if addr.contains(':') { addr.to_string() } else { format!("{addr}:10701") };
    #[allow(deprecated)]
    let provider = Arc::new(rustls::crypto::ring::default_provider());
    let algs = provider.signature_verification_algorithms;
    let cfg = rustls::ClientConfig::builder_with_provider(provider)
        .with_protocol_versions(&[&rustls::version::TLS13])?
        .dangerous()
        .with_custom_certificate_verifier(Arc::new(PinVerifier { pin, algs }))
        .with_no_client_auth();
    let tcp = timeout(Duration::from_secs(10), TcpStream::connect(&addr)).await??;
    let name = rustls::pki_types::ServerName::try_from("kodiak")?;
    let mut tls = timeout(Duration::from_secs(10), tokio_rustls::TlsConnector::from(Arc::new(cfg)).connect(name, tcp)).await??;
    let users = st.inner.lock().unwrap().users.len() as u32;
    let mut m = Msg::new(T_TRK_REGISTER, 1)
        .str(F_NAME, &st.cfg().name)
        .str(F_TEXT, &st.cfg().description)
        .u16(F_PORT, st.cfg().port)
        .u32(F_COUNT, users);
    if !st.cfg().public_host.is_empty() {
        m = m.str(F_HOST, &st.cfg().public_host);
    }
    if !st.cfg().tracker_password.is_empty() {
        m = m.str(F_PASSWORD, &st.cfg().tracker_password);
    }
    tls.write_all(&m.encode()).await?;
    tls.flush().await?;
    let reply = timeout(Duration::from_secs(10), read_frame(&mut tls)).await??;
    if reply.ty != (T_TRK_REGISTER | T_OK) {
        return Err(reply.get_str(F_TEXT).unwrap_or("the tracker refused").to_string().into());
    }
    Ok(())
}

struct Listing {
    ip: IpAddr,
    host: String,
    port: u16,
    name: String,
    desc: String,
    users: u32,
    seen: Instant,
}

/// `kodiakd tracker`: a directory of servers. Servers announce themselves
/// every two minutes; clients ask for the list. Entries expire after six.
async fn run_tracker(dir: PathBuf, cfg: Config) -> Res<()> {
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
    let list: Arc<Mutex<Vec<Listing>>> = Arc::new(Mutex::new(Vec::new()));
    let listener = TcpListener::bind((cfg.bind.as_str(), cfg.tracker_port)).await?;
    println!("kodiakd: tracker listening on {}:{}", cfg.bind, cfg.tracker_port);
    println!("kodiakd: certificate fingerprint (SHA-256):\n  {fp}");
    let live = Arc::new(tokio::sync::Semaphore::new(256));
    let password = Arc::new(cfg.tracker_password.clone());
    loop {
        tokio::select! {
            _ = tokio::signal::ctrl_c() => return Ok(()),
            acc = listener.accept() => {
                let Ok((tcp, addr)) = acc else { continue };
                let Ok(permit) = live.clone().try_acquire_owned() else { continue };
                let (a, l, pw) = (acceptor.clone(), list.clone(), password.clone());
                tokio::spawn(async move {
                    let _ = tracker_conn(tcp, addr, a, l, pw).await;
                    drop(permit);
                });
            }
        }
    }
}

async fn tracker_conn(tcp: TcpStream, addr: SocketAddr, acceptor: TlsAcceptor, list: Arc<Mutex<Vec<Listing>>>, password: Arc<String>) -> Res<()> {
    let mut tls = timeout(Duration::from_secs(10), acceptor.accept(tcp)).await??;
    let m = timeout(Duration::from_secs(15), read_frame(&mut tls)).await??;
    let reply = match m.ty {
        T_TRK_REGISTER => {
            let name = clean_line(m.get_str(F_NAME).unwrap_or(""), 60);
            let port = m.get_u16(F_PORT).unwrap_or(0);
            let host = clean_line(m.get_str(F_HOST).unwrap_or(""), 255);
            let host_ok = host.chars().all(|c| c.is_ascii_alphanumeric() || ".-:".contains(c));
            if !password.is_empty() && m.get_str(F_PASSWORD) != Some(password.as_str()) {
                error(m.txn, ERR_AUTH, "This tracker needs a password.")
            } else if name.is_empty() || port == 0 || !host_ok {
                error(m.txn, ERR_BAD_REQUEST, "Incomplete listing.")
            } else {
                let mut g = list.lock().unwrap();
                g.retain(|e| e.seen.elapsed() < Duration::from_secs(360) && !(e.ip == addr.ip() && e.port == port));
                if g.iter().filter(|e| e.ip == addr.ip()).count() >= 4 || g.len() >= 2000 {
                    error(m.txn, ERR_FULL, "Too many listings.")
                } else {
                    g.push(Listing {
                        ip: addr.ip(),
                        host: if host.is_empty() { addr.ip().to_string() } else { host },
                        port,
                        name,
                        desc: clean_line(m.get_str(F_TEXT).unwrap_or(""), 200),
                        users: m.get_u32(F_COUNT).unwrap_or(0),
                        seen: Instant::now(),
                    });
                    Msg::new(T_TRK_REGISTER | T_OK, m.txn)
                }
            }
        }
        T_TRK_LIST => {
            let mut g = list.lock().unwrap();
            g.retain(|e| e.seen.elapsed() < Duration::from_secs(360));
            let mut r = Msg::new(T_TRK_LIST | T_OK, m.txn);
            for e in g.iter() {
                let mut b = Vec::new();
                b.extend_from_slice(&e.port.to_be_bytes());
                b.extend_from_slice(&e.users.to_be_bytes());
                b.extend_from_slice(&(e.host.len() as u16).to_be_bytes());
                b.extend_from_slice(e.host.as_bytes());
                b.extend_from_slice(&(e.name.len() as u16).to_be_bytes());
                b.extend_from_slice(e.name.as_bytes());
                b.extend_from_slice(e.desc.as_bytes());
                r = r.bytes(F_SERVER, b);
            }
            r
        }
        _ => error(m.txn, ERR_BAD_REQUEST, "This is a tracker, not a server."),
    };
    send_now(&mut tls, reply).await?;
    let _ = tls.shutdown().await;
    Ok(())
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
        Some("tracker") => {
            let cfg = init(&dir)?;
            tokio::runtime::Runtime::new()?.block_on(run_tracker(dir.clone(), cfg))
        }
        Some("init") => init(&dir).map(|_| println!("kodiakd: data folder ready at {}", dir.display())),
        Some("user") => {
            init(&dir)?;
            user_command(&dir, &args[1..])
        }
        Some("sounds") => {
            init(&dir)?;
            let n = install_sounds(&dir)?;
            println!("kodiakd: {n} default sounds put back (restart the server to use them)");
            Ok(())
        }
        Some("invite") => {
            init(&dir)?;
            more::invite_command(&dir, &args[1..])
        }
        Some("backup") => backup::save(&dir, &args[1..]),
        Some("restore") => backup::restore(&dir, &args[1..]),
        Some("fingerprint") => {
            init(&dir)?;
            println!("{}", fingerprint(&std::fs::read(dir.join("cert.der"))?));
            Ok(())
        }
        _ => {
            println!("kodiakd {} - Kodiak server\n\nusage: kodiakd [--data DIR] [run | tracker | init | fingerprint | sounds | invite | backup | restore | user ...]\n\n  run          start the server (default)\n  tracker      run a server directory instead (port 10701)\n  init         create the data folder and certificate\n  fingerprint  print the certificate fingerprint clients will see\n  sounds       put back any of the built-in sounds that were removed\n  invite [USES] [DAYS]        a code that lets someone create an account (while the server is stopped)\n  backup FILE [--with-files]  save everything but the shared files (or those too) to a .tar.gz\n  restore FILE                put a backup back; what was there is kept beside it\n  user list | add NAME [--admin] [--perms N] | passwd NAME | perms NAME N | del NAME\n\nData folder: --data DIR, or $KODIAK_DATA, or ~/.kodiakd", env!("CARGO_PKG_VERSION"));
            Ok(())
        }
    })();
    if let Err(e) = result {
        eprintln!("kodiakd: {e}");
        std::process::exit(1);
    }
}
