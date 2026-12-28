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
| 0x01 | LOGIN | VERSION, LOGIN, PASSWORD, NICK, ICON, AVATAR (optional) | VERSION, SERVER_NAME, MOTD, USER_ID, PERMS, NICK (as granted; the server keeps nicknames unique) |
| 0x02 | SET_NICK | NICK, ICON | |
| 0x03 | USER_LIST | | USER (repeated) |
| 0x04 | SET_AVATAR | AVATAR (empty to remove) | |
| 0x05 | AVATAR_GET | USER_ID | USER_ID, AVATAR |
| 0x06 | REGISTER | LOGIN, PASSWORD | TEXT (first frame on a connection, instead of LOGIN) |
| 0x07 | PASSWD | PASSWORD (current), NEW_PASSWORD | |
| 0x10 | CHAT_SEND | TEXT, EMOTE, ROOM_ID (absent or 0 = main chat), NAME (optional: one of the server's sounds to play with it) | |
| 0x11 | PM_SEND | USER_ID, TEXT | |
| 0x12 | ROOM_LIST | | ROOM (repeated) |
| 0x13 | ROOM_CREATE | NAME, PASSWORD (optional: makes it private) | ROOM_ID |
| 0x14 | ROOM_JOIN | ROOM_ID, PASSWORD (private rooms) | ROOM_ID, NAME, TEXT (topic), USER_ID (repeated: the members), SUBJECT and PARENT_ID (title and player, when music is playing) |
| 0x15 | ROOM_LEAVE | ROOM_ID | |
| 0x16 | VOICE | ROOM_ID, AUDIO | none: voice frames are never answered |
| 0x17 | CHAT_HISTORY | ROOM_ID (0 = main chat) | ROOM_ID, LINE (repeated) |
| 0x18 | MAIL_SEND | LOGIN, TEXT | |
| 0x19 | MEMBER_LIST | | ACCOUNT (repeated; the number is 1 when online) |
| 0x1A | ROOM_TOPIC | ROOM_ID, TEXT | |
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
| 0x9B | USER_INFO | USER_ID | USER_ID, NICK, TEXT, TIME (connected since), COUNT (seconds since they last wrote), FLAGS, KIND (0 guest, 1 account); LOGIN and HOST for moderators |

LOGIN must be the first frame on a connection. An empty LOGIN (or "guest")
joins as a guest if the server allows it.

## Events

| Type | Name | Fields |
|---|---|---|
| 0x101 | CHAT | USER_ID, NICK, TEXT, EMOTE, TIME, ROOM_ID (room chat only), NAME (a sound to play, when the sender asked for one) |
| 0x102 | PM | USER_ID, NICK, TEXT, TIME |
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
ACCT_SET. An address may create three accounts an hour.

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

## Trackers

A tracker (`kodiakd tracker`, default port **10701**) uses the same TLS and
framing. Each connection carries one request and one reply.

* **TRK_REGISTER** from a server: NAME, TEXT (description), PORT, COUNT
  (users online), optional HOST (address to show; otherwise the address the
  tracker sees) and PASSWORD if the tracker requires one. Servers repeat it
  every two minutes; a listing expires after six. One address may hold four
  listings.
* **TRK_LIST** from a client: the reply holds one SERVER field per listing.
