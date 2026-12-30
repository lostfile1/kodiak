//! Added in 0.8: private messages that wait, rooms that stay, invites,
//! files sent to one person, the drawing game and the nightly backup.
use super::*;

// ---------------------------------------------------------------- private messages that wait

/// A sealed message can only be read where its key is, so it waits for a
/// session that has that key; a plain one goes to any.
fn can_read(s: &Session, m: &Mail) -> bool {
    m.sealed.is_empty() || s.pubkey.as_deref().map(|k| m.to_key.is_empty() || hex(k) == m.to_key).unwrap_or(false)
}

fn pm_event(g: &Inner, m: &Mail, late: bool) -> Msg {
    let from = g.users.iter().find(|(_, s)| s.login == m.from).map(|(k, _)| *k).unwrap_or(0);
    let mut ev = Msg::new(E_PM, 0).u32(F_USER_ID, from).str(F_NICK, &m.nick).u64(F_TIME, m.time).str(F_AUTHOR, &m.from);
    if late {
        ev = ev.u32(F_FLAGS, FL_LATE);
    }
    match unhex(&m.sealed) {
        Some(b) if !b.is_empty() => ev = ev.bytes(F_SEALED, b),
        _ => ev = ev.str(F_TEXT, &m.text),
    }
    if m.file {
        ev = ev.u8(F_KIND, 1);
    }
    match unhex(&m.key) {
        Some(k) if k.len() == 32 => ev.bytes(F_PUBKEY, k),
        _ => ev,
    }
}

fn unhex(s: &str) -> Option<Vec<u8>> {
    if !s.is_ascii() || !s.len().is_multiple_of(2) {
        return None;
    }
    (0..s.len()).step_by(2).map(|i| u8::from_str_radix(&s[i..i + 2], 16).ok()).collect()
}

/// PM_SEND with an account's name instead of a user number.
pub fn pm_to_member(st: &State, id: u32, login: &str, to: &str, m: &Msg, sealed: Option<Vec<u8>>, text: String) -> Reply {
    let ok = Msg::new(m.ty | T_OK, m.txn);
    if login.is_empty() {
        return deny("write to members who are away (you need an account)");
    }
    let to = to.trim().to_lowercase();
    let mut g = st.inner.lock().unwrap();
    if !g.accounts.get(&to).map(|a| !a.pending).unwrap_or(false) {
        return Err((ERR_NOT_FOUND, "There is no member with that name.".into()));
    }
    let Some(s) = g.users.get(&id) else { return bad("Not connected.") };
    let mail = Mail {
        from: login.to_string(), time: now(), text, nick: s.nick.clone(), pm: true, file: m.get(F_KIND) == Some(&[1]),
        to_key: m.get(F_PUBKEY).filter(|k| k.len() == 32).map(hex).unwrap_or_default(),
        sealed: sealed.map(|b| hex(&b)).unwrap_or_default(), key: s.pubkey.as_deref().map(hex).unwrap_or_default(),
    };
    let there: Vec<u32> = g.users.iter().filter(|(_, s)| s.login == to && can_read(s, &mail)).map(|(k, _)| *k).collect();
    if !there.is_empty() {
        State::send_to(&g, &pm_event(&g, &mail, false), &there);
        return Ok(ok);
    }
    let boxed = g.mail.entry(to).or_default();
    if boxed.len() >= 50 {
        return Err((ERR_FULL, "Too many messages are waiting for them already.".into()));
    }
    boxed.push(mail);
    st.save_json("mail.json", &g.mail);
    Ok(ok.u32(F_FLAGS, FL_LATE))
}

