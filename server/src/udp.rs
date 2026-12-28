//! Voice over UDP. A client asks for it over its TLS connection and gets a
//! number and a fresh key; every packet after that is encrypted and
//! authenticated with them, so nothing here trusts an address. A client
//! that hears no answers simply goes on using the normal connection.
//!
//! packet: u64 number, u64 counter, ChaCha20-Poly1305(content)
//! from a client: u8 kind (0 ping, 2 room, 3 one person), u32 target, u16 seq, Opus
//! to a client:   u8 kind (1 pong, 2 room, 3 one person), u32 room, u32 speaker, u16 seq, Opus
use super::*;
use ring::aead::{Aad, LessSafeKey, Nonce, UnboundKey, CHACHA20_POLY1305};

pub enum Target {
    Room(u32),
    User(u32),
}

pub struct Peer {
    pub id: u64,
    key: LessSafeKey,
    addr: Option<SocketAddr>,
    seen: Instant,
    /// Replay protection: the highest counter so far and the 64 before it.
    top: u64,
    window: u64,
    sent: u64,
    rate: (Instant, u32),
}

fn nonce(dir: u8, ctr: u64) -> Nonce {
    let mut n = [0u8; 12];
    n[0] = dir;
    n[4..].copy_from_slice(&ctr.to_be_bytes());
    Nonce::assume_unique_for_key(n)
}

impl Peer {
    /// Set up (or renew) UDP for a user: the number and key to give them.
    pub fn register(g: &mut Inner, user: u32) -> Option<(u64, [u8; 32])> {
        let mut key = [0u8; 32];
        let mut id = [0u8; 8];
        rand::thread_rng().fill_bytes(&mut key);
        rand::thread_rng().fill_bytes(&mut id);
        let id = u64::from_be_bytes(id);
        let s = g.users.get_mut(&user)?;
        let p = Peer {
            id,
            key: LessSafeKey::new(UnboundKey::new(&CHACHA20_POLY1305, &key).ok()?),
            addr: None,
            seen: Instant::now(),
            top: 0,
            window: 0,
            sent: 0,
            rate: (Instant::now(), 0),
        };
        if let Some(old) = s.udp.replace(p) {
            g.udp_ids.remove(&old.id);
        }
        g.udp_ids.insert(id, user);
        Some((id, key))
    }

    /// Decrypt a packet and note where it came from. None if it is not
    /// genuine, or has been seen before.
    fn open(&mut self, pkt: &mut [u8], from: SocketAddr) -> Option<Vec<u8>> {
        let ctr = u64::from_be_bytes(pkt[8..16].try_into().ok()?);
        if ctr == 0 || (ctr <= self.top && (self.top - ctr >= 64 || self.window >> (self.top - ctr) & 1 == 1)) {
            return None;
        }
        let (head, body) = pkt.split_at_mut(16);
        let plain = self.key.open_in_place(nonce(0, ctr), Aad::from(&*head), body).ok()?.to_vec();
        if ctr > self.top {
            let by = ctr - self.top;
            self.window = if by >= 64 { 1 } else { self.window << by | 1 };
            self.top = ctr;
            self.addr = Some(from); // the newest genuine packet says where they are now
        } else {
            self.window |= 1 << (self.top - ctr);
        }
        self.seen = Instant::now();
        Some(plain)
    }

    fn send(&mut self, sock: &tokio::net::UdpSocket, plain: &[u8]) -> bool {
        let Some(to) = self.addr else { return false };
        self.sent += 1;
        let mut head = self.id.to_be_bytes().to_vec();
        head.extend_from_slice(&self.sent.to_be_bytes());
        let mut body = plain.to_vec();
        if self.key.seal_in_place_append_tag(nonce(1, self.sent), Aad::from(&head[..]), &mut body).is_err() {
            return false;
        }
        head.extend_from_slice(&body);
        sock.try_send_to(&head, to).is_ok()
    }

    /// Heard from lately (clients say hello every few seconds).
    fn live(&self) -> bool {
        self.addr.is_some() && self.seen.elapsed() < Duration::from_secs(12)
    }
}

