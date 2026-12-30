//! Kodiak wire protocol, version 1. See doc/PROTOCOL.md.
use std::io;
use tokio::io::{AsyncRead, AsyncReadExt};

pub const VERSION: u16 = 1;
pub const MAX_INBOUND_FRAME: usize = 256 * 1024;

// Requests (client -> server). A successful reply is the type | 0x8000.
pub const T_LOGIN: u16 = 0x01;
pub const T_SET_NICK: u16 = 0x02;
pub const T_USER_LIST: u16 = 0x03;
pub const T_SET_AVATAR: u16 = 0x04;
pub const T_AVATAR_GET: u16 = 0x05;
pub const T_REGISTER: u16 = 0x06;
pub const T_PASSWD: u16 = 0x07;
pub const T_CHAT_SEND: u16 = 0x10;
pub const T_PM_SEND: u16 = 0x11;
pub const T_ROOM_LIST: u16 = 0x12;
pub const T_ROOM_CREATE: u16 = 0x13;
pub const T_ROOM_JOIN: u16 = 0x14;
pub const T_ROOM_LEAVE: u16 = 0x15;
pub const T_VOICE: u16 = 0x16;
pub const T_CHAT_HISTORY: u16 = 0x17;
pub const T_MAIL_SEND: u16 = 0x18;
pub const T_MEMBER_LIST: u16 = 0x19;
pub const T_ROOM_TOPIC: u16 = 0x1a;
pub const T_MUSIC: u16 = 0x1b;
pub const T_MUSIC_INFO: u16 = 0x1c;
pub const T_FILE_LIST: u16 = 0x20;
pub const T_FILE_DOWNLOAD: u16 = 0x21;
pub const T_FILE_UPLOAD: u16 = 0x22;
pub const T_FILE_MKDIR: u16 = 0x23;
pub const T_FILE_DELETE: u16 = 0x24;
pub const T_FILE_SEARCH: u16 = 0x25;
pub const T_FILE_COMMENT: u16 = 0x26;
pub const T_FILE_INFO: u16 = 0x27;
pub const T_NEWS_LIST: u16 = 0x30;
pub const T_NEWS_GET: u16 = 0x31;
pub const T_NEWS_POST: u16 = 0x32;
pub const T_NEWS_DELETE: u16 = 0x33;
pub const T_KICK: u16 = 0x40;
pub const T_BROADCAST: u16 = 0x41;
pub const T_BAN: u16 = 0x42;
pub const T_BAN_LIST: u16 = 0x43;
pub const T_UNBAN: u16 = 0x44;
pub const T_LOG_GET: u16 = 0x45;
pub const T_XFER: u16 = 0x50;
pub const T_TRK_REGISTER: u16 = 0x60;
pub const T_TRK_LIST: u16 = 0x61;
pub const T_ACCT_LIST: u16 = 0x70;
pub const T_ACCT_SET: u16 = 0x71;
pub const T_ACCT_DELETE: u16 = 0x72;
pub const T_PING: u16 = 0x7f;
pub const T_ASSET_LIST: u16 = 0x80;
pub const T_ASSET_GET: u16 = 0x81;
pub const T_ASSET_SET: u16 = 0x82;
pub const T_TYPING: u16 = 0x90;
pub const T_POLL_CREATE: u16 = 0x91;
pub const T_POLL_VOTE: u16 = 0x92;
pub const T_POLL_CLOSE: u16 = 0x93;
pub const T_POLL_GET: u16 = 0x94;
pub const T_PICTURE: u16 = 0x95;
pub const T_BANNER_GET: u16 = 0x96;
pub const T_AGREE: u16 = 0x97;
pub const T_CONFIG_GET: u16 = 0x98;
pub const T_CONFIG_SET: u16 = 0x99;
pub const T_SET_STATUS: u16 = 0x9a;
pub const T_USER_INFO: u16 = 0x9b;
pub const T_CHAT_EDIT: u16 = 0xa0;
pub const T_CHAT_DELETE: u16 = 0xa1;
pub const T_MUTE: u16 = 0xa2;
pub const T_ROOM_SET: u16 = 0xa3;
pub const T_ROOM_KICK: u16 = 0xa4;
pub const T_ROOM_OWNER: u16 = 0xa5;
pub const T_DRAW: u16 = 0xa6;
pub const T_DRAW_GET: u16 = 0xa7;
pub const T_DRAW_CLEAR: u16 = 0xa8;
pub const T_GAME: u16 = 0xa9;
pub const T_KEY_LIST: u16 = 0xaa;
pub const T_KEY_ADD: u16 = 0xab;
pub const T_KEY_DEL: u16 = 0xac;
pub const T_UDP_OPEN: u16 = 0xad;
pub const T_MEMBER_KEY: u16 = 0xb0;
pub const T_INVITE_ADD: u16 = 0xb1;
pub const T_INVITE_LIST: u16 = 0xb2;
pub const T_INVITE_DEL: u16 = 0xb3;
pub const T_DROP_PUT: u16 = 0xb4;
pub const T_DROP_GET: u16 = 0xb5;
pub const T_GUESS: u16 = 0xb6;
pub const T_OK: u16 = 0x8000;
pub const T_ERROR: u16 = 0xffff;