/// Hand over what was kept for an account that has just logged in.
pub fn deliver(st: &State, g: &mut Inner, login: &str, id: u32) {
    let Some(list) = g.mail.remove(login) else { return };
    let Some(s) = g.users.get(&id) else {
        g.mail.insert(login.to_string(), list);
        return;
    };
    let total = list.len();
    let (now_, mut later): (Vec<Mail>, Vec<Mail>) = list.into_iter().partition(|m| can_read(s, m));
    later.retain(|m| m.time + 90 * 86400 > now()); // for a key that is not coming back
    for m in &now_ {
        let ev = if m.pm { pm_event(g, m, true) } else { Msg::new(E_MAIL, 0).str(F_AUTHOR, &m.from).str(F_TEXT, &m.text).u64(F_TIME, m.time) };
        State::send_to(g, &ev, &[id]);
    }
    if !later.is_empty() {
        let n = later.len();
        let what = format!("{n} encrypted message{} waiting for you. Log in with the Kodiak program, on the computer you last used it on, to read {}.", if n == 1 { " is" } else { "s are" }, if n == 1 { "it" } else { "them" });
        State::send_to(g, &Msg::new(E_MAIL, 0).str(F_AUTHOR, "The server").str(F_TEXT, &what).u64(F_TIME, now()), &[id]);
        g.mail.insert(login.to_string(), later.clone());
    }
    if later.len() != total {
        st.save_json("mail.json", &g.mail);
    }
}

// ---------------------------------------------------------------- rooms that stay

#[derive(Serialize, Deserialize, Default)]
#[serde(default)]
pub struct SavedRoom {
    name: String,
    password: Option<String>,
    topic: String,
    owner: String,
    slow: u32,
    history: Vec<Line>,
    /// Strokes in hexadecimal.
    board: Vec<String>,
}

pub fn kept_rooms(g: &Inner) -> Vec<SavedRoom> {
    let mut rooms: Vec<(&u32, &Room)> = g.rooms.iter().filter(|(_, r)| r.keep).collect();
    rooms.sort_by_key(|(id, _)| **id);
    rooms.into_iter().map(|(_, r)| SavedRoom {
        name: r.name.clone(), password: r.password.clone(), topic: r.topic.clone(), owner: r.owner.clone(), slow: r.slow,
        history: r.history.iter().cloned().collect(), board: r.board.iter().map(|b| hex(b)).collect(),
    }).collect()
}

pub fn load_rooms(dir: &Path, g: &mut Inner) {
    let saved: Vec<SavedRoom> = load_json(&dir.join("rooms.json"));
    for r in saved {
        g.next_room += 1;
        let owner = if g.accounts.contains_key(&r.owner) { r.owner } else { String::new() };
        let board: VecDeque<Arc<Vec<u8>>> = r.board.iter().filter_map(|s| unhex(s)).filter(|b| moderation::valid_stroke(b)).map(Arc::new).collect();
        g.rooms.insert(g.next_room, Room {
            name: r.name, password: r.password, topic: r.topic, owner, slow: r.slow, history: r.history.into(), keep: true,
            board_bytes: board.iter().map(|b| b.len()).sum(), board, ..Room::empty()
        });
    }
}

/// An account was deleted. Whoever takes its name next must not find its
/// rooms and files; the rooms are left to the moderators.
pub fn forget(g: &mut Inner, login: &str) {
    for r in g.rooms.values_mut().filter(|r| r.owner == login) {
        r.owner.clear();
        g.rooms_now = true;
    }
    g.drops.retain(|_, d| d.to != login && d.from != login);
}

/// ROOM_SET with FLAGS: 1 the room stays when everyone has left and through
/// restarts, 0 it does not.
pub fn keep_room(g: &mut Inner, room: u32, on: bool) -> Result<(), (u16, String)> {
    let kept = g.rooms.values().filter(|r| r.keep).count();
    let Some(r) = g.rooms.get(&room) else { return Err((ERR_NOT_FOUND, "That room has closed.".into())) };
    if on && !r.keep {
        if r.owner.starts_with('#') || r.owner.is_empty() {
            return Err((ERR_DENIED, "Only a room run by someone with an account can stay.".into()));
        }
        if kept >= 100 || g.rooms.values().filter(|o| o.keep && o.owner == r.owner).count() >= 5 {
            return Err((ERR_FULL, "There are enough permanent rooms already (five for each person).".into()));
        }
    }
    let r = g.rooms.get_mut(&room).unwrap();
    r.keep = on;
    if !on && r.members.is_empty() {
        g.rooms.remove(&room);
        State::broadcast(g, &Msg::new(E_ROOM_CLOSED, 0).u32(F_ROOM_ID, room), None, 0);
    }
    g.rooms_now = true;
    Ok(())
}