pub async fn serve(st: Arc<State>) {
    let Some(sock) = st.udp.as_ref() else { return };
    let mut buf = [0u8; 2048];
    loop {
        let Ok((n, from)) = sock.recv_from(&mut buf).await else {
            tokio::time::sleep(Duration::from_millis(20)).await;
            continue;
        };
        if !(33..=1500).contains(&n) {
            continue;
        }
        let id = u64::from_be_bytes(buf[..8].try_into().unwrap());
        let (user, perms, plain) = {
            let mut g = st.inner.lock().unwrap();
            let Some(user) = g.udp_ids.get(&id).copied() else { continue };
            let Some(s) = g.users.get_mut(&user).filter(|s| s.agreed) else { continue };
            let perms = s.perms;
            let Some(p) = s.udp.as_mut() else { continue };
            let Some(plain) = p.open(&mut buf[..n], from) else { continue };
            if p.rate.0.elapsed() > Duration::from_secs(1) {
                p.rate = (Instant::now(), 0);
            }
            p.rate.1 += 1;
            if p.rate.1 > 140 {
                continue;
            }
            if plain[0] == 0 {
                p.send(sock, &[1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0]);
                continue;
            }
            (user, perms, plain)
        };
        if plain.len() < 8 || plain.len() > 1300 || !st.cfg().allow_voice {
            continue;
        }
        let target = u32::from_be_bytes(plain[1..5].try_into().unwrap());
        let seq = u16::from_be_bytes(plain[5..7].try_into().unwrap());
        let target = match plain[0] {
            2 => Target::Room(target),
            3 => Target::User(target),
            _ => continue,
        };
        relay_voice(&st, user, perms, target, &plain[7..], Some(seq));
    }
}

/// One piece of someone's voice, on to a room or one person: over UDP to
/// those who have it, over their normal connection to everyone else.
pub fn relay_voice(st: &Arc<State>, id: u32, perms: u32, to: Target, audio: &[u8], seq: Option<u16>) {
    let mut guard = st.inner.lock().unwrap();
    let g = &mut *guard;
    let (room, who) = match to {
        Target::Room(room) => {
            if moderation::silenced(g, id, room).is_some() {
                return;
            }
            let Some(r) = g.rooms.get(&room).filter(|r| r.members.contains(&id)) else { return };
            (room, r.members.iter().copied().filter(|u| *u != id).collect::<Vec<_>>())
        }
        Target::User(u) => {
            if perms & P_PM == 0 || u == id {
                return;
            }
            (0, vec![u])
        }
    };
    let seq = {
        let Some(s) = g.users.get_mut(&id) else { return };
        s.voice_seq = seq.unwrap_or(s.voice_seq.wrapping_add(1));
        s.voice_seq
    };
    let mut frame = None;
    let mut plain = vec![if room != 0 { 2u8 } else { 3 }];
    plain.extend_from_slice(&room.to_be_bytes());
    plain.extend_from_slice(&id.to_be_bytes());
    plain.extend_from_slice(&seq.to_be_bytes());
    plain.extend_from_slice(audio);
    for u in who {
        let Some(s) = g.users.get_mut(&u) else { continue };
        if let (Some(sock), Some(p)) = (st.udp.as_ref(), s.udp.as_mut()) {
            if p.live() && p.send(sock, &plain) {
                continue;
            }
        }
        // Sound is dropped, never queued up, when a listener falls behind.
        if s.tx.capacity() > 128 {
            let data = frame.get_or_insert_with(|| {
                let ev = Msg::new(E_VOICE, 0);
                let ev = if room != 0 { ev.u32(F_ROOM_ID, room).u32(F_USER_ID, id) } else { ev.u32(F_USER_ID, id).u32(F_FLAGS, FL_PRIVATE) };
                Arc::new(ev.bytes(F_AUDIO, audio.to_vec()).encode())
            });
            let _ = s.tx.try_send(data.clone());
        }
    }
}