// Events (server -> client, txn 0).
pub const E_CHAT: u16 = 0x101;
pub const E_PM: u16 = 0x102;
pub const E_USER_JOIN: u16 = 0x103;
pub const E_USER_LEAVE: u16 = 0x104;
pub const E_USER_CHANGE: u16 = 0x105;
pub const E_NEWS_POSTED: u16 = 0x106;
pub const E_BROADCAST: u16 = 0x107;
pub const E_KICKED: u16 = 0x108;
pub const E_NEWS_DELETED: u16 = 0x109;
pub const E_ROOM_JOIN: u16 = 0x10a;
pub const E_ROOM_LEAVE: u16 = 0x10b;
pub const E_ROOM_CHANGE: u16 = 0x10c;
pub const E_ROOM_CLOSED: u16 = 0x10d;
pub const E_VOICE: u16 = 0x10e;
pub const E_MAIL: u16 = 0x10f;
pub const E_ROOM_TOPIC: u16 = 0x110;
pub const E_ASSET_CHANGE: u16 = 0x111;
pub const E_MUSIC: u16 = 0x112;
pub const E_MUSIC_INFO: u16 = 0x113;
pub const E_TYPING: u16 = 0x114;
pub const E_POLL: u16 = 0x115;
pub const E_PICTURE: u16 = 0x116;
pub const E_CHAT_EDIT: u16 = 0x117;
pub const E_CHAT_DELETE: u16 = 0x118;
pub const E_PERMS: u16 = 0x119;
pub const E_ROOM_INFO: u16 = 0x11a;
pub const E_DRAW: u16 = 0x11b;
pub const E_DRAW_CLEAR: u16 = 0x11c;
pub const E_GAME: u16 = 0x11d;
pub const E_ROOM_KICKED: u16 = 0x11e;
pub const E_MUTED: u16 = 0x11f;
pub const E_GUESS: u16 = 0x120;

// Fields.
pub const F_TEXT: u16 = 1;
pub const F_LOGIN: u16 = 2;
pub const F_PASSWORD: u16 = 3;
pub const F_NICK: u16 = 4;
pub const F_ICON: u16 = 5;
pub const F_USER_ID: u16 = 6;
pub const F_PERMS: u16 = 7;
pub const F_SERVER_NAME: u16 = 8;
pub const F_MOTD: u16 = 9;
pub const F_USER: u16 = 10;
pub const F_PATH: u16 = 11;
pub const F_OFFSET: u16 = 12;
pub const F_SIZE: u16 = 13;
pub const F_TOKEN: u16 = 14;
pub const F_ENTRY: u16 = 15;
pub const F_NEWS_ID: u16 = 16;
pub const F_PARENT_ID: u16 = 17;
pub const F_SUBJECT: u16 = 18;
pub const F_BODY: u16 = 19;
pub const F_POST: u16 = 20;
pub const F_EMOTE: u16 = 21;
pub const F_ERR_CODE: u16 = 22;
pub const F_VERSION: u16 = 23;
pub const F_TIME: u16 = 24;
pub const F_AUTHOR: u16 = 25;
pub const F_ROOM_ID: u16 = 26;
pub const F_ROOM: u16 = 27;
pub const F_NAME: u16 = 28;
pub const F_PORT: u16 = 29;
pub const F_COUNT: u16 = 30;
pub const F_HOST: u16 = 31;
pub const F_SERVER: u16 = 32;
pub const F_ACCOUNT: u16 = 33;
pub const F_AVATAR: u16 = 34;
pub const F_NEW_PASSWORD: u16 = 35;
pub const F_AUDIO: u16 = 36;
pub const F_LINE: u16 = 37;
pub const F_BAN: u16 = 38;
pub const F_KIND: u16 = 39;
pub const F_DATA: u16 = 40;
pub const F_ASSET: u16 = 41;
pub const F_FLAGS: u16 = 42;
pub const F_OPTION: u16 = 43;
pub const F_SETTING: u16 = 44;
pub const F_STATUS: u16 = 45;
pub const F_MSG_ID: u16 = 46;
pub const F_REPLY_TO: u16 = 47;
pub const F_QUOTE: u16 = 48;
pub const F_PUBKEY: u16 = 49;
pub const F_SIGN_KEY: u16 = 50;
pub const F_SIGNATURE: u16 = 51;
pub const F_SEALED: u16 = 52;
pub const F_STROKE: u16 = 53;
pub const F_KEY: u16 = 54;
pub const F_DROP: u16 = 55;
pub const F_INVITE: u16 = 56;