// ---------------------------------------------------------------- invites

#[derive(Serialize, Deserialize, Clone)]
pub struct Invite {
    by: String,
    left: u32,
    expires: u64,
}

const LETTERS: &[u8] = b"abcdefghjkmnpqrstuvwxyz23456789"; // none that look like another

pub fn new_invite(g: &mut Inner, by: &str, uses: u32, days: u64) -> String {
    g.invites.retain(|_, i| i.left > 0 && i.expires > now());
    let mut raw = [0u8; 16];
    rand::rngs::OsRng.fill_bytes(&mut raw);
    let code: String = raw.iter().map(|b| LETTERS[*b as usize % LETTERS.len()] as char).collect();
    g.invites.insert(code.clone(), Invite { by: by.to_string(), left: uses.clamp(1, 100), expires: now() + days.clamp(1, 365) * 86400 });
    code
}

/// Is this code good? With `take`, use it up once.
pub fn use_invite(g: &mut Inner, code: &str, take: bool) -> bool {
    let code = code.trim().to_lowercase();
    let good = g.invites.get(&code).map(|i| i.left > 0 && i.expires > now()).unwrap_or(false);
    if good && take {
        if let Some(i) = g.invites.get_mut(&code) {
            i.left -= 1;
            if i.left == 0 {
                g.invites.remove(&code);
            }
        }
    }
    good
}

/// `kodiakd invite [USES] [DAYS]`, while the server is stopped.
pub fn invite_command(dir: &Path, args: &[String]) -> Res<()> {
    let n = |i: usize, d: u64| args.get(i).map(|a| a.parse::<u64>()).unwrap_or(Ok(d));
    let (uses, days) = (n(0, 1)?, n(1, 7)?);
    let path = dir.join("invites.json");
    let mut g = Inner { invites: load_json(&path), ..Default::default() };
    let code = new_invite(&mut g, "the command line", uses.min(100) as u32, days);
    write_private(&path, &serde_json::to_vec_pretty(&g.invites)?)?;
    println!("{code}");
    eprintln!("Good for {uses} new account(s) within {days} day(s). If the server is running, make invites in the client instead: it only reads this file when it starts.");
    Ok(())
}

// ---------------------------------------------------------------- a file for one person

/// A file on its way to one person. The sender's program encrypts it, so
/// what lies here is of no use to anyone else, the server included.
#[derive(Serialize, Deserialize, Clone)]
pub struct Parcel {
    from: String,
    to: String,
    size: u64,
    expires: u64,
}

/// Kept in a file, so that what is waiting is still there after a restart.
fn save_drops(st: &State, g: &Inner) {
    let all: HashMap<String, &Parcel> = g.drops.iter().map(|(k, d)| (hex(k), d)).collect();
    st.save_json("drops.json", &all);
}

pub fn load_drops(dir: &Path) -> HashMap<[u8; 16], Parcel> {
    let all: HashMap<String, Parcel> = load_json(&dir.join("drops.json"));
    all.into_iter().filter_map(|(k, d)| Some((unhex(&k)?.try_into().ok()?, d))).collect()
}

fn drop_path(st: &State, d: &[u8; 16]) -> PathBuf {
    st.dir.join("drops").join(hex(d))
}

/// Files nobody fetched in two days go, and so does anything unknown.
pub fn sweep_drops(st: &State) {
    let keep: std::collections::HashSet<String> = {
        let mut g = st.inner.lock().unwrap();
        let n = g.drops.len();
        g.drops.retain(|_, d| d.expires > now());
        if g.drops.len() != n {
            save_drops(st, &g);
        }
        g.drops.keys().map(|k| hex(k)).collect()
    };
    let Ok(rd) = std::fs::read_dir(st.dir.join("drops")) else { return };
    for e in rd.flatten() {
        let name = e.file_name().to_string_lossy().trim_start_matches('.').trim_end_matches(".part").to_string();
        if name.len() == 32 && !keep.contains(&name) {
            let _ = std::fs::remove_file(e.path());
        }
    }
}

