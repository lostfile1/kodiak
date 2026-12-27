# Kodiak

A modern take on Haxial KDX for Window Maker: one small server your friends
connect to for **chat and chat rooms, private messages, file sharing and a
threaded news board**, with a client written in WINGs (Window Maker's own
toolkit), a dockapp, and a tracker for finding servers.

"Kodiak" is a working name. It is a new program with a new protocol; it does
not talk to original KDX servers or clients.

![Kodiak running under Window Maker](doc/screenshot.png)

| Part | Folder | Written in |
|---|---|---|
| `kodiakd`, the server | `server/` | Rust (tokio, rustls) |
| `kodiak`, the client | `client/` | C, WINGs, libWMaker, OpenSSL |
| `wmkodiak`, the dockapp | `dockapp/` | C, plain Xlib |
| Protocol specification | `doc/PROTOCOL.md` | |
| End-to-end test | `tests/ktest.c` | C |

## Build

Debian or Ubuntu:

    sudo apt install build-essential pkg-config libwings-dev libwmaker-dev \
                     libx11-dev libxext-dev libssl-dev
    # plus Rust (https://rustup.rs) for the server

    make            # builds all three
    sudo make install

Each part also builds alone (`make server`, `make client`, `make dockapp`), so
a machine that only runs the server needs nothing from X.

## Run a server

    kodiakd user add yourname --admin     # asks for a password
    kodiakd                               # listens on port 10700

The first run creates `~/.kodiakd/` (or `--data DIR`, or `$KODIAK_DATA`):

    config.toml     name, welcome message, port, guest access, limits
    files/          the shared folder
    accounts.json   accounts (passwords stored as Argon2 hashes)
    news.json       the news board
    cert.der        the server's identity

It prints a certificate fingerprint. Give that to your friends so they can
check it the first time they connect (`kodiakd fingerprint` prints it again).

Accounts: once you have one administrator, manage the rest from the client
(Server menu, Accounts...): add and delete accounts, set passwords, and tick
what each account may do. The command line still works while the server is
stopped: `kodiakd user list | add NAME [--admin] [--perms N] | passwd NAME |
perms NAME N | del NAME`. Guests (no login) can chat, join rooms, download and
read news; turn them off with `allow_guest = false`. `allow_pictures = false`
stops everyone from showing their own profile picture.

## Trackers

A tracker is a directory of servers, so people can find yours without being
told the address.

    kodiakd --data ~/.kodiak-tracker tracker      # listens on port 10701

To list a server on one, add to its `config.toml` and restart it:

    description = "Retro games and music"
    trackers = ["tracker.example.org"]
    public_host = "my.server.example"     # optional: the address to show

Servers announce themselves every two minutes and drop off the list six
minutes after they stop. A tracker can ask for a password
(`tracker_password`, on both sides). To pin a tracker's identity, write the
entry as `"host:port#FINGERPRINT"`.

## Use the client

    kodiak                      # opens the connect window
    kodiak my.server.example    # joins as a guest straight away
    kodiak -l yourname my.server.example

* **Chat**: type and press Return. `/me waves` sends an action. Double-click
  a name to send a private message.
* **Rooms**: "Rooms..." lists the rooms on the server. Join one or make your
  own; each room opens in its own window, and closing it leaves the room. A
  room disappears when the last person leaves.
* **Profile** (in the menu): your nickname, and either one of eleven little
  icons or your own picture (PNG, JPEG, GIF, WebP and more). The picture is
  cropped square and shrunk to 32 by 32 before it is sent; lists show it
  next to your name.
* **Find Servers** ("Find..." in the connect window): ask a tracker which
  servers are up and pick one.
* **Files**: double-click folders to enter, files to download. Select a
  folder and press Download to fetch it with everything inside. Downloads
  go to `~/Downloads` (change with "Download Folder..."), two at a time.
  Interrupted transfers resume when you start them again.
* **Accounts** (Server menu, administrators only): manage who can log in.
* **News**: threaded posts with replies.
* **Transfers**: progress, speed, cancel.

Bookmarks, your nickname, the download folder and known server fingerprints
are kept the Window Maker way, in `~/GNUstep/Defaults/Kodiak`. Passwords are
never saved.

## Window Maker integration

* Native WINGs widgets, panels and file browser throughout.
* An **application icon** you can dock, redrawn live: grey lamp offline,
  green online, amber while transferring, and a red badge with the number of
  unread chat lines and private messages.
* A real **Window Maker application menu** (Info, Server, View, Hide, Quit).
* Incoming private messages open as **miniwindows** with the urgency hint
  set, so they never take the keyboard away from what you are typing.
* **wmkodiak**, a 64x64 dockapp for the dock or clip: online lamp, users,
  unread messages, transfers and a progress bar. Double-click to bring Kodiak
  forward, or to start it. Kodiak starts it for you; it is a separate small
  program, so it also works on its own if you dock it. To stop Kodiak
  starting it, run `kodiak -D` or put `DockApp = NO;` in
  `~/GNUstep/Defaults/Kodiak`.
* `WM_COMMAND` and `WM_CLASS` are set, so docking and "start at login" work.

See `extras/window-maker-menu.txt` for root menu entries and docking tips.

## Security

* Everything runs over TLS 1.3. Servers are self-signed; the client remembers
  each server's fingerprint and warns loudly if it ever changes.
* File paths from clients are confined to the shared folder: no `..`, no
  hidden names, no symlink escapes. The client applies the same suspicion to
  names sent by a server.
* Uploaded and downloaded files never get an execute bit, and neither side
  ever opens, previews or runs a transferred file.
* Transfers need a random single-use ticket that expires after 60 seconds.
* Five wrong passwords for an account from one address lock that pairing
  out for a few minutes; a correct login clears the count.
* Nicknames are unique: nobody can appear under a name someone else is
  using, or under an account name that is not theirs.
* Text from the network is checked before it is drawn, and names from the
  network are never trusted as paths.
* Partial uploads nobody resumes are removed after a week.

It has not had an outside security review. Treat it as something for you and
people you know, not as a hardened public service.

## Test

With a server running locally and an `admin` account:

    KTEST_PASSWORD=... make test

runs 62 checks (run it with nobody else connected) covering
login, chat, rooms, private messages, permissions, upload, resumed download,
path escapes, forged tickets, news, account management and kicking. Give a
tracker port as a third argument to `tests/ktest` to check the tracker too.

`make fuzz` throws tens of thousands of random and malformed requests at a
server and checks that it is still answering afterwards. Point it at a
scratch server only: it logs in as `admin` and may create or delete things.

## Not there yet

* Profile pictures are small (32 by 32) and are not kept by the server
  between sessions; your client sends yours each time you log in.
* Rooms are open to everyone on the server (no private or password rooms).
* Permission changes reach a logged-in user the next time they connect.
* Users cannot change their own password; an administrator sets it.
* A tracker lists whatever servers announce themselves; it does not check
  that they are reachable.