/// FLAGS after a LINE in chat history: written by the person asking; edited since.
pub const LF_MINE: u32 = 1;
pub const LF_EDITED: u32 = 2;
/// A whiteboard is 640 by 400; a stroke is u8 colour, u8 width, then u16 x, u16 y pairs.
pub const BOARD_W: u16 = 640;
pub const BOARD_H: u16 = 400;

/// FLAGS on a user: away from the keyboard.
pub const UF_AWAY: u32 = 1;
/// FLAGS on a voice, typing or picture event: it came privately, not through a room.
pub const FL_PRIVATE: u32 = 1;
/// FLAGS on a private message: it waited on the server.
pub const FL_LATE: u32 = 1;
/// FLAGS on ROOM_INFO and ROOM_SET: the room stays when everyone has left.
pub const FL_KEEP: u32 = 1;
/// FLAGS on a poll: voting has ended.
pub const FL_CLOSED: u32 = 1;
/// FLAGS in the login reply: the server has a welcome text; it must be agreed to.
pub const FL_WELCOME: u32 = 1;
pub const FL_MUST_AGREE: u32 = 2;
/// A picture in chat: u16 width, u16 height, then RGB pixels.
pub const PICTURE_MAX_SIDE: usize = 240;

/// Server-wide extras an administrator uploads.
pub const KIND_EMOJI: u8 = 1; // 32x32 RGBA, like a profile picture
pub const KIND_SOUND: u8 = 2; // 16 kHz mono signed 16-bit samples, at most four seconds
pub const SOUND_MAX_BYTES: usize = 16000 * 2 * 4;

/// Set in a ROOM blob's member count when the room needs a password, and
/// in an ACCOUNT blob's permissions when the account awaits approval.
pub const FLAG_TOP: u32 = 0x8000_0000;

/// ICON value meaning "this user has a picture; fetch it with AVATAR_GET".
pub const ICON_CUSTOM: u16 = 0xffff;
/// A profile picture is 32x32 RGBA, uncompressed.
pub const AVATAR_BYTES: usize = 32 * 32 * 4;

// Error codes.
pub const ERR_BAD_REQUEST: u16 = 1;
pub const ERR_AUTH: u16 = 2;
pub const ERR_DENIED: u16 = 3;
pub const ERR_NOT_FOUND: u16 = 4;
pub const ERR_EXISTS: u16 = 5;
pub const ERR_FULL: u16 = 6;
pub const ERR_INTERNAL: u16 = 7;

// Permission bits.
pub const P_CHAT: u32 = 1;
pub const P_PM: u32 = 2;
pub const P_DOWNLOAD: u32 = 4;
pub const P_UPLOAD: u32 = 8;
pub const P_MKDIR: u32 = 16;
pub const P_DELETE: u32 = 32;
pub const P_NEWS_READ: u32 = 64;
pub const P_NEWS_POST: u32 = 128;
pub const P_NEWS_DELETE: u32 = 256;
pub const P_KICK: u32 = 512;
pub const P_BROADCAST: u32 = 1024;
pub const P_ROOMS: u32 = 2048;
pub const P_ACCOUNTS: u32 = 4096;
pub const P_ADMIN: u32 = 0x1fff;
pub const P_ADMIN_V0: u32 = 0x7ff; // what "admin" meant before rooms and account editing existed
pub const P_USER: u32 = P_CHAT | P_PM | P_DOWNLOAD | P_UPLOAD | P_MKDIR | P_NEWS_READ | P_NEWS_POST | P_ROOMS;
pub const P_GUEST: u32 = P_CHAT | P_DOWNLOAD | P_NEWS_READ;

