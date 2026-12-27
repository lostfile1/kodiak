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
| 0x01 | LOGIN | VERSION, LOGIN, PASSWORD, NICK, ICON | VERSION, SERVER_NAME, MOTD, USER_ID, PERMS |
| 0x02 | SET_NICK | NICK, ICON | |
| 0x03 | USER_LIST | | USER (repeated) |
| 0x10 | CHAT_SEND | TEXT, EMOTE | |
| 0x11 | PM_SEND | USER_ID, TEXT | |
| 0x20 | FILE_LIST | PATH | ENTRY (repeated) |
| 0x21 | FILE_DOWNLOAD | PATH, OFFSET | TOKEN, SIZE, OFFSET |
| 0x22 | FILE_UPLOAD | PATH, SIZE | TOKEN, OFFSET |
| 0x23 | FILE_MKDIR | PATH | |
| 0x24 | FILE_DELETE | PATH | |
| 0x30 | NEWS_LIST | | POST (repeated) |
| 0x31 | NEWS_GET | NEWS_ID | NEWS_ID, AUTHOR, SUBJECT, TIME, BODY |
| 0x32 | NEWS_POST | PARENT_ID, SUBJECT, BODY | NEWS_ID |
| 0x33 | NEWS_DELETE | NEWS_ID | |
| 0x40 | KICK | USER_ID | |
| 0x41 | BROADCAST | TEXT | |
| 0x50 | XFER | TOKEN | (transfer connections only) |
| 0x7F | PING | | |

LOGIN must be the first frame on a connection. An empty LOGIN (or "guest")
joins as a guest if the server allows it.

## Events

| Type | Name | Fields |
|---|---|---|
| 0x101 | CHAT | USER_ID, NICK, TEXT, EMOTE, TIME |
| 0x102 | PM | USER_ID, NICK, TEXT, TIME |
| 0x103 | USER_JOIN | USER |
| 0x104 | USER_LEAVE | USER_ID |
| 0x105 | USER_CHANGE | USER |
| 0x106 | NEWS_POSTED | POST |
| 0x107 | BROADCAST | TEXT |
| 0x108 | KICKED | TEXT |
| 0x109 | NEWS_DELETED | NEWS_ID (repeated) |

## Fields

| Id | Name | Type |
|---|---|---|
| 1 | TEXT | UTF-8 |
| 2 | LOGIN | UTF-8 |
| 3 | PASSWORD | UTF-8 |
| 4 | NICK | UTF-8 |
| 5 | ICON | u16 (reserved for user icons) |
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
| 32 | delete files | | | |

Defaults: guest = 69 (chat, download, read news); user = 223; admin = 2047.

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
