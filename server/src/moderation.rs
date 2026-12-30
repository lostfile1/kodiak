//! Editing and deleting what was said, muting, slow mode, the word filter,
//! people running their own rooms, the whiteboard, game moves, login keys.
use super::*;

/// What a mute or a room ban is remembered by: the account, or for a guest
/// their address (a guest could otherwise come straight back as a new one).
pub fn key(g: &Inner, id: u32) -> String {
    g.users.get(&id).map(|s| if s.login.is_empty() { format!("@{}", s.ip) } else { s.login.clone() }).unwrap_or_default()
}

/// Why this person may not speak in a room (0 = the main chat), if so.
/// A server-wide mute covers every room.
pub fn silenced(g: &mut Inner, id: u32, room: u32) -> Option<String> {
    if g.mutes.is_empty() {
        return None;
    }
    let now = Instant::now();
    g.mutes.retain(|_, t| *t > now);
    let k = key(g, id);
    let until = [0, room].iter().filter_map(|r| g.mutes.get(&(*r, k.clone()))).max()?;
    let left = until.duration_since(now).as_secs() / 60 + 1;
    Some(format!("You are muted for another {left} minute{}.", if left == 1 { "" } else { "s" }))
}

/// Words are compared whole and without regard to case; "word*" in the
/// list also catches anything that starts with it.
pub fn censor(list: &str, text: &str) -> String {
    let words: Vec<String> = list.split([',', ' ', '\n']).map(|w| w.trim().to_lowercase()).filter(|w| !w.trim_matches('*').is_empty()).collect();
    if words.is_empty() {
        return text.to_string();
    }
    let blocked = |w: &str| {
        let w = w.to_lowercase();
        words.iter().any(|b| match b.strip_suffix('*') {
            Some(p) => w.starts_with(p),
            None => w == *b,
        })
    };
    let mut out = String::with_capacity(text.len());
    let mut word = String::new();
    for c in text.chars().chain(['\0']) {
        if c.is_alphanumeric() {
            word.push(c);
            continue;
        }
        if blocked(&word) {
            out.extend(word.chars().map(|_| '*'));
        } else {
            out.push_str(&word);
        }
        word.clear();
        if c != '\0' {
            out.push(c);
        }
    }
    out
}

/// Slow mode: refuse a line that comes too soon after the last one.
pub fn slow(st: &State, g: &mut Inner, id: u32, perms: u32, login: &str, room: u32) -> Result<(), (u16, String)> {
    let wait = if room == 0 { st.cfg().slow_seconds } else { g.rooms.get(&room).map(|r| r.slow).unwrap_or(0) };
    if wait == 0 || perms & P_KICK != 0 || (room != 0 && g.rooms[&room].owner == st.person(login, id)) {
        return Ok(());
    }
    let Some(s) = g.users.get_mut(&id) else { return Ok(()) };
    if let Some(t) = s.last_chat.get(&room) {
        let gone = t.elapsed().as_secs();
        if gone < wait as u64 {
            return Err((ERR_DENIED, format!("Slow mode is on: wait {} more second(s).", wait as u64 - gone)));
        }
    }
    s.last_chat.insert(room, Instant::now());
    Ok(())
}

/// May this person run this room? Its owner and the server's moderators may.
pub fn in_charge(st: &State, g: &Inner, id: u32, perms: u32, login: &str, room: u32) -> Result<(), (u16, String)> {
    match g.rooms.get(&room) {
        Some(r) if r.members.contains(&id) => {
            if perms & P_KICK != 0 || r.owner == st.person(login, id) {
                Ok(())
            } else {
                Err((ERR_DENIED, "Only whoever runs this room can do that.".into()))
            }
        }
        _ => Err((ERR_DENIED, "You are not in that room.".into())),
    }
}

pub fn room_info(st: &State, g: &Inner, room: u32) -> Msg {
    let r = &g.rooms[&room];
    let owner = r.members.iter().find(|u| g.users.get(u).map(|s| st.person(&s.login, **u) == r.owner).unwrap_or(false));
    Msg::new(E_ROOM_INFO, 0).u32(F_ROOM_ID, room).u32(F_USER_ID, owner.copied().unwrap_or(0)).u32(F_COUNT, r.slow).u32(F_FLAGS, if r.keep { FL_KEEP } else { 0 })
}

