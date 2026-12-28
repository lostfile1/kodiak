# Kodiak

A modern take on Haxial KDX for Window Maker: one small server your friends
connect to for **chat rooms with voice and music, private messages, file
sharing, a threaded news board, and your own emoji and sounds**. The client is written in WINGs (Window Maker's own
toolkit); there is also a dockapp, a terminal client, and a tracker for
finding servers.

"Kodiak" is a working name. It is a new program with a new protocol; it does
not talk to original KDX servers or clients.

![Kodiak running under Window Maker](doc/screenshot.png)

| Part | Folder | Written in |
|---|---|---|
| `kodiakd`, the server and tracker | `server/` | Rust (tokio, rustls) |
| `kodiak`, the Window Maker client | `client/` | C, WINGs, libWMaker, OpenSSL, Opus, ALSA |
| `kodiak-cli`, the terminal client | `client/cli.c` | C, OpenSSL |
| `wmkodiak`, the dockapp | `dockapp/` | C, plain Xlib |
| Protocol specification | `doc/PROTOCOL.md` | |
| Tests | `tests/` | C, shell |

## Build

Debian or Ubuntu:

    sudo apt install build-essential pkg-config libwings-dev libwmaker-dev \
                     libx11-dev libxext-dev libssl-dev libopus-dev libasound2-dev
    # plus Rust (https://rustup.rs) for the server

    make            # client, terminal client, dockapp, then the server
    sudo make install

Each part also builds alone (`make server`, `make client`, `make dockapp`), so
a machine that only runs the server needs nothing from X. Without
`libopus-dev` and `libasound2-dev` the client still builds, just without
voice, music and sounds. Playing music into a room (not listening to it) also
needs `ffmpeg` installed, as do sounds added from anything but WAV files.

`make deb` builds two Debian packages in `packaging/out/`: `kodiak` (both
clients and the dockapp) and `kodiakd` (the server with a systemd unit).

## Run a server

    kodiakd user add yourname --admin     # asks for a password
    kodiakd                               # listens on port 10700

The first run creates `~/.kodiakd/` (or `--data DIR`, or `$KODIAK_DATA`) with
`config.toml`, the shared `files/` folder, the accounts, the news board and
the server's certificate. It prints a certificate fingerprint; give that to
your friends so they can check it the first time they connect
(`kodiakd fingerprint` prints it again).

From the Debian package the server runs as a service instead:

    sudo -u kodiak kodiakd --data /var/lib/kodiakd user add yourname --admin
    sudo systemctl enable --now kodiakd

### Settings (`config.toml`)

| Setting | Default | Meaning |
|---|---|---|
| `name`, `motd`, `description` | | what people see |
| `port`, `bind` | 10700, all addresses | where to listen |
| `allow_guest` | true | let people in without an account |
| `registration` | `"closed"` | `"open"`: anyone may create an account; `"approval"`: new accounts wait for an administrator |
| `allow_pictures`, `allow_voice`, `allow_music` | true | profile pictures, voice in rooms, music in rooms |
| `history_lines` | 100 | main-chat lines shown to people who join later |
| `max_upload_bytes` | 8 GB | largest single upload |
| `upload_quota_mb` | 0 (none) | megabytes each account may upload in total |
| `trackers`, `public_host`, `tracker_password` | | see Trackers |

Special folders go at the end of the file:

    [[folders]]
    path = "Uploads"
    mode = "dropbox"      # people can upload here but not see or fetch what is inside

    [[folders]]
    path = "Library"
    mode = "readonly"     # nobody but administrators can add or change anything

"Administrator" for files means an account that may delete files.

### Accounts, bans and the log

Once you have one administrator, the rest is done from the client's
**Administer** menu:

* **Accounts**: add and delete accounts, set passwords, tick what each one
  may do, and approve accounts that registered themselves.
* **Bans**: select someone in the user list and press Kick; the panel offers
  Disconnect or Ban. A ban covers their address and their account.
  Administrators are never caught by an address ban, so you cannot lock
  yourself out. The Bans window lifts them.
* **Server Log**: who joined and left, uploads, downloads, deletions, bans
  and account changes. It is also written to `server.log`.

The command line still works while the server is stopped: `kodiakd user list
| add NAME [--admin] [--perms N] | passwd NAME | perms NAME N | del NAME`.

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

* **Connect window**: bookmarks, "Find..." to ask a tracker which servers
  are up, and "Register" to create your own account where the server allows
  it.
* **Chat**: type and press Return. `/me waves` sends an action. Recent
  history is shown when you join. Double-click a name to send a private
  message.
* **Rooms**: "Rooms..." lists the rooms. Join one or make your own, open or
  with a password; each room opens in its own window and closing it leaves.
  `/topic text` sets the room's topic.
* **Voice**: tick **Talk** in a room to speak; a small mark shows who is
  talking. Nothing is sent while you are quiet. Sound uses ALSA's default
  device (which PipeWire and PulseAudio provide); set `KODIAK_AUDIO_IN` and
  `KODIAK_AUDIO_OUT` to choose others.
