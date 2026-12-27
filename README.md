# Kodiak

A modern take on Haxial KDX for Window Maker: one small server your friends
connect to for **chat, private messages, file sharing and a threaded news
board**, with a client written in WINGs (Window Maker's own toolkit) and a
dockapp.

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

Accounts: `kodiakd user list | add NAME [--admin] [--perms N] | passwd NAME |
perms NAME N | del NAME`. Permission numbers are in `doc/PROTOCOL.md`. Guests
(no login) can chat, download and read news; turn them off with
`allow_guest = false`. Restart the server after changing accounts.

## Use the client

    kodiak                      # opens the connect window
    kodiak my.server.example    # joins as a guest straight away
    kodiak -l yourname my.server.example

* **Chat**: type and press Return. `/me waves` sends an action. Double-click
  a name to send a private message.
* **Files**: double-click folders to enter, files to download. Downloads go
  to `~/Downloads` (change with "Download Folder..."). Interrupted transfers
  resume when you start them again.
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
  forward, or to start it.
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
* Repeated failed logins from one address are locked out for a few minutes.

It has not had an outside security review. Treat it as something for you and
people you know, not as a hardened public service.

## Test

With a server running locally and an `admin` account:

    KTEST_PASSWORD=... make test

runs 39 checks (run it with nobody else connected) covering login, chat, private messages, permissions, upload,
resumed download, path escapes, forged tickets, news and kicking.

## Not there yet

Things KDX had that this first version does not: multiple chat rooms, user
icons, folder downloads, a tracker for finding servers, and editing accounts
from inside the client (use `kodiakd user` for now).