/// Someone left a room. If it was a guest who ran it they cannot come back
/// as themselves, so the room passes to whoever has been there longest. An
/// account holder keeps their room and finds it again when they return.
pub fn pass_on(g: &mut Inner, room: u32, gone: u32) {
    let Some(r) = g.rooms.get(&room) else { return };
    if !r.owner.starts_with(&format!("#{gone}@")) {
        return;
    }
    let boot = r.owner.split_once('@').map(|x| x.1.to_string()).unwrap_or_default();
    let Some(next) = r.members.first().copied() else { return };
    let owner = g.users.get(&next).map(|s| if s.login.is_empty() { format!("#{next}@{boot}") } else { s.login.clone() }).unwrap_or_default();
    let r = g.rooms.get_mut(&room).unwrap();
    r.owner = owner;
    let (members, slow) = (r.members.clone(), r.slow);
    State::send_to(g, &Msg::new(E_ROOM_INFO, 0).u32(F_ROOM_ID, room).u32(F_USER_ID, next).u32(F_COUNT, slow), &members);
}

/// Colour, width, then points inside the board.
pub fn valid_stroke(b: &[u8]) -> bool {
    b.len() >= 6 && b.len() <= 2 + 4 * 512 && (b.len() - 2).is_multiple_of(4) && b[0] < 8 && (1..=20).contains(&b[1])
        && b[2..].chunks(4).all(|p| u16::from_be_bytes([p[0], p[1]]) < BOARD_W && u16::from_be_bytes([p[2], p[3]]) < BOARD_H)
}

/// A password asked for again by someone who is logged in. Wrong ones count
/// like wrong ones at the login: five, and it is over for a few minutes.
pub fn password_try(g: &mut Inner, id: u32, login: &str, right: bool, wrong: &str) -> Result<(), (u16, String)> {
    let ip = g.users.get(&id).map(|s| s.ip).unwrap_or(IpAddr::from([0, 0, 0, 0]));
    let key = (ip, login.to_string());
    let (n, last) = g.fails.get(&key).copied().unwrap_or((0, Instant::now()));
    if n >= 5 && last.elapsed() < Duration::from_secs(300) {
        return Err((ERR_AUTH, "Too many wrong passwords. Try again in a few minutes.".into()));
    }
    if right {
        g.fails.remove(&key);
        return Ok(());
    }
    g.fails.insert(key, (if last.elapsed() < Duration::from_secs(300) { n + 1 } else { 1 }, Instant::now()));
    Err((ERR_AUTH, wrong.into()))
}

/// Nobody types this fast: 25 lines, pictures and the like in five seconds.
/// Without a limit one person could keep everyone's window busy drawing.
fn flooding(g: &mut Inner, id: u32) -> bool {
    let Some(s) = g.users.get_mut(&id) else { return false };
    if s.said.0.elapsed() > Duration::from_secs(5) {
        s.said = (Instant::now(), 0);
    }
    s.said.1 += 1;
    s.said.1 > 25
}

/// The requests this module answers; None for all others.
pub fn dispatch(st: &Arc<State>, id: u32, perms: u32, author: &str, login: &str, m: &Msg) -> Option<Reply> {
    // One place decides whether someone who is muted may do this.
    let speaking = matches!(m.ty, T_CHAT_SEND | T_CHAT_EDIT | T_ROOM_TOPIC | T_POLL_CREATE | T_DRAW)
        || (m.ty == T_PICTURE && m.get(F_USER_ID).is_none())
        || (m.ty == T_MUSIC_INFO && m.get(F_TEXT).map(|t| !t.is_empty()).unwrap_or(false));
    if speaking {
        let room = m.get_u32(F_ROOM_ID).unwrap_or(0);
        if let Some(why) = silenced(&mut st.inner.lock().unwrap(), id, room) {
            return Some(Err((ERR_DENIED, why)));
        }
    }
    let heard = matches!(m.ty, T_CHAT_SEND | T_CHAT_EDIT | T_PM_SEND | T_PICTURE | T_POLL_CREATE | T_ROOM_TOPIC | T_SET_NICK | T_GAME | T_DROP_PUT | T_GUESS);
    if heard && perms & P_KICK == 0 && flooding(&mut st.inner.lock().unwrap(), id) {
        return Some(Err((ERR_DENIED, "Too fast: that was not sent. Wait a few seconds.".into())));
    }
    if !(T_CHAT_EDIT..=T_UDP_OPEN).contains(&m.ty) {
        return None;
    }
    Some(answer(st, id, perms, author, login, m))
}