// ---------------------------------------------------------------- drawing and guessing

pub struct Guess {
    drawer: u32,
    word: &'static str,
    ends: Instant,
    /// Between two turns: the next one starts then.
    pause: bool,
    got: Vec<u32>,
    queue: VecDeque<u32>,
    scores: HashMap<u32, (String, u32)>,
}

impl Guess {
    pub fn may_draw(&self, id: u32) -> bool {
        !self.pause && self.drawer == id
    }
}

/// For lines changed after they were said.
pub fn gives_away(g: &Inner, room: u32, text: &str) -> bool {
    g.rooms.get(&room).and_then(|r| r.guess.as_ref()).map(|x| !x.pause && plain(text).contains(&plain(x.word))).unwrap_or(false)
}

const TURN: u64 = 80;
const WORDS: &[&str] = &[
    "anchor", "apple", "axe", "balloon", "banana", "bat", "bear", "bed", "bee", "bell", "bicycle", "boat", "book", "bottle", "bow", "bread", "bridge", "broom", "bus", "butterfly", "cactus", "cake", "camel",
    "camera", "candle", "car", "carrot", "castle", "cat", "chair", "cherry", "clock", "cloud", "clown", "coffee", "comb", "compass", "computer", "cookie", "cow", "crab", "crown", "cup", "dice", "dog", "dolphin",
    "door", "dragon", "drum", "duck", "ear", "elephant", "envelope", "eye", "feather", "fire", "fish", "flag", "flower", "fork", "frog", "ghost", "giraffe", "glasses", "glove", "grapes", "guitar", "hammer", "hand",
    "hat", "heart", "helicopter", "horse", "house", "igloo", "island", "jellyfish", "key", "kite", "ladder", "lamp", "leaf", "lighthouse", "lion", "lobster", "magnet", "map", "mermaid", "microphone", "monkey",
    "moon", "mountain", "mouse", "mushroom", "nose", "octopus", "owl", "palm tree", "pencil", "penguin", "piano", "pig", "pirate", "pizza", "planet", "potato", "pumpkin", "pyramid", "rabbit", "rainbow", "robot",
    "rocket", "ruler", "sailboat", "sandwich", "scissors", "shark", "sheep", "shoe", "skull", "snail", "snake", "snowman", "spider", "spoon", "star", "stairs", "strawberry", "submarine", "sun", "sword", "table",
    "teapot", "telescope", "tent", "tiger", "tooth", "train", "tree", "trophy", "truck", "trumpet", "turtle", "ufo", "umbrella", "unicorn", "violin", "volcano", "whale", "wheel", "windmill", "witch", "zebra",
];

fn plain(s: &str) -> String {
    s.chars().filter(|c| c.is_alphanumeric()).flat_map(|c| c.to_lowercase()).collect()
}

fn tell(g: &Inner, room: u32, kind: u8, text: &str) {
    let Some(r) = g.rooms.get(&room) else { return };
    let (drawer, left) = r.guess.as_ref().map(|x| (x.drawer, x.ends.saturating_duration_since(Instant::now()).as_secs() as u32)).unwrap_or((0, 0));
    let ev = || Msg::new(E_GUESS, 0).u32(F_ROOM_ID, room).u8(F_KIND, kind).u32(F_USER_ID, drawer).u32(F_COUNT, left).str(F_TEXT, text);
    let others: Vec<u32> = r.members.iter().copied().filter(|m| *m != drawer).collect();
    State::send_to(g, &ev(), &others);
    if let Some(x) = &r.guess {
        // only whoever draws is told the word
        State::send_to(g, &if kind == 1 { ev().str(F_BODY, x.word) } else { ev() }, &[drawer]);
    }
}

fn wipe(g: &mut Inner, room: u32, who: u32) {
    let Some(r) = g.rooms.get_mut(&room) else { return };
    r.board.clear();
    r.board_bytes = 0;
    let ev = Msg::new(E_DRAW_CLEAR, 0).u32(F_ROOM_ID, room).u32(F_USER_ID, who).u32(F_FLAGS, 1);
    State::send_to(g, &ev, &g.rooms[&room].members);
}