* **Music**: press **Music...** in a room, add files from your computer or
  the file selected in the Files tab, and everyone in the room hears them,
  one after another. Skip and Stop are there too, and so are `/play FILE`,
  `/skip` and `/stop` typed in the room. One person plays at a time. "Mute
  music on this computer" silences it for you alone. The room's title shows
  what is playing.
* **Emoji and Sounds** (in the menu): the server's own emoji, typed as
  `:name:` in any chat, and its short sounds, sent with `/sound name`.
  Administrators add them from any picture or sound file and remove them
  again. A new server starts with 19 sounds of its own: the six event
  sounds below, and `beep`, `ding`, `tada`, `buzzer`, `coin`, `powerup`,
  `laser`, `explosion`, `whoosh`, `sad`, `rimshot`, `knock` and `alarm`
  for `/sound`. The server works them out itself, so they are yours to
  keep, replace or remove; `kodiakd sounds` puts back any that are missing
  (also the way to get them on a server set up before 0.5.1). Sounds named `message`, `mention`, `join`, `leave`, `news` or
  `announce` play by themselves when those things happen; untick "Play
  sounds on this computer" for quiet.
* **Members** (Server menu): everyone with an account. Leave a message for
  someone who is away; they get it when they next log in.
* **Profile** (in the menu): your nickname, and either one of eleven little
  icons or your own picture (PNG, JPEG, GIF, WebP and more), shrunk to 32 by
  32 before it is sent.
* **Speech** (in the menu): have private messages, mentions of your name and
  arrivals read aloud by [Zack](https://github.com/lostfile1/zack), or by
  any command that speaks its last argument.
* **Files**: double-click folders to enter, files to download. Select a
  folder and press Download to fetch everything inside. "Upload..." takes a
  file or a whole folder. "Search..." finds files by name anywhere on the
  server; "Info..." shows size, date and a description you can edit.
  Transfers run two at a time and resume when restarted.
* **News**: threaded posts with replies.
* **Change Password** (Server menu).

Bookmarks, your nickname, the download folder and known server fingerprints
are kept the Window Maker way, in `~/GNUstep/Defaults/Kodiak`. Passwords are
never saved.

### In a terminal

    kodiak-cli my.server.example
    kodiak-cli -l yourname my.server.example

The same server from an SSH session: chat, rooms, private messages, files,
news and left messages. `/help` lists the commands. It has no sound and no
pictures; it says what is being played in a room, and shows emoji as their
`:name:`.

## Window Maker integration

* Native WINGs widgets, panels and file browser throughout.
* An **application icon** you can dock, redrawn live: grey lamp offline,
  green online, amber while transferring, and a red badge with the number of
  unread chat lines and private messages.
* A real **Window Maker application menu**.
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

* Everything, voice included, runs over TLS 1.3. Servers are self-signed;
  the clients remember each server's fingerprint and warn loudly if it ever
  changes.
* File paths from clients are confined to the shared folder: no `..`, no
  hidden names, no symlink escapes. The clients apply the same suspicion to
  names sent by a server.
* Uploaded and downloaded files never get an execute bit, and neither side
  ever opens, previews or runs a transferred file.
* Transfers need a random single-use ticket that expires after 60 seconds.
* Five wrong passwords for an account from one address lock that pairing
  out for a few minutes; a correct login clears the count.
* Nicknames are unique: nobody can appear under a name someone else is
  using, or under an account name that is not theirs.
* Text from the network is checked before it is drawn, printed or spoken.
* Emoji and sounds are raw pixels and raw samples of a fixed, small size:
  the server stores them without reading them and clients have nothing to
  parse. Music is decoded only on the computer of the person playing it, by
  ffmpeg, from a file they chose; listeners receive Opus frames.
* Passwords are stored as Argon2 hashes.
* The systemd unit runs the server as its own user with access to nothing
  but its data folder.

It has not had an outside security review. Treat it as something for you and
people you know, not as a hardened public service.

## Test

    make test

starts a scratch server and tracker on spare ports, runs about a hundred
end-to-end checks against them (logins, permissions, rooms, voice and music
relay, emoji and sounds,
transfers with resume, path escapes, folder rules, bans, registration, left
messages, the tracker), then throws thousands of random and malformed
requests at the server and checks that it is still answering.

## Not there yet

* Music and sounds, like voice, were tested with generated tones through
  ALSA test devices, not yet with real speakers and real albums. Music is
  sent at 96 kbit/s; there is no volume control beyond your mixer.
* Emoji are drawn at 16 pixels; text in the terminal client shows their
  names instead.
* Voice was tested with synthetic audio through ALSA test devices, not yet
  with real microphones and speakers on a busy server.
* Voice travels over the same connection as everything else, which is
  simple and private but adds delay on a poor link.
* Profile pictures are small and are not kept by the server between
  sessions; your client sends yours each time you log in.
* Permission changes reach a logged-in user the next time they connect.
* A tracker lists whatever servers announce themselves; it does not check
  that they are reachable.
* The client's source is one large file; it wants splitting up.