#[derive(Debug, Clone)]
pub struct Msg {
    pub ty: u16,
    pub txn: u32,
    pub fields: Vec<(u16, Vec<u8>)>,
}

impl Msg {
    pub fn new(ty: u16, txn: u32) -> Self {
        Msg { ty, txn, fields: Vec::new() }
    }
    pub fn bytes(mut self, id: u16, v: impl Into<Vec<u8>>) -> Self {
        self.fields.push((id, v.into()));
        self
    }
    pub fn str(self, id: u16, s: &str) -> Self {
        self.bytes(id, s.as_bytes().to_vec())
    }
    pub fn u8(self, id: u16, v: u8) -> Self {
        self.bytes(id, vec![v])
    }
    pub fn u16(self, id: u16, v: u16) -> Self {
        self.bytes(id, v.to_be_bytes().to_vec())
    }
    pub fn u32(self, id: u16, v: u32) -> Self {
        self.bytes(id, v.to_be_bytes().to_vec())
    }
    pub fn u64(self, id: u16, v: u64) -> Self {
        self.bytes(id, v.to_be_bytes().to_vec())
    }
    pub fn get(&self, id: u16) -> Option<&[u8]> {
        self.fields.iter().find(|(i, _)| *i == id).map(|(_, v)| v.as_slice())
    }
    pub fn get_str(&self, id: u16) -> Option<&str> {
        self.get(id).and_then(|b| std::str::from_utf8(b).ok())
    }
    pub fn get_u16(&self, id: u16) -> Option<u16> {
        self.get(id).and_then(|b| b.try_into().ok()).map(u16::from_be_bytes)
    }
    pub fn get_u32(&self, id: u16) -> Option<u32> {
        self.get(id).and_then(|b| b.try_into().ok()).map(u32::from_be_bytes)
    }
    pub fn get_u64(&self, id: u16) -> Option<u64> {
        self.get(id).and_then(|b| b.try_into().ok()).map(u64::from_be_bytes)
    }
    pub fn encode(&self) -> Vec<u8> {
        let body: usize = 6 + self.fields.iter().map(|(_, v)| 6 + v.len()).sum::<usize>();
        let mut out = Vec::with_capacity(4 + body);
        out.extend_from_slice(&(body as u32).to_be_bytes());
        out.extend_from_slice(&self.ty.to_be_bytes());
        out.extend_from_slice(&self.txn.to_be_bytes());
        for (id, v) in &self.fields {
            out.extend_from_slice(&id.to_be_bytes());
            out.extend_from_slice(&(v.len() as u32).to_be_bytes());
            out.extend_from_slice(v);
        }
        out
    }
    pub fn decode(buf: &[u8]) -> io::Result<Msg> {
        let bad = || io::Error::new(io::ErrorKind::InvalidData, "malformed frame");
        if buf.len() < 6 {
            return Err(bad());
        }
        let ty = u16::from_be_bytes([buf[0], buf[1]]);
        let txn = u32::from_be_bytes([buf[2], buf[3], buf[4], buf[5]]);
        let mut fields = Vec::new();
        let mut p = 6;
        while p < buf.len() {
            if buf.len() - p < 6 {
                return Err(bad());
            }
            let id = u16::from_be_bytes([buf[p], buf[p + 1]]);
            let len = u32::from_be_bytes([buf[p + 2], buf[p + 3], buf[p + 4], buf[p + 5]]) as usize;
            p += 6;
            if buf.len() - p < len {
                return Err(bad());
            }
            fields.push((id, buf[p..p + len].to_vec()));
            p += len;
        }
        Ok(Msg { ty, txn, fields })
    }
}

pub async fn read_frame<R: AsyncRead + Unpin>(r: &mut R) -> io::Result<Msg> {
    let len = r.read_u32().await? as usize;
    if !(6..=MAX_INBOUND_FRAME).contains(&len) {
        return Err(io::Error::new(io::ErrorKind::InvalidData, "bad frame length"));
    }
    let mut buf = vec![0u8; len];
    r.read_exact(&mut buf).await?;
    Msg::decode(&buf)
}

pub fn error(txn: u32, code: u16, text: &str) -> Msg {
    Msg::new(T_ERROR, txn).u16(F_ERR_CODE, code).str(F_TEXT, text)
}