/// The next person's turn, or the end of the game.
fn next_turn(g: &mut Inner, room: u32) {
    let Some(r) = g.rooms.get_mut(&room) else { return };
    let members = r.members.clone();
    let Some(x) = r.guess.as_mut() else { return };
    let mut who = None;
    while let Some(n) = x.queue.pop_front() {
        if members.contains(&n) {
            who = Some(n);
            break;
        }
    }
    let Some(who) = who.filter(|_| members.len() >= 2) else {
        let mut s: Vec<(String, u32)> = x.scores.values().cloned().collect();
        s.sort_by_key(|x| std::cmp::Reverse(x.1));
        let table: Vec<String> = s.iter().map(|(n, p)| format!("{n} {p}")).collect();
        let text = if table.is_empty() { "The drawing game is over.".to_string() } else { format!("The drawing game is over. Points: {}", table.join(", ")) };
        r.guess = None;
        wipe(g, room, 0);
        tell(g, room, 3, &text);
        return;
    };
    let mut raw = [0u8; 4];
    rand::rngs::OsRng.fill_bytes(&mut raw);
    x.drawer = who;
    x.word = WORDS[u32::from_be_bytes(raw) as usize % WORDS.len()];
    x.ends = Instant::now() + Duration::from_secs(TURN);
    x.pause = false;
    x.got.clear();
    let letters = x.word.chars().map(|c| if c == ' ' { "  " } else { "_ " }).collect::<String>();
    let name = g.users.get(&who).map(|s| s.nick.clone()).unwrap_or_default();
    wipe(g, room, who);
    tell(g, room, 1, &format!("{name} is drawing: {}({TURN} seconds). Say what it is.", letters));
}

fn turn_over(g: &mut Inner, room: u32, why: &str) {
    let Some(x) = g.rooms.get_mut(&room).and_then(|r| r.guess.as_mut()) else { return };
    x.pause = true;
    x.ends = Instant::now() + Duration::from_secs(6);
    let text = format!("{why} It was \"{}\".", x.word);
    tell(g, room, 4, &text);
}

/// Something was said in a room where the game is on. Some(true): it was the
/// answer, and is not repeated to the others. Some(false): it would give the
/// answer away.
pub fn guessed(g: &mut Inner, id: u32, room: u32, text: &str) -> Option<bool> {
    let nick = g.users.get(&id).map(|s| s.nick.clone()).unwrap_or_default();
    let r = g.rooms.get_mut(&room)?;
    let x = r.guess.as_mut().filter(|x| !x.pause)?;
    let word = plain(x.word);
    let said = plain(text);
    if id == x.drawer || x.got.contains(&id) {
        return said.contains(&word).then_some(false);
    }
    // a word on its own or in a sentence, but not inside another word
    if said != word && !text.split_whitespace().any(|w| plain(w) == word) {
        return None;
    }
    let left = x.ends.saturating_duration_since(Instant::now()).as_secs() as u32;
    let points = 10 + left / 4;
    x.got.push(id);
    x.scores.entry(id).or_insert((nick.clone(), 0)).1 += points;
    let artist = x.drawer;
    let everyone = r.members.iter().all(|m| *m == artist || x.got.contains(m));
    let name = g.users.get(&artist).map(|s| s.nick.clone()).unwrap_or_default();
    if let Some(x) = g.rooms.get_mut(&room).and_then(|r| r.guess.as_mut()) {
        x.scores.entry(artist).or_insert((name, 0)).1 += 8;
    }
    tell(g, room, 2, &format!("{nick} got it! +{points}"));
    if everyone {
        turn_over(g, room, "Everyone got it.");
    }
    Some(true)
}

/// Once a second: turns end, and the next one begins.
pub fn tick(g: &mut Inner) {
    let due: Vec<(u32, bool, bool)> = g.rooms.iter().filter_map(|(id, r)| {
        let x = r.guess.as_ref()?;
        let gone = !r.members.contains(&x.drawer) || r.members.len() < 2;
        (gone || x.ends <= Instant::now()).then_some((*id, x.pause, gone))
    }).collect();
    for (room, pause, gone) in due {
        if pause || gone {
            next_turn(g, room);
        } else {
            turn_over(g, room, "Time is up.");
        }
    }
}

