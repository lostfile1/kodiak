# Kodiak protocol, version 1

A new protocol, not compatible with the original KDX (whose protocol was never
published). Default port: **10700**.

## Transport

TCP, then TLS 1.3. The server uses a self-signed certificate it generates on
first run. Clients do not check a certificate chain; they pin the SHA-256
fingerprint of the certificate the first time they see a server and refuse a
silent change later (trust on first use, like SSH).

## Frames

All integers are big-endian.

    u32  length of everything after this field
    u16  type
    u32  transaction id
    fields...

Each field:

    u16  field id
    u32  length
    ...  data

A request carries a non-zero transaction id chosen by the client. The reply
carries the same id and the type `request | 0x8000`, or type `0xFFFF` (error)
with `ERR_CODE` and `TEXT`. Events from the server have transaction id 0.
Unknown fields must be ignored. The server rejects inbound frames over 256 KiB.

## Requests

| Type | Name | Fields | Reply fields |
|---|---|---|---|
| 0x01 | LOGIN | VERSION, LOGIN, PASSWORD (or SIGN_KEY and SIGNATURE, see "Key login"), NICK, ICON, AVATAR (optional), PUBKEY (optional) | VERSION, SERVER_NAME, MOTD, USER_ID, PERMS, NICK (as granted; the server keeps nicknames unique) |
| 0x02 | SET_NICK | NICK, ICON | |
| 0x03 | USER_LIST | | USER (repeated) |
| 0x04 | SET_AVATAR | AVATAR (empty to remove) | |
| 0x05 | AVATAR_GET | USER_ID | USER_ID, AVATAR |
| 0x06 | REGISTER | LOGIN, PASSWORD, INVITE (optional) | TEXT (first frame on a connection, instead of LOGIN) |
| 0x07 | PASSWD | PASSWORD (current), NEW_PASSWORD | |
| 0x10 | CHAT_SEND | TEXT, EMOTE, ROOM_ID (absent or 0 = main chat), NAME (optional: one of the server's sounds to play with it), REPLY_TO (optional) | MSG_ID |
| 0x11 | PM_SEND | USER_ID or LOGIN (an account, here or not), and TEXT or SEALED; KIND = 1 when it announces a file; with LOGIN and SEALED also PUBKEY (the key it was sealed for) | FLAGS = 1 when it has to wait |
| 0x12 | ROOM_LIST | | ROOM (repeated) |
| 0x13 | ROOM_CREATE | NAME, PASSWORD (optional: makes it private) | ROOM_ID |
| 0x14 | ROOM_JOIN | ROOM_ID, PASSWORD (private rooms) | ROOM_ID, NAME, TEXT (topic), USER_ID (repeated: the members), SUBJECT and PARENT_ID (title and player, when music is playing), COUNT (strokes, when the whiteboard is not empty); a ROOM_INFO event follows |
| 0x15 | ROOM_LEAVE | ROOM_ID | |
| 0x16 | VOICE | ROOM_ID, AUDIO | none: voice frames are never answered |
| 0x17 | CHAT_HISTORY | ROOM_ID (0 = main chat) | ROOM_ID, then for each line: LINE, MSG_ID, FLAGS (1 = you wrote it, 2 = edited), and REPLY_TO and QUOTE if it was an answer |
| 0x18 | MAIL_SEND | LOGIN, TEXT | |
| 0x19 | MEMBER_LIST | | ACCOUNT (repeated; the number is 1 when online) |
| 0x1A | ROOM_TOPIC | ROOM_ID, TEXT (whoever runs the room, or a moderator) | |
| 0x1B | MUSIC | ROOM_ID, AUDIO | none: music frames are never answered |
| 0x1C | MUSIC_INFO | ROOM_ID, TEXT (title; empty = stop) | |
| 0x20 | FILE_LIST | PATH | ENTRY (repeated), TEXT (a note such as "Drop box", when the folder has a rule) |
| 0x21 | FILE_DOWNLOAD | PATH, OFFSET | TOKEN, SIZE, OFFSET |
| 0x22 | FILE_UPLOAD | PATH, SIZE | TOKEN, OFFSET |
| 0x23 | FILE_MKDIR | PATH | |
| 0x24 | FILE_DELETE | PATH | |
| 0x25 | FILE_SEARCH | TEXT | ENTRY (repeated; names are whole paths) |
| 0x26 | FILE_COMMENT | PATH, TEXT (empty removes it) | |
| 0x27 | FILE_INFO | PATH | TEXT (description), SIZE, TIME |
| 0x30 | NEWS_LIST | | POST (repeated) |
| 0x31 | NEWS_GET | NEWS_ID | NEWS_ID, AUTHOR, SUBJECT, TIME, BODY |
| 0x32 | NEWS_POST | PARENT_ID, SUBJECT, BODY | NEWS_ID |
| 0x33 | NEWS_DELETE | NEWS_ID | |
| 0x40 | KICK | USER_ID | |
| 0x41 | BROADCAST | TEXT | |
| 0x42 | BAN | USER_ID, TEXT (reason) | |
| 0x43 | BAN_LIST | | BAN (repeated) |
| 0x44 | UNBAN | TIME (the ban's timestamp) | |
| 0x45 | LOG_GET | | LINE (repeated, oldest first) |
| 0x50 | XFER | TOKEN | (transfer connections only) |
| 0x60 | TRK_REGISTER | NAME, TEXT, PORT, COUNT, HOST, PASSWORD | (trackers only) |
| 0x61 | TRK_LIST | | SERVER (repeated) (trackers only) |
| 0x70 | ACCT_LIST | | ACCOUNT (repeated) |
| 0x71 | ACCT_SET | LOGIN, PERMS, PASSWORD | creates or updates; PASSWORD optional on update |
| 0x72 | ACCT_DELETE | LOGIN | |
| 0x7F | PING | | |
| 0x80 | ASSET_LIST | | ASSET (repeated) |
| 0x81 | ASSET_GET | KIND, NAME | KIND, NAME, DATA |
| 0x82 | ASSET_SET | KIND, NAME, DATA (empty to remove) | |
| 0x90 | TYPING | ROOM_ID (0 = main chat) or USER_ID | none: never answered |
| 0x91 | POLL_CREATE | ROOM_ID, TEXT (question), NAME (repeated: 2 to 8 choices) | |
| 0x92 | POLL_VOTE | ROOM_ID, COUNT (the choice, from 0) | |
| 0x93 | POLL_CLOSE | ROOM_ID | |
| 0x94 | POLL_GET | ROOM_ID | the poll as in the POLL event, and COUNT (your choice) if you voted; nothing if there is none |
| 0x95 | PICTURE | ROOM_ID (0 = main chat) or USER_ID, DATA | |
| 0x96 | BANNER_GET | | TEXT, FLAGS (2 = must be accepted) |
| 0x97 | AGREE | | |
| 0x98 | CONFIG_GET | | SETTING (repeated) |
| 0x99 | CONFIG_SET | NAME, TEXT | |
| 0x9A | SET_STATUS | FLAGS (1 = away) and/or TEXT (a line about yourself) | |
| 0x9B | USER_INFO | USER_ID | USER_ID, NICK, TEXT, TIME (connected since), COUNT (seconds since they last wrote), FLAGS, KIND (0 guest, 1 account), PUBKEY if they have one; AUTHOR (their account) for members; LOGIN and HOST for moderators |
| 0xA0 | CHAT_EDIT | ROOM_ID (0 = main chat), MSG_ID, TEXT | |
| 0xA1 | CHAT_DELETE | ROOM_ID, MSG_ID | |
| 0xA2 | MUTE | USER_ID, COUNT (minutes; 0 = may speak again), ROOM_ID (absent = the whole server) | |
| 0xA3 | ROOM_SET | ROOM_ID, and PASSWORD (empty = open) and/or COUNT (slow mode, seconds) and/or FLAGS (1 = the room stays when empty) | |
| 0xA4 | ROOM_KICK | ROOM_ID, USER_ID | |
| 0xA5 | ROOM_OWNER | ROOM_ID, USER_ID | |
| 0xA6 | DRAW | ROOM_ID, STROKE | |
| 0xA7 | DRAW_GET | ROOM_ID | STROKE (repeated, oldest first) |
| 0xA8 | DRAW_CLEAR | ROOM_ID | |
| 0xA9 | GAME | USER_ID, TEXT (at most 1000 bytes) | |
| 0xAA | KEY_LIST | | KEY (repeated) |
| 0xAB | KEY_ADD | SIGN_KEY, NAME, PASSWORD | |
| 0xAC | KEY_DEL | SIGN_KEY | |
| 0xAD | UDP_OPEN | | TOKEN (8 bytes: the id), DATA (32 bytes: the key), PORT |
| 0xB0 | MEMBER_KEY | LOGIN | AUTHOR (the account), PUBKEY if known, and USER_ID and NICK while they are here |
| 0xB1 | INVITE_ADD | COUNT (accounts, 1 to 100), TIME (days, 1 to 365) | INVITE (the code), PORT (u32, the browser client's; 0 = none) |
| 0xB2 | INVITE_LIST | | INVITE (repeated), PORT |
| 0xB3 | INVITE_DEL | INVITE (the code) | |
| 0xB4 | DROP_PUT | USER_ID or LOGIN, SIZE | TOKEN, OFFSET, DROP |
| 0xB5 | DROP_GET | DROP, OFFSET; or DROP and FLAGS = 1 (it has arrived, forget it) | TOKEN, SIZE, OFFSET |
| 0xB6 | GUESS | ROOM_ID, KIND = 0 to stop (absent = start) | |

LOGIN must be the first frame on a connection. An empty LOGIN (or "guest")
joins as a guest if the server allows it.

## Events

| Type | Name | Fields |
|---|---|---|
| 0x101 | CHAT | USER_ID, NICK, TEXT, EMOTE, TIME, ROOM_ID (room chat only), NAME (a sound to play, when the sender asked for one), MSG_ID, REPLY_TO and QUOTE (an answer, and what it answers) |
| 0x102 | PM | USER_ID (0 = they are not here now), NICK, TIME, and TEXT or SEALED; PUBKEY (the sender's); AUTHOR (the sender's account, between members); FLAGS = 1 (it waited on the server); KIND = 1 (it announces a file) |
| 0x103 | USER_JOIN | USER |
| 0x104 | USER_LEAVE | USER_ID |
| 0x105 | USER_CHANGE | USER |
| 0x106 | NEWS_POSTED | POST |
| 0x107 | BROADCAST | TEXT |
| 0x108 | KICKED | TEXT |
| 0x109 | NEWS_DELETED | NEWS_ID (repeated) |
| 0x10A | ROOM_JOIN | ROOM_ID, USER_ID (sent to the room's members) |
| 0x10B | ROOM_LEAVE | ROOM_ID, USER_ID (sent to the room's members) |
| 0x10C | ROOM_CHANGE | ROOM (sent to everyone: created, or member count changed) |
| 0x10D | ROOM_CLOSED | ROOM_ID (sent to everyone: the last member left) |
| 0x10E | VOICE | ROOM_ID, USER_ID, AUDIO (sent to the room's other members) |
| 0x10F | MAIL | AUTHOR, TEXT, TIME (a message left for you) |
| 0x110 | ROOM_TOPIC | ROOM_ID, TEXT, NICK (sent to the room's members) |
| 0x111 | ASSET_CHANGE | KIND, NAME, COUNT (1 = added or replaced, 0 = removed), TIME |
| 0x112 | MUSIC | ROOM_ID, USER_ID, AUDIO (sent to the room's other members) |
| 0x113 | MUSIC_INFO | ROOM_ID, USER_ID, TEXT (title; empty = the music stopped) |
| 0x114 | TYPING | USER_ID, and ROOM_ID (0 = main chat) or FLAGS = 1 (to you alone) |
| 0x115 | POLL | ROOM_ID, USER_ID and NICK (who asked), TEXT, FLAGS (1 = closed), OPTION (repeated) |
| 0x116 | PICTURE | USER_ID, NICK, TIME, DATA, and ROOM_ID or FLAGS = 1 (to you alone) |
| 0x117 | CHAT_EDIT | ROOM_ID, MSG_ID, TEXT |
| 0x118 | CHAT_DELETE | ROOM_ID, MSG_ID |
| 0x119 | PERMS | PERMS (what you may do has changed) |
| 0x11A | ROOM_INFO | ROOM_ID, USER_ID (who runs it; 0 = nobody who is here), COUNT (slow mode, seconds), FLAGS (1 = stays when empty) |
| 0x11B | DRAW | ROOM_ID, USER_ID, STROKE |
| 0x11C | DRAW_CLEAR | ROOM_ID, USER_ID, FLAGS = 1 (a turn of the drawing game begins or ends) |
| 0x11D | GAME | USER_ID, NICK, TEXT |
| 0x11E | ROOM_KICKED | ROOM_ID, TEXT (you were put out) |
| 0x11F | MUTED | ROOM_ID (0 = the whole server), USER_ID, COUNT, TEXT (a line to show) |
| 0x120 | GUESS | ROOM_ID, KIND (1 a turn begins, 2 someone got it, 3 the game is over, 4 the turn is over), USER_ID (who draws), COUNT (seconds left), TEXT (a line to show), BODY (the word, to whoever draws) |

## Fields

| Id | Name | Type |
|---|---|---|
| 1 | TEXT | UTF-8 |
| 2 | LOGIN | UTF-8 |
| 3 | PASSWORD | UTF-8 |
| 4 | NICK | UTF-8 |
| 5 | ICON | u16: 0 none, 1 smiley, 2 heart, 3 star, 4 cat, 5 robot, 6 ghost, 7 bolt, 8 note, 9 diamond, 10 skull, 11 invader, 0xFFFF own picture (fetch it with AVATAR_GET) |
| 6 | USER_ID | u32 |
| 7 | PERMS | u32 bit mask |
| 8 | SERVER_NAME | UTF-8 |
| 9 | MOTD | UTF-8 |
| 10 | USER | u32 id, u16 icon, u32 perms, nick |
| 11 | PATH | UTF-8, `/` separated, relative to the shared folder |
| 12 | OFFSET | u64 |
| 13 | SIZE | u64 |
| 14 | TOKEN | 16 bytes |
| 15 | ENTRY | u8 kind (0 file, 1 folder), u64 size, u64 mtime, name |
| 16 | NEWS_ID | u32 |
| 17 | PARENT_ID | u32 (0 or absent = new thread) |
| 18 | SUBJECT | UTF-8 |
| 19 | BODY | UTF-8 |
| 20 | POST | u32 id, u32 parent, u64 time, u16 author length, author, subject |
| 21 | EMOTE | u8 (1 = "/me" action) |
| 22 | ERR_CODE | u16 |
| 23 | VERSION | u16 |
| 24 | TIME | u64 Unix seconds |
| 25 | AUTHOR | UTF-8 |
| 26 | ROOM_ID | u32 |
| 27 | ROOM | u32 id, u32 member count (top bit set: needs a password), name |
| 28 | NAME | UTF-8 |
| 29 | PORT | u16 |
| 30 | COUNT | u32 |
| 31 | HOST | ASCII host name or address |
| 32 | SERVER | u16 port, u32 users, u16 host length, host, u16 name length, name, description |
| 33 | ACCOUNT | u32 perms (top bit set: awaiting approval), login |
| 34 | AVATAR | exactly 4096 bytes: 32 x 32 pixels, RGBA, row by row |
| 35 | NEW_PASSWORD | UTF-8 |
| 36 | AUDIO | one 20 ms Opus frame: 16 kHz mono for voice, 48 kHz stereo for music |
| 37 | LINE | u64 time, u8 emote, u16 nick length, nick, text |
| 38 | BAN | u64 time, then five lines of text: address, account, nickname, reason, who banned |
| 39 | KIND | u8: 1 emoji, 2 sound |
| 40 | DATA | bytes (see "Emoji and sounds") |
| 41 | ASSET | u8 kind, u64 time last changed, name |
| 42 | FLAGS | u32, meaning by context (see each message) |
| 43 | OPTION | u32 votes, then the choice's text |
| 44 | SETTING | four parts separated by newlines: name, kind, what it does, value (the value may itself contain newlines) |
| 45 | STATUS | u32 user id, u32 flags (1 = away) |
| 46 | MSG_ID | u64 |
| 47 | REPLY_TO | u64: a MSG_ID |
| 48 | QUOTE | UTF-8: the start of the message being answered |
| 49 | PUBKEY | 32 bytes, X25519 |
| 50 | SIGN_KEY | 32 bytes, Ed25519 |
| 51 | SIGNATURE | 64 bytes, Ed25519 |
| 52 | SEALED | see "Sealed private messages" |
| 53 | STROKE | u8 colour (0 to 7), u8 width (1 to 20), then u16 x, u16 y for each point (at most 512) |
| 54 | KEY | 32 bytes SIGN_KEY, u64 time added, name |
| 55 | DROP | 16 bytes: a file waiting for one person |
| 56 | INVITE | a code; in INVITE_LIST: u32 accounts left, u64 good until, code, newline, who made it |

Error codes: 1 bad request, 2 authentication, 3 denied, 4 not found,
5 already exists, 6 full, 7 internal.

## Permissions

| Bit | Meaning | | Bit | Meaning |
|---|---|---|---|---|
| 1 | chat | | 64 | read news |
| 2 | private messages | | 128 | post news |
| 4 | download | | 256 | delete news |
| 8 | upload | | 512 | kick users |
| 16 | create folders | | 1024 | broadcast |
| 32 | delete files | | 2048 | create rooms |
| | | | 4096 | manage accounts |

Defaults: guest = 69 (chat, download, read news); user = 2271; admin = 8191.
Joining a room needs only the chat permission.

## Voice

A client that is a member of a room sends VOICE frames, each carrying one
20 ms Opus frame (16 kHz mono). The server answers nothing and relays each
frame as a VOICE event to the room's other members. Sound is best-effort:
the server drops frames from a sender who exceeds 140 a second (voice and
music together) and frames for a listener whose queue is filling up, rather
than delaying anything else.

Voice may also go over UDP. UDP_OPEN returns an id, a key and a port; every
packet is then

    8 bytes id | u64 counter | ChaCha20-Poly1305 ciphertext and tag

with the nonce `direction (0 from the client, 1 from the server), 0, 0, 0,
counter` and the first 16 bytes as additional data. A counter that was seen
before, or is far behind, is dropped. Inside, from the client: u8 kind (0
ping, 2 room, 3 one person), u32 room or user, u16 sequence number, Opus
frame. From the server: u8 kind (1 answer to a ping, 2, 3), u32 room, u32
user, u16 sequence number, Opus frame. The client sends a ping every few
seconds; while answers come back it uses UDP, otherwise VOICE frames. The
server sends to the address the last genuine packet came from. The rules
(membership, permissions, mutes, 140 frames a second) are the same.

## Music in a room

One member at a time may play music into a room. They first send MUSIC_INFO
with the track's title; the server refuses if someone else is playing (a
player who has sent nothing for 15 seconds no longer counts) and otherwise
tells the room with a MUSIC_INFO event. The player then sends MUSIC frames,
one 20 ms Opus frame each (48 kHz stereo), at the pace they should be heard;
the server relays them as MUSIC events to the other members and ignores
MUSIC frames from anyone but the announced player. MUSIC_INFO with an empty
title, leaving the room or disconnecting ends it. A client joining mid-track
learns the title and the player from the ROOM_JOIN reply. The server never
decodes any of it. `allow_music = false` in the server's settings turns the
feature off.

## Emoji and sounds

A server keeps a small set of pictures and short sounds for its chat, each
under a name of 1 to 24 characters from `a-z`, `0-9` and `_`:

* an emoji is exactly 4096 bytes, 32 x 32 pixels of RGBA like a profile
  picture; chat text refers to it as `:name:` and clients draw it in place.
  The text itself is not changed by the server.
* a sound is 16 kHz mono signed 16-bit little-endian samples, between 320
  and 128000 bytes (20 ms to 4 s).

Clients fetch the list after logging in (ASSET_LIST), then each item
(ASSET_GET), and are told of changes by ASSET_CHANGE. ASSET_SET needs the
manage-accounts permission; a server holds at most 200 emoji and 50 sounds.
CHAT_SEND may carry the NAME of a sound: the server passes it on in the CHAT
event, at most once every 5 seconds per sender, and clients play it. By
convention clients also play sounds named `message`, `mention`, `join`,
`leave`, `news` and `announce` when those things happen. The server stores
these files as they arrive and never interprets them. The reference server
starts with a generated set that includes those six.

## Away, user info, typing

SET_STATUS sets a user's away flag and the line they wrote about themselves
(kept with their account, if they have one). USER_JOIN and USER_CHANGE
events carry the flags in FLAGS beside the USER blob, and the USER_LIST
reply carries one STATUS per user, so that clients which do not know about
flags still read the blobs. USER_INFO looks one user up.

TYPING is passed on, as a TYPING event, to the main chat, a room's other
members or one person, at most once a second per sender. Like sound it is
never answered.

VOICE with a USER_ID and no ROOM_ID is a call with one person: it needs the
private-message permission and reaches only that user, as a VOICE event
with FLAGS = 1. Whether to play it is the receiving client's choice.

## Changing, deleting, answering

Every line of the main chat and of a room has a MSG_ID, unique on the
server. Its writer may edit or delete it while it is in the history;
moderators, and in a room whoever runs it, may delete any. When a message is
deleted, answers to it lose their QUOTE.

## Keeping order

The account (or, for a guest, the connection) that creates a room runs it.
It may set the topic, password and slow mode, mute, put out (the person
cannot come back for ten minutes) and hand the room over; so may anyone with
the kick permission. If a guest who runs a room leaves, it passes to whoever
has been there longest. Moderators cannot be muted or put out. MUTE without
a ROOM_ID needs the kick permission. Slow mode does not hold back
moderators or whoever runs the room.

ROOM_SET with FLAGS = 1 makes a room permanent: it stays when its last
member leaves and is saved with its topic, password, history (50 lines) and
whiteboard. Only an account can run one, five at most, a hundred on a
server. ROOM_IDs change when the server restarts; names do not. FLAGS = 0
undoes it, and moderators may send that without being in the room.

## The whiteboard

Each room has a sheet of 640 by 400. A stroke is sent when it is finished,
or in pieces while it grows, each piece beginning with the last point of the
one before. The server keeps the newest strokes (up to a limit) until the
room closes, and does not send a stroke back to whoever drew it.

## Drawing and guessing

GUESS starts a game in a room with at least two people and an empty
whiteboard: up to twelve members draw in turn, 80 seconds each. The server
picks the word and tells it to whoever draws. While a turn lasts only they
may DRAW or DRAW_CLEAR, and a CHAT_SEND by anyone else that contains the
word (as a word) is answered with OK but not passed on: it counts, for 10
points and one more for every four seconds left; whoever draws gets 8 each
time. Lines that would give the word away are refused. Whoever runs the room
can stop the game.

## Games

GAME passes a line of text to one person; the server does not read it. The
clients use `KIND ID VERB ...` with KIND `chess`, `checkers`, `ships`,
`go` or `four` and an ID made up by whoever invites:

* `invite white` or `invite black` (the side offered), `accept`, `decline`,
  `resign`, `draw` (an offer; it stands when both have sent it)
* `move e2e4`, with `q`, `r` or `n` added for a promotion; a checkers move
  is one step or one jump, squares named as in chess, black at the top
* `ready HASH`: SHA-256, in hex, of `SALT:BOARD`, where SALT is 32 hex digits
  and BOARD 100 characters, `.` or a ship's letter `a` to `e`
* `shot N` (0 to 99), answered by `hit N R` with R 1 miss, 2 hit, 3 sunk; the
  turn passes after every shot. Whoever got `invite black` shoots second.
* `go`: `invite SIDE SIZE` with SIZE 9 or 13; `put N` (points from the top
  left, row by row, from 0) or `pass`; black begins. A position may not come
  back. After two passes both count stones and surrounded points; White has
  6.5 more.
* `four`: `put C` drops a disc in column 0 to 6; black begins
* `reveal BOARD SALT` when a game of ships ends, to check it against HASH

A move that the rules do not allow ends the game.

## Keys

Each person has one secret file with two keys: an Ed25519 key for logging in
and a secret from which a different X25519 key is derived for every server
(so that two servers cannot tell it is the same person). PUBKEY in LOGIN
announces the latter; the server passes it on in PM and USER_INFO.

### Key login

LOGIN with SIGN_KEY and SIGNATURE instead of PASSWORD. The signature is over

    "kodiak-login-1" 0x00 | 32 bytes | login in lower case

where the 32 bytes are the TLS 1.3 exporter value for the label
`EXPORTER-kodiak-login` with no context, so a signature is worth nothing on
any other connection. KEY_ADD needs the account's password.

### Sealed private messages

    0x01 | 32 bytes one-time X25519 key | ciphertext | 16 bytes tag

The ciphertext is ChaCha20-Poly1305 of `u64 time written | text`, filled up
with zero bytes to a multiple of 64 so that its length says little. Its key
is derived from two shared secrets, one-time key with the receiver's key and
the sender's key with the receiver's key, and the three public keys: only
the receiver can open it, and they know it came from the sender. Receivers
refuse a one-time key they have seen before. Clients remember people's keys
and warn when one changes; `client/crypt.c` is the reference.

### Messages that wait

PM_SEND with a LOGIN reaches the account's sessions that can read it (for a
SEALED one, those whose PUBKEY is the one given) or is kept until there is
one: 50 messages for each account, a sealed one for 90 days. The server
remembers the PUBKEY each account last logged in with; MEMBER_KEY tells it.
MAIL_SEND, from before 0.8, still works and is never sealed.

### Files for one person

The sender encrypts the file and hands it over with DROP_PUT and an ordinary
transfer. It is a row of pieces of 65536 bytes (the last may be shorter),
each ChaCha20-Poly1305 with its 16 byte tag after it, under one random key;
the nonce is `u8 1 for the last piece, else 0 | 3 zero bytes | u64 number of
the piece`. Then a SEALED message with KIND = 1 tells the receiver:

    a line for people to read
    KF1 DROP-in-hex KEY-in-hex SIZE-of-the-file
    NAME

Only the account or connection it was sent to can fetch it. The server
forgets it after two days or after DROP_GET with FLAGS = 1.

## Pictures in chat

PICTURE carries DATA of u16 width, u16 height (each 1 to 240) and then
width x height RGB pixels; the server checks that the length matches and
passes it on unread as a PICTURE event, to the main chat or a room
(including the sender) or to one person (not echoed). One picture per
sender every three seconds; they are not kept in the chat history.
`allow_chat_pictures = false` turns them off.

## Polls

The main chat (room 0) and each room hold at most one poll. POLL_CREATE
replaces a closed poll or the asker's own; a moderator can replace anyone's.
POLL_VOTE records one choice per account (per connection for guests);
voting again moves the vote. POLL_CLOSE is for the asker or a moderator.
Every change is sent to the members as a POLL event with the totals.

## Welcome text

If the server has a `welcome` text, the LOGIN reply's FLAGS has bit 1 set,
and bit 2 if it must be accepted (`require_agreement`). BANNER_GET returns
the text. Until a session on such a server sends AGREE, every request but
PING, BANNER_GET and AGREE is refused.

## Settings

CONFIG_GET and CONFIG_SET (manage-accounts permission) read and change the
settings that can change while the server runs. Each SETTING names its kind
(`text`, `lines`, `yesno`, `number`, or choices separated by `|`) so a
client can offer the right editor. The server validates the value, applies
it and rewrites `config.toml`.

## Accounts made by their owners

When the server's `registration` setting allows it, a client may open a
connection and send REGISTER instead of LOGIN. With "open" the account can
log in at once; with "approval" it is marked as waiting, shows up that way
in ACCT_LIST, and becomes usable when an administrator saves it with
ACCT_SET. An address may create three accounts an hour. With a valid INVITE
the account is ready at once, whatever the setting says.

## Profile pictures

A user with a picture has ICON 0xFFFF in their USER blob. Pictures are not
sent with the user list; a client asks for each one with AVATAR_GET when it
wants to draw it. Setting or removing a picture sends USER_CHANGE to
everyone, which is the cue to fetch it again. Choosing a built-in icon with
SET_NICK removes the picture. The server keeps pictures only while the user
is connected.

## File transfers

A FILE_DOWNLOAD or FILE_UPLOAD reply contains a single-use TOKEN valid for 60
seconds. The client opens a **second** TLS connection (same pinned
fingerprint) and sends one XFER frame carrying the token. The server answers
with one OK or error frame, then:

* **Download:** the server sends `SIZE - OFFSET` raw bytes and closes.
* **Upload:** the client sends `SIZE - OFFSET` raw bytes; the server answers
  with one final OK or error frame.

Resume: for downloads the client passes the length it already has as OFFSET.
For uploads the server keeps partial data in a hidden `.name.part` file and
tells the client where to continue through OFFSET in the ticket reply.

## Over a WebSocket

With `web_port` set the server also answers HTTPS: `/` is the browser
client, and `/ws` a WebSocket (same origin only) whose binary messages carry
the protocol above as a plain stream of bytes, split anywhere. A file's
TOKEN is used in hex: `GET /get/TOKEN` downloads it, `POST /put/TOKEN`
uploads the remaining `SIZE - OFFSET` bytes as its body.

## Trackers

A tracker (`kodiakd tracker`, default port **10701**) uses the same TLS and
framing. Each connection carries one request and one reply.

* **TRK_REGISTER** from a server: NAME, TEXT (description), PORT, COUNT
  (users online), optional HOST (address to show; otherwise the address the
  tracker sees) and PASSWORD if the tracker requires one. Servers repeat it
  every two minutes; a listing expires after six. One address may hold four
  listings.
* **TRK_LIST** from a client: the reply holds one SERVER field per listing.