fn answer(st: &Arc<State>, id: u32, perms: u32, author: &str, login: &str, m: &Msg) -> Reply {
    let ok = Msg::new(m.ty | T_OK, m.txn);
    let can = |p: u32| perms & p != 0;
    let room = m.get_u32(F_ROOM_ID).unwrap_or(0);
    let mut guard = st.inner.lock().unwrap();
    let g = &mut *guard;
    let by = g.users.get(&id).map(|s| s.nick.clone()).unwrap_or_default(); // others know them by this; the log has the account
    match m.ty {
        T_CHAT_EDIT | T_CHAT_DELETE => {
            if !can(P_CHAT) {
                return deny("chat");
            }
            let edit = m.ty == T_CHAT_EDIT;
            let which = m.get_u64(F_MSG_ID).filter(|n| *n != 0).ok_or((ERR_BAD_REQUEST, "Missing message.".to_string()))?;
            let text = censor(&st.cfg().blocked_words, &clean_line(m.get_str(F_TEXT).unwrap_or(""), 2000));
            if edit && text.is_empty() {
                return bad("Empty message.");
            }
            if edit && more::gives_away(g, room, &text) {
                return bad("That would give the answer away.");
            }
            let runs = room != 0 && in_charge(st, g, id, perms, login, room).is_ok();
            let (lines, members) = match room {
                0 => (&mut g.history, g.users.keys().copied().collect::<Vec<_>>()),
                _ => match g.rooms.get_mut(&room) {
                    Some(r) if r.members.contains(&id) => {
                        let who = r.members.clone();
                        (&mut r.history, who)
                    }
                    _ => return Err((ERR_DENIED, "You are not in that room.".into())),
                },
            };
            let Some(at) = lines.iter().position(|l| l.id == which) else {
                return Err((ERR_NOT_FOUND, "That message is too far back to change.".into()));
            };
            let mine = lines[at].by == st.person(login, id);
            if !(mine || (!edit && (can(P_KICK) || runs))) {
                return deny(if edit { "change what someone else said" } else { "delete what someone else said" });
            }
            let mut ev = Msg::new(if edit { E_CHAT_EDIT } else { E_CHAT_DELETE }, 0).u32(F_ROOM_ID, room).u64(F_MSG_ID, which);
            let whose = lines[at].nick.clone();
            if edit {
                lines[at].text = text.clone();
                lines[at].edited = true;
                ev = ev.str(F_TEXT, &text);
            } else {
                lines.remove(at);
                // it must not live on in the answers to it
                for l in lines.iter_mut().filter(|l| l.reply_to == which) {
                    l.reply_to = 0;
                    l.quote.clear();
                }
            }
            if room == 0 {
                g.history_dirty = true;
            }
            State::send_to(g, &ev, &members);
            if !mine {
                st.log(g, format!("{author} deleted a message by {whose}"));
            }
            Ok(ok)
        }

        T_MUTE => {
            let who = m.get_u32(F_USER_ID).unwrap_or(0);
            let minutes = m.get_u32(F_COUNT).unwrap_or(0).min(60 * 24 * 7);
            if room == 0 {
                if !can(P_KICK) {
                    return deny("mute people");
                }
            } else {
                in_charge(st, g, id, perms, login, room)?;
            }
            let Some(s) = g.users.get(&who) else {
                return Err((ERR_NOT_FOUND, "That user is no longer connected.".into()));
            };
            if who == id || s.perms & P_KICK != 0 {
                return bad("Moderators cannot be muted.");
            }
            let nick = s.nick.clone();
            let k = (room, key(g, who));
            let place = if room == 0 { "the server".to_string() } else { format!("the room \"{}\"", g.rooms[&room].name) };
            let text = if minutes == 0 {
                g.mutes.remove(&k);
                format!("{by} lets {nick} speak again.")
            } else {
                g.mutes.insert(k, Instant::now() + Duration::from_secs(minutes as u64 * 60));
                format!("{by} muted {nick} for {minutes} minute{}.", if minutes == 1 { "" } else { "s" })
            };
            let ev = Msg::new(E_MUTED, 0).u32(F_ROOM_ID, room).u32(F_USER_ID, who).u32(F_COUNT, minutes).str(F_TEXT, &text);
            if room == 0 {
                State::broadcast(g, &ev, None, 0);
            } else {
                State::send_to(g, &ev, &g.rooms[&room].members);
            }
            st.log(g, format!("{text} ({place}, by {author})"));
            Ok(ok)
        }

        T_ROOM_SET => {
            if let (Some(0), true) = (m.get_u32(F_FLAGS), can(P_KICK)) {
                // a moderator can let go of a room without being able to enter it
                more::keep_room(g, room, false)?;
                if !g.rooms.get(&room).map(|r| r.members.contains(&id)).unwrap_or(false) {
                    return Ok(ok);
                }
            }
            in_charge(st, g, id, perms, login, room)?;
            if let Some(f) = m.get_u32(F_FLAGS) {
                more::keep_room(g, room, f & FL_KEEP != 0)?;
            }
            let r = g.rooms.get_mut(&room).unwrap();
            if let Some(pw) = m.get_str(F_PASSWORD) {
                r.password = (!pw.is_empty()).then(|| pw.chars().take(64).collect());
            }
            if let Some(n) = m.get_u32(F_COUNT) {
                r.slow = n.min(3600);
            }
            State::send_to(g, &room_info(st, g, room), &g.rooms[&room].members);
            State::broadcast(g, &Msg::new(E_ROOM_CHANGE, 0).bytes(F_ROOM, room_blob(room, &g.rooms[&room])), None, 0);
            Ok(ok)
        }

        T_ROOM_KICK | T_ROOM_OWNER => {
            in_charge(st, g, id, perms, login, room)?;
            let who = m.get_u32(F_USER_ID).unwrap_or(0);
            let Some(s) = g.users.get(&who).filter(|_| g.rooms[&room].members.contains(&who)) else {
                return Err((ERR_NOT_FOUND, "That person is not in the room.".into()));
            };
            if m.ty == T_ROOM_OWNER {
                if s.login.is_empty() && g.rooms[&room].keep {
                    return bad("A permanent room can only be run by someone with an account.");
                }
                let owner = st.person(&s.login, who);
                g.rooms.get_mut(&room).unwrap().owner = owner;
                State::send_to(g, &room_info(st, g, room), &g.rooms[&room].members);
                return Ok(ok);
            }
            if who == id || s.perms & P_KICK != 0 {
                return bad("Moderators cannot be put out of a room.");
            }
            let k = key(g, who);
            g.rooms.get_mut(&room).unwrap().out.insert(k, Instant::now() + Duration::from_secs(600));
            let ev = Msg::new(E_ROOM_KICKED, 0).u32(F_ROOM_ID, room).str(F_TEXT, &format!("You were put out of the room by {by}. You can come back in ten minutes."));
            State::send_to(g, &ev, &[who]);
            State::leave_room(g, room, who);
            Ok(ok)
        }

        T_DRAW => {
            if !can(P_CHAT) {
                return deny("chat");
            }
            let stroke = m.get(F_STROKE).unwrap_or(&[]);
            if !valid_stroke(stroke) {
                return bad("That is not something that can be drawn.");
            }
            let Some(s) = g.users.get_mut(&id) else { return bad("Not connected.") };
            if s.draws.0.elapsed() > Duration::from_secs(1) {
                s.draws = (Instant::now(), 0);
            }
            s.draws.1 += 1;
            if s.draws.1 > 40 {
                return Err((ERR_DENIED, "Too fast: that line was not added.".into()));
            }
            let Some(r) = g.rooms.get_mut(&room).filter(|r| r.members.contains(&id)) else {
                return Err((ERR_DENIED, "You are not in that room.".into()));
            };
            if r.guess.as_ref().map(|x| !x.may_draw(id)).unwrap_or(false) {
                return bad("Only whoever's turn it is can draw while the game is on.");
            }
            r.board_bytes += stroke.len();
            r.board.push_back(Arc::new(stroke.to_vec()));
            while r.board.len() > 4000 || r.board_bytes > 512 * 1024 {
                r.board_bytes -= r.board.pop_front().map(|b| b.len()).unwrap_or(0);
            }
            let others: Vec<u32> = r.members.iter().copied().filter(|u| *u != id).collect();
            State::send_to(g, &Msg::new(E_DRAW, 0).u32(F_ROOM_ID, room).u32(F_USER_ID, id).bytes(F_STROKE, stroke.to_vec()), &others);
            Ok(ok)
        }

        T_DRAW_GET => match g.rooms.get(&room) {
            Some(r) if r.members.contains(&id) => {
                let mut rep = ok.u32(F_ROOM_ID, room);
                for b in &r.board {
                    rep = rep.bytes(F_STROKE, b.to_vec());
                }
                Ok(rep)
            }
            _ => Err((ERR_DENIED, "You are not in that room.".into())),
        },

        T_DRAW_CLEAR => {
            if !g.rooms.get(&room).and_then(|r| r.guess.as_ref()).map(|x| x.may_draw(id)).unwrap_or(false) {
                in_charge(st, g, id, perms, login, room)?;
            }
            let r = g.rooms.get_mut(&room).unwrap();
            r.board.clear();
            r.board_bytes = 0;
            State::send_to(g, &Msg::new(E_DRAW_CLEAR, 0).u32(F_ROOM_ID, room).u32(F_USER_ID, id), &g.rooms[&room].members);
            Ok(ok)
        }

        T_GAME => {
            // Moves of a game between two people: passed on, not understood.
            if !can(P_PM) {
                return deny("play games with people");
            }
            let to = m.get_u32(F_USER_ID).unwrap_or(0);
            let nick = g.users.get(&id).map(|s| s.nick.clone()).unwrap_or_default();
            let text = clean_line(m.get_str(F_TEXT).unwrap_or(""), 1000);
            if text.is_empty() || to == id {
                return bad("Nothing to pass on.");
            }
            let Some(dest) = g.users.get(&to) else {
                return Err((ERR_NOT_FOUND, "That user is no longer connected.".into()));
            };
            let ev = Msg::new(E_GAME, 0).u32(F_USER_ID, id).str(F_NICK, &nick).str(F_TEXT, &text);
            if dest.tx.try_send(Arc::new(ev.encode())).is_err() {
                dest.kick.notify_one();
            }
            Ok(ok)
        }

        T_KEY_LIST => {
            let Some(a) = g.accounts.get(login) else { return deny("have login keys as a guest") };
            let mut rep = ok;
            for k in &a.keys {
                let mut b: Vec<u8> = (0..k.key.len() / 2).filter_map(|i| u8::from_str_radix(k.key.get(i * 2..i * 2 + 2)?, 16).ok()).collect();
                b.extend_from_slice(&k.added.to_be_bytes());
                b.extend_from_slice(k.name.as_bytes());
                rep = rep.bytes(F_KEY, b);
            }
            Ok(rep)
        }

        T_KEY_ADD => {
            // Asking for the password again means that someone who sits down
            // at an unlocked screen cannot give themselves a way in.
            let Some(hash) = g.accounts.get(login).map(|a| a.hash.clone()) else { return deny("have login keys as a guest") };
            let key = m.get(F_SIGN_KEY).filter(|k| k.len() == 32).map(hex).ok_or((ERR_BAD_REQUEST, "That is not a login key.".to_string()))?;
            let name = clean_line(m.get_str(F_NAME).unwrap_or(""), 60);
            drop(guard);
            let right = verify_password(&hash, m.get_str(F_PASSWORD).unwrap_or(""));
            let mut g = st.inner.lock().unwrap();
            password_try(&mut g, id, login, right, "The password is not right.")?;
            let Some(a) = g.accounts.get_mut(login) else { return deny("have login keys as a guest") };
            if a.keys.iter().any(|k| k.key == key) {
                return Err((ERR_EXISTS, "This key can already log in to your account.".into()));
            }
            if a.keys.len() >= 20 {
                return Err((ERR_FULL, "Your account has twenty keys already. Remove one first.".into()));
            }
            a.keys.push(LoginKey { key, name, added: now() });
            st.save_json("accounts.json", &g.accounts);
            st.log(&mut g, format!("{login} added a login key"));
            Ok(ok)
        }

        T_KEY_DEL => {
            let key = m.get(F_SIGN_KEY).map(hex).unwrap_or_default();
            let Some(a) = g.accounts.get_mut(login) else { return deny("have login keys as a guest") };
            let before = a.keys.len();
            a.keys.retain(|k| k.key != key);
            if a.keys.len() == before {
                return Err((ERR_NOT_FOUND, "That key is already gone.".into()));
            }
            st.save_json("accounts.json", &g.accounts);
            st.log(g, format!("{login} removed a login key"));
            Ok(ok)
        }

        T_UDP_OPEN => {
            if st.udp.is_none() || !st.cfg().udp_voice || !st.cfg().allow_voice {
                return Err((ERR_DENIED, "This server has no UDP voice.".into()));
            }
            let Some(p) = udp::Peer::register(g, id) else { return bad("Not connected.") };
            Ok(ok.u64(F_TOKEN, p.0).bytes(F_DATA, p.1.to_vec()).u16(F_PORT, st.cfg().port))
        }

        _ => bad("Unknown request."),
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn words() {
        assert_eq!(censor("", "anything goes"), "anything goes");
        assert_eq!(censor("darn, heck*", "Darn it, heckler! darning"), "**** it, *******! darning");
        assert_eq!(censor("*, ,", "a b"), "a b");
        assert_eq!(censor("été", "l'ÉTÉ!"), "l'***!");
    }

    #[test]
    fn strokes() {
        assert!(valid_stroke(&[0, 3, 0, 1, 0, 1]));
        assert!(!valid_stroke(&[8, 3, 0, 1, 0, 1]));
        assert!(!valid_stroke(&[0, 0, 0, 1, 0, 1]));
        assert!(!valid_stroke(&[0, 3, 2, 128, 0, 1])); // x = 640
        assert!(!valid_stroke(&[0, 3, 0, 1, 0]));
    }
}