// ---------------------------------------------------------------- the nightly backup

/// Makes a backup when the newest one is a day old, and keeps the last few.
/// Going by age rather than by the clock, it works on a machine that is off
/// at night too.
pub fn nightly(dir: &Path, keep: u32) -> Res<Option<String>> {
    if keep == 0 {
        return Ok(None);
    }
    let to = dir.join("backups");
    std::fs::create_dir_all(&to)?;
    std::fs::set_permissions(&to, std::fs::Permissions::from_mode(0o700))?;
    let ours = || -> Res<Vec<(u64, PathBuf)>> {
        let mut v: Vec<(u64, PathBuf)> = std::fs::read_dir(&to)?.flatten().filter_map(|e| {
            let n = e.file_name().to_string_lossy().strip_prefix("kodiak-")?.strip_suffix(".tar.gz")?.parse().ok()?;
            Some((n, e.path()))
        }).collect();
        v.sort();
        Ok(v)
    };
    if ours()?.last().map(|(t, _)| now().saturating_sub(*t) < 86400 - 600).unwrap_or(false) {
        return Ok(None);
    }
    let name = format!("kodiak-{}.tar.gz", now());
    let part = to.join(format!(".{name}.part"));
    let _ = std::fs::remove_file(&part);
    backup::write(dir, &part, false)?;
    std::fs::rename(&part, to.join(&name))?;
    let all = ours()?;
    for (_, p) in all.iter().take(all.len().saturating_sub(keep as usize)) {
        std::fs::remove_file(p)?;
    }
    Ok(Some(name))
}

// ---------------------------------------------------------------- requests

pub fn dispatch(st: &Arc<State>, id: u32, perms: u32, login: &str, m: &Msg) -> Option<Reply> {
    if !(T_MEMBER_KEY..=T_GUESS).contains(&m.ty) {
        return None;
    }
    Some(answer(st, id, perms, login, m))
}

fn answer(st: &Arc<State>, id: u32, perms: u32, login: &str, m: &Msg) -> Reply {
    let ok = Msg::new(m.ty | T_OK, m.txn);
    let can = |p: u32| perms & p != 0;
    match m.ty {
        T_MEMBER_KEY => {
            if login.is_empty() {
                return deny("write to members who are away (you need an account)");
            }
            let name = m.get_str(F_LOGIN).unwrap_or("").trim().to_lowercase();
            let g = st.inner.lock().unwrap();
            let Some(a) = g.accounts.get(&name).filter(|a| !a.pending) else {
                return Err((ERR_NOT_FOUND, "There is no member with that name.".into()));
            };
            let online = g.users.iter().find(|(_, s)| s.login == name);
            let mut r = ok.str(F_AUTHOR, &name).u8(F_KIND, 1);
            if let Some((uid, s)) = online {
                r = r.u32(F_USER_ID, *uid).str(F_NICK, &s.nick);
            }
            // whoever is here says best which key they have now
            let key = online.and_then(|(_, s)| s.pubkey.clone()).or_else(|| unhex(&a.pubkey).filter(|k| k.len() == 32));
            Ok(match key {
                Some(k) => r.bytes(F_PUBKEY, k),
                None => r,
            })
        }

        T_INVITE_ADD | T_INVITE_LIST | T_INVITE_DEL => {
            if !can(P_ACCOUNTS) {
                return deny("invite people");
            }
            let mut guard = st.inner.lock().unwrap();
            let g = &mut *guard;
            match m.ty {
                T_INVITE_ADD => {
                    if g.invites.len() >= 500 {
                        return Err((ERR_FULL, "There are too many open invites.".into()));
                    }
                    let (uses, days) = (m.get_u32(F_COUNT).unwrap_or(1).clamp(1, 100), m.get_u64(F_TIME).unwrap_or(7).clamp(1, 365));
                    let code = new_invite(g, login, uses, days);
                    st.save_json("invites.json", &g.invites);
                    st.log(g, format!("{login} made an invite for {uses} new account(s), good for {days} day(s)"));
                    Ok(ok.str(F_INVITE, &code).u32(F_PORT, st.cfg().web_port as u32))
                }
                T_INVITE_LIST => {
                    let mut r = ok.u32(F_PORT, st.cfg().web_port as u32);
                    let mut all: Vec<_> = g.invites.iter().filter(|(_, i)| i.left > 0 && i.expires > now()).collect();
                    all.sort_by_key(|(_, i)| i.expires);
                    for (code, i) in all {
                        let mut b = i.left.to_be_bytes().to_vec();
                        b.extend_from_slice(&i.expires.to_be_bytes());
                        b.extend_from_slice(format!("{code}\n{}", i.by).as_bytes());
                        r = r.bytes(F_INVITE, b);
                    }
                    Ok(r)
                }
                _ => {
                    if g.invites.remove(m.get_str(F_INVITE).unwrap_or("")).is_none() {
                        return Err((ERR_NOT_FOUND, "That invite is gone already.".into()));
                    }
                    st.save_json("invites.json", &g.invites);
                    Ok(ok)
                }
            }
        }

        T_DROP_PUT => {
            let limit = st.cfg().drop_mb.saturating_mul(1024 * 1024);
            if !can(P_PM) || limit == 0 {
                return deny("send files to people on this server");
            }
            let size = m.get_u64(F_SIZE).unwrap_or(0);
            if size == 0 || size > limit {
                return Err((ERR_FULL, format!("Files sent to one person may be up to {} MB here.", st.cfg().drop_mb)));
            }
            let mut drop_id = [0u8; 16];
            rand::rngs::OsRng.fill_bytes(&mut drop_id);
            {
                let mut g = st.inner.lock().unwrap();
                let to = match m.get_str(F_LOGIN) {
                    Some(l) if !login.is_empty() && g.accounts.contains_key(&l.trim().to_lowercase()) => l.trim().to_lowercase(),
                    _ => match m.get_u32(F_USER_ID).and_then(|u| g.users.get(&u).map(|s| st.person(&s.login, u))) {
                        Some(p) => p,
                        None => return Err((ERR_NOT_FOUND, "That person is not here.".into())),
                    },
                };
                g.drops.retain(|_, d| d.expires > now());
                let from = st.person(login, id);
                let mine: u64 = g.drops.values().filter(|d| d.from == from).map(|d| d.size).sum();
                let all: u64 = g.drops.values().map(|d| d.size).sum();
                if mine.saturating_add(size) > limit.saturating_mul(3) || all.saturating_add(size) > limit.saturating_mul(20) {
                    return Err((ERR_FULL, "Too many files are waiting to be fetched already. Try again later.".into()));
                }
                g.drops.insert(drop_id, Parcel { from, to, size, expires: now() + 2 * 86400 });
                save_drops(st, &g);
            }
            let dir = st.dir.join("drops");
            std::fs::create_dir_all(&dir).map_err(|_| (ERR_INTERNAL, "The server could not make room for it.".to_string()))?;
            let path = dir.join(format!(".{}.part", hex(&drop_id)));
            let token = new_token(st, Xfer { who: st.person(login, id), kind: XferKind::Upload { final_path: drop_path(st, &drop_id) }, path, offset: 0, size, expires: Instant::now() + Duration::from_secs(60) });
            Ok(ok.bytes(F_TOKEN, token.to_vec()).u64(F_OFFSET, 0).bytes(F_DROP, drop_id.to_vec()))
        }
        T_DROP_GET => {
            let gone = || (ERR_NOT_FOUND, "That file is no longer on the server.".to_string());
            let drop_id: [u8; 16] = m.get(F_DROP).and_then(|b| b.try_into().ok()).ok_or_else(gone)?;
            let me = st.person(login, id);
            let d = st.inner.lock().unwrap().drops.get(&drop_id).filter(|d| d.to == me && d.expires > now()).cloned().ok_or_else(gone)?;
            let path = drop_path(st, &drop_id);
            if !path.is_file() {
                return Err(gone());
            }
            if m.get_u32(F_FLAGS) == Some(1) {
                // it has arrived; there is no reason to keep it
                let mut g = st.inner.lock().unwrap();
                g.drops.remove(&drop_id);
                save_drops(st, &g);
                drop(g);
                let _ = std::fs::remove_file(path);
                return Ok(ok);
            }
            let offset = m.get_u64(F_OFFSET).unwrap_or(0).min(d.size);
            let token = new_token(st, Xfer { who: me, kind: XferKind::Download, path, offset, size: d.size, expires: Instant::now() + Duration::from_secs(60) });
            Ok(ok.bytes(F_TOKEN, token.to_vec()).u64(F_SIZE, d.size).u64(F_OFFSET, offset))
        }

        _ => {
            // T_GUESS
            let room = m.get_u32(F_ROOM_ID).unwrap_or(0);
            let mut guard = st.inner.lock().unwrap();
            let g = &mut *guard;
            let Some(r) = g.rooms.get(&room).filter(|r| r.members.contains(&id)) else {
                return Err((ERR_DENIED, "You are not in that room.".into()));
            };
            if !can(P_CHAT) {
                return deny("chat");
            }
            if m.get(F_KIND) == Some(&[0]) {
                if r.guess.is_none() {
                    return bad("No drawing game is going on.");
                }
                moderation::in_charge(st, g, id, perms, login, room)?;
                if let Some(x) = g.rooms.get_mut(&room).and_then(|r| r.guess.as_mut()) {
                    x.queue.clear();
                }
                next_turn(g, room);
                return Ok(ok);
            }
            if r.guess.is_some() {
                return bad("A drawing game is going on already.");
            }
            if r.members.len() < 2 {
                return bad("It takes at least two people in the room.");
            }
            if !r.board.is_empty() {
                return bad("There is something on the whiteboard, and the game would wipe it. Whoever runs the room can wipe it first.");
            }
            let queue: VecDeque<u32> = r.members.iter().copied().take(12).collect();
            g.rooms.get_mut(&room).unwrap().guess = Some(Guess { drawer: 0, word: "", ends: Instant::now(), pause: true, got: Vec::new(), queue, scores: HashMap::new() });
            next_turn(g, room);
            Ok(ok)
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn invites_run_out() {
        let mut g = Inner::default();
        let c = new_invite(&mut g, "x", 2, 1);
        assert!(use_invite(&mut g, &c.to_uppercase(), false) && use_invite(&mut g, &c, true) && use_invite(&mut g, &c, true) && !use_invite(&mut g, &c, true));
        assert!(!use_invite(&mut g, "", true));
        let c = new_invite(&mut g, "x", 1, 1);
        g.invites.get_mut(&c).unwrap().expires = now();
        assert!(!use_invite(&mut g, &c, false));
    }

    #[test]
    fn backups_are_daily_and_few() {
        let d = std::env::temp_dir().join(format!("kodiak-nightly-{}", std::process::id()));
        std::fs::create_dir_all(d.join("backups")).unwrap();
        std::fs::write(d.join("config.toml"), "").unwrap();
        for i in 2..6u64 {
            std::fs::write(d.join(format!("backups/kodiak-{}.tar.gz", now() - i * 86400)), "old").unwrap();
        }
        std::fs::write(d.join("backups/mine.txt"), "not ours").unwrap();
        assert!(nightly(&d, 0).unwrap().is_none());
        let made = nightly(&d, 3).unwrap().unwrap();
        assert!(d.join("backups").join(made).metadata().unwrap().len() > 20);
        assert!(nightly(&d, 3).unwrap().is_none(), "one a day");
        assert_eq!(std::fs::read_dir(d.join("backups")).unwrap().count(), 4);
        std::fs::remove_dir_all(&d).unwrap();
    }

    #[test]
    fn words_are_drawable() {
        assert!(WORDS.len() > 140 && WORDS.iter().all(|w| w.len() >= 3 && !plain(w).is_empty()));
        assert_eq!(unhex("00ff").unwrap(), vec![0, 255]);
        assert!(unhex("0").is_none() && unhex("zz").is_none() && unhex("é1").is_none());
    }
}
