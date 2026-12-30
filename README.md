# Kodiak

A modern take on Haxial KDX for Window Maker: one small server your friends
connect to for **chat rooms with voice and music, private messages, file
sharing, a threaded news board, a shared whiteboard, games, and your own
emoji and sounds**. The client is written in WINGs (Window Maker's own
toolkit); there is also a dockapp, a terminal client, a client that runs in
a browser (phones included), and a tracker for finding servers.

"Kodiak" is a working name. It is a new program with a new protocol; it does
not talk to original KDX servers or clients.

![Kodiak running under Window Maker](doc/screenshot.png)

| Part | Folder | Written in |
|---|---|---|
| `kodiakd`, the server and tracker | `server/` | Rust (tokio, rustls) |
| `kodiak`, the Window Maker client | `client/` | C, WINGs, libWMaker, OpenSSL, Opus, ALSA |
| `kodiak-cli`, the terminal client and bot | `client/cli.c` | C, OpenSSL |
| `kodiak-dj`, a radio for a room | `client/dj.c` | C, OpenSSL, Opus |
| `wmkodiak`, the dockapp | `dockapp/` | C, plain Xlib |
| the browser client, served by `kodiakd` | `server/web/` | HTML, CSS, JavaScript, no libraries |
| Protocol specification | `doc/PROTOCOL.md` | |
| Tests | `tests/` | C, shell |

## Install

Every push to GitHub is built and tested there, and ends in two Debian
packages: open the newest run under **Actions** and take `kodiak-packages`
from the bottom of the page (GitHub wants you logged in for that). Versions
that were given a tag have theirs on the **Releases** page, for anyone.

    sudo apt install ./kodiak_*.deb       # the clients and the dockapp
    sudo apt install ./kodiakd_*.deb      # the server

They are made on Ubuntu 24.04, for that and newer releases, on 64-bit PCs.

## Build

Debian or Ubuntu:

    sudo apt install build-essential pkg-config libwings-dev libwmaker-dev \
                     libx11-dev libxext-dev libssl-dev libopus-dev libasound2-dev \
                     libspeexdsp-dev
    # plus Rust (https://rustup.rs) for the server

    make            # client, terminal client, dockapp, then the server
    sudo make install

Each part also builds alone (`make server`, `make client`, `make dockapp`), so
a machine that only runs the server needs nothing from X. Without
`libopus-dev` and `libasound2-dev` the client still builds, just without
voice, music and sounds; without `libspeexdsp-dev` voice has no noise
suppression or echo cancellation. Playing music into a room (not listening to it) also
needs `ffmpeg` installed, as do sounds added from anything but WAV files and
the room radio.

`make deb` builds two Debian packages in `packaging/out/`: `kodiak` (both
clients and the dockapp) and `kodiakd` (the server with a systemd unit).
`git tag v0.8.0 && git push --tags` makes GitHub put the packages of that
version on the Releases page.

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
| `allow_pictures`, `allow_chat_pictures`, `allow_voice`, `allow_music` | true | profile pictures, pictures in chat, voice, music in rooms |
| `welcome` | empty | welcome text or rules, shown in a window when someone connects |
| `require_agreement` | false | nobody can do anything until they have accepted the welcome text |
| `download_kbps`, `upload_kbps` | 0 (none) | speed limit for each transfer, in kB/s |
| `history_lines` | 100 | main-chat lines shown to people who join later |
| `slow_seconds` | 0 (off) | in the main chat, each person may say one line in this many seconds |
| `blocked_words` | empty | words replaced by stars, separated by commas or spaces; `word*` also covers what begins with it |
| `udp_voice` | true | voice over UDP (the same port number as the server), with TCP as the fallback |
| `drop_mb` | 200 | largest file one person may send straight to another, in MB (0 = none) |
| `backup_keep` | 7 | how many daily backups to keep (0 = make none) |
| `web_port` | 0 (off) | serve the browser client on this port, over HTTPS |
| `web_cert`, `web_key` | empty | a certificate and key (PEM) for the browser client; without them it uses the server's own |
| `max_upload_bytes` | 8 GB | largest single upload |
| `upload_quota_mb` | 0 (none) | megabytes each account may upload in total |
| `trackers`, `public_host`, `tracker_password` | | see Trackers |

Special folders go at the end of the file, after every other setting:

    [[folders]]
    path = "Uploads"
    mode = "dropbox"      # people can upload here but not see or fetch what is inside

    [[folders]]
    path = "Library"
    mode = "readonly"     # nobody but administrators can add or change anything

    [[folders]]
    path = "Scratch"
    expire_days = 14      # files here are deleted two weeks after they arrived

"Administrator" for files means an account that may delete files.

### The browser client

    web_port = 10780

in `config.toml`, a restart, and `https://your.server:10780/` is a Kodiak
client for people without Window Maker: chat, rooms, private messages,
files, news, people, polls, pictures, emoji, sounds, the whiteboard and the
drawing game. It is made for phones too, and "Add to Home Screen" gives it
an icon.

Administrators get an **Administer** page there: accounts, invites,
settings, the log, bans and announcements, from wherever they are.

With the server's own certificate a browser shows a warning that visitors
have to accept once. For an address with no warning, get a certificate (from
Let's Encrypt, say) and point `web_cert` and `web_key` at it; the server
must be able to read both, and needs a restart when they are renewed.

It cannot do what needs a program of your own: voice, music, the games for
two, files sent to one person, key login, and **encrypted private
messages**. The page comes from the server,
so whoever runs the server could always read what is typed into it; the
page says so in every private conversation.

### Backup and restore

    kodiakd backup kodiak-backup.tar.gz                # accounts, settings, news, history, emoji, certificate
    kodiakd backup kodiak-backup.tar.gz --with-files   # and the shared files
    kodiakd restore kodiak-backup.tar.gz               # into --data DIR; what was there is kept beside it

The backup holds the server's private key and the password hashes, so it is
written readable by you alone. Keep it that way.

The server also makes one by itself every day, in the `backups` folder of
its data folder, and keeps the last seven (`backup_keep`). Those do not
include the shared files, and they are on the same disk: copy one somewhere
else now and then.

### Accounts, bans and the log

Once you have one administrator, the rest is done from the client's
**Administer** menu:

* **Accounts**: add and delete accounts, set passwords, tick what each one
  may do, and approve accounts that registered themselves.
* **Invites**: a code that lets someone make an account, also where
  registration is closed. Say for how many people and how many days, and
  send them the link (with the browser client on) or the code: Register in
  the connect window asks for it. Withdraw takes one back. While the server
  is stopped, `kodiakd invite [PEOPLE] [DAYS]` prints one.
* **Bans**: select someone in the user list and press Kick; the panel offers
  Disconnect or Ban. A ban covers their address and their account.
  Administrators are never caught by an address ban, so you cannot lock
  yourself out. The Bans window lifts them.
* **Server Log**: who joined and left, uploads, downloads, deletions, bans
  and account changes. It is also written to `server.log`.
* **Server Settings**: the settings above that make sense to change while
  the server runs (name, welcome text, registration, what is allowed,
  limits). Select one, change it, press Set; double-click a yes-or-no line
  to switch it. Changes apply at once and are written to `config.toml`
  (comments in that file are not kept). The address, port, trackers and
  folder rules are still set in the file.

Changes to what someone may do reach them at once, without a new login.

Giving someone a new password also removes their login keys, so a stolen
account is really theirs again.

**Keeping order.** Nobody but moderators can send more than 25 lines or
pictures in five seconds. Mute User in the Administer menu silences someone for as
many minutes as you like (they can still write to one person). Moderators
may delete anyone's message; people may change and delete their own. Slow
mode and blocked words are in Server Settings.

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
* **Several servers**: Another Server in the Server menu opens a second
  Kodiak beside the first, with its own windows and icon, connected
  wherever you like. The dockapp adds them all up.
* **Changing what you said**: press Up in an empty line, or type `/edit
  new text`; `/delete` takes your last line back, and `/reply text` answers
  the last thing said. F2 (Messages in the Chat menu) lists recent messages
  to do any of these to.
* **Keys**: Tab finishes a name or `:emoji:`; F2 to F6 and Ctrl+1 to 4 get
  around. Keyboard in the menu lists them.
* **Encrypted private messages**: the title of a message window says
  `[encrypted]` when only the two of you can read it, and `[not encrypted]`
  when the other side is a browser or an older version. More, Safety gives
  a number that is the same for both when nobody is in between: compare it
  once, by phone say. If someone's key changes, Kodiak warns and sends
  nothing until you type `/trust`.
* **Logging in with a key**: Server, Login Keys, type your password once and
  press Add This Computer; from then on tick "Use this computer's key" in
  the connect window. The key is in `~/.config/kodiak/identity`; anyone who
  can read that file can use it, so guard it like an SSH key.
* **Rooms**: "Rooms..." lists the rooms. Join one or make your own, open or
  with a password; each room opens in its own window and closing it leaves.
  Whoever makes a room runs it: **Manage** mutes people there, puts them out
  for ten minutes, sets slow mode or a new password, and hands the room
  over; `/topic text` sets the topic. Tick **Keep this room** there and it
  stays when everyone has left, and through restarts of the server, with
  its topic, its last 50 lines and its whiteboard (up to five rooms each).
* **Whiteboard**: Draw in a room opens a sheet everyone there can draw on.
* **Draw and guess**: Play in the whiteboard window. Everyone in the room
  draws in turn, 80 seconds each; only they are shown the word. The others
  type what they think it is in the room, and the sooner the more points.
* **Games**: More in a private message window offers chess, checkers,
  Battleship, Go (9 by 9 or 13 by 13) and Connect Four; the other person
  types `/accept`. Both programs check every move, and Battleship proves at
  the end that nobody moved a ship. Go counts the board as it stands when
  both have passed, so take dead stones off before you pass; White gets 6.5
  points for going second.
* **Voice**: tick **Talk** in a room to speak; a small mark shows who is
  talking. Nothing is sent while you are quiet. Steady noise is taken out
  and the echo of your speakers cancelled (both in Preferences). Sound uses ALSA's default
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
* **Soundboard** (Chat menu): the server's sounds as buttons, for the room
  you choose.
* **Members** (Server menu): everyone with an account. Write to any of them:
  if they are away, the message waits on the server until they are back,
  encrypted if they have used Kodiak there before. A conversation you had
  open goes on in the same window when they return. Only the computer they
  used last can open what was encrypted for them.
* **Send a file to one person**: drop it on their name, or More, Send File
  in a message window (`/file`). It is encrypted on your computer, waits on
  the server for up to two days, and is gone from there once they have
  fetched it (`/get`).
* **New since you were last here**: a line in the chat shows where you left
  off, in the main chat and in each room.
* **Notifications** (Chat menu, or `/notify name` in a room): for each room,
  whether everything calls for your attention, only lines with your name in
  them, or nothing.
* **Folder Copies** (in the menu): keeps a folder of the server up to date
  on your computer. Open the folder in the Files tab, choose Folder Copies,
  Add This Folder. It looks when you connect and every five minutes. It
  never deletes anything here; a file you changed yourself is renamed, not
  overwritten; and nothing you do there goes back to the server.
* **Connection** (Server menu): how quick the connection is, whether voice
  goes over UDP, and when and why you were last cut off.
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
* **Pictures and links in chat**: `/pic` (or Send Picture in the Chat
  menu, or dropping a picture file on a chat) shows a small picture, up to
  240 by 180, to everyone there; double-click it for a bigger view. Web
  addresses are underlined with a little arrow after them: double-click the
  arrow to open the page in your browser.
* **Calls**: tick **Call** in a private message window. When the other
  person ticks theirs too, you hear each other; until then they are only
  told you are calling.
* **Polls**: `/poll Lunch? | Pizza | Curry | Soup` in the main chat or a
  room, `/vote 2` to vote, `/endpoll` to close it; or Poll in the Chat menu
  for a window with the choices and counts.
* **Typing**: a window's title shows who is typing there.
* **Away**: Away in the Chat menu, or `/away`. Kodiak also marks you away
  by itself after ten minutes without a key or click in its windows, and
  back when you return.
* **User Info** and **Ignore User** (Chat menu, for the person selected in
  the list): when they connected, the line they wrote about themselves,
  and a way to hide everything they say, send and play from you.
* **Preferences** (in the menu): reconnect by itself, chat logs, the away
  timer, your "about me" line, how loud voice, music and sound effects are,
  push to talk and its key, the text size, and the colours: light, dark,
  or **like your Window Maker theme**, for all of Kodiak's windows.
* **Reconnecting**: when the connection drops, Kodiak tries again every
  so often and goes back into the rooms you were in. Disconnect in the
  Server menu stops it. Your password is kept in memory for this, never on
  disk.
* **Chat logs**: what is said is appended to plain text files, one per
  server and conversation, in `~/.local/share/kodiak/logs`. Search Chat
  Logs in the Chat menu looks through all of them. Untick "Keep chat logs"
  in Preferences if you would rather not have them.
* **Dropping files**: drop files or folders from a file manager on the
  file list to upload them into the folder being shown, on a chat to show a
  picture there, or on someone's name to send it to them.

Bookmarks, your nickname, the download folder and known server fingerprints
are kept the Window Maker way, in `~/GNUstep/Defaults/Kodiak`. Passwords are
never saved.

### In a terminal

    kodiak-cli my.server.example
    kodiak-cli -l yourname my.server.example

The same server from an SSH session: chat, rooms, private messages
(encrypted, with the same key as the window client; `/mail ACCOUNT` for
someone who is away), files, news, polls and invites. `/help` lists the commands; `/addkey` once, then `kodiak-cli
-k`, logs in without the password. It has no sound
and no pictures; it says what is being played in a room, and shows emoji as
their `:name:`.

### Bots and scripts

`kodiak-cli --bot` turns the terminal client into something a program can
drive. Everything that happens is printed one event to a line, with tabs
between the fields, and every line read from standard input is said in
chat (or run, if it is a `/command`):

    chat   main   Ana   anyone seen the new build?
    pm     Ana    are you a robot
    join   Ben
    poll   open   Ana   Lunch?   Pizza=2   Curry=1

The kinds are `connected`, `chat` and `emote` (then `main` or `room`, who,
text), `edit`, `delete`, `muted`, `putout`, `pm` (who, text, and
`encrypted`, `plain` or `key-changed`), `mail`, `join`, `leave`, `nick`, `roomjoin`, `roomleave`,
`topic`, `music`, `picture`, `poll`, `news`, `announce`, `kicked` and
`lost`. The bot's own lines are not echoed back to it. The password comes
from `$KODIAK_PASSWORD`; set `KODIAK_ACCEPT=1` for a server that wants its
welcome text accepted. A whole bot can be a few lines of shell:

    mkfifo say
    kodiak-cli --bot -n Echo my.server.example < say | while IFS="$(printf '\t')" read -r kind where who text; do
        [ "$kind" = chat ] && [ "$text" = "!ping" ] && echo "pong, $who"
    done > say

`extras/kodiak-mqtt.sh` is a ready-made one: it publishes the main chat to
an MQTT topic and says in chat whatever is published to another, using the
mosquitto command-line tools.

### A radio for a room

    KODIAK_PASSWORD=... kodiak-dj -l radio -r Lounge --shuffle my.server.example ~/Music

`kodiak-dj` logs in, makes (or joins) the room and plays the music files of
a folder into it, one after another, for as long as it runs. It needs no
screen and no sound card, only `ffmpeg`. While nobody else is in the room
it is silent and idle. Anyone in the room can say `!skip`, `!songs` to see
what there is (`!songs beach` to look for something) and `!request some
words of its name` to have a song played next, up to three waiting each.
While a song plays, a poll in the room offers four that could follow, and
the one with the most votes does; what was asked for goes first.
`--no-vote` leaves that out.
Give it an
account that may create rooms (guests usually may not).
`extras/kodiak-dj.service` runs it under systemd.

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

* Everything runs over TLS 1.3, except voice when it goes over UDP: that is
  sealed with ChaCha20-Poly1305 under a fresh key for each connection, given
  out over TLS. Servers are self-signed;
  the clients remember each server's fingerprint and warn loudly if it ever
  changes.
* Private messages between two programs that support it are sealed end to
  end (X25519 and ChaCha20-Poly1305): the server passes on what it cannot
  read. It still sees who writes to whom, when and how much. That holds for
  messages that wait for someone who is away too, unless they have never
  used encryption there (you are told). Files sent to one person are sealed
  the same way, with a key that travels inside such a message. Pictures and
  calls in private messages are **not** end-to-end encrypted, and neither is
  anything in rooms. Someone
  who recorded sealed messages and later steals the receiver's key file could
  read them.
* Key login signs a value that belongs to that one TLS connection, so a
  server cannot use your login to get into another server.
* The browser client loads nothing from anywhere else, puts text from other
  people on the page only as text, and refuses connections started by other
  sites' pages. Files are always handed over as downloads.
* File paths from clients are confined to the shared folder: no `..`, no
  hidden names, no symlink escapes. The clients apply the same suspicion to
  names sent by a server.
* An invite is 16 random letters and digits, good for as many accounts and
  days as you said. It gives an ordinary account, nothing more.
* Uploaded and downloaded files never get an execute bit, and neither side
  ever opens, previews or runs a transferred file.
* Transfers need a random single-use ticket that expires after 60 seconds.
* Five wrong passwords for an account from one address lock that pairing
  out for a few minutes; a correct login clears the count.
* Nicknames are unique: nobody can appear under a name someone else is
  using, or under an account name that is not theirs.
* Text from the network is checked before it is drawn, printed or spoken.
* A picture in chat travels as plain pixels of a checked size: only the
  sender's own file is ever decoded, on the sender's computer.
* A link is opened only when you double-click its arrow, and only
  `http`, `https` and `ftp` addresses are handed to the browser, as a
  single argument, never through a shell.
* Voice from one person is played only while your own Call switch for
  them is ticked.
* Chat logs and the password kept for reconnecting stay on your computer;
  the password only in memory.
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

starts a scratch server and tracker on spare ports, runs over 320
checks against them (logins, permissions, rooms, voice and music
relay, emoji and sounds, away and user info, typing, polls, pictures, the
welcome text, live settings, speed limits, file expiry,
transfers with resume, path escapes, folder rules, bans, registration, left
messages, the tracker, editing and deleting, mutes, room owners, the
whiteboard, keys and sealed messages, UDP voice, the rules of the games, the
browser client's page, backup and restore, invites, messages and files for
people who are away, permanent rooms across a restart, the drawing game), then throws thousands of random and malformed
requests at the server and checks that it is still answering.

The clients can be tested too, against a server that lies:
`tests/hostile.py` answers everything with nonsense, and
`tests/clientfuzz.c` is the window client with something pressing its
buttons at random. Both say at the top how they are used; run them in a
throwaway X display and home folder.

## Not there yet

* Music and sounds, like voice, were tested with generated tones through
  ALSA test devices, not yet with real speakers and real albums. Music is
  sent at 96 kbit/s.
* The colours and the text size take effect the next time Kodiak starts.
* Pictures in chat are small previews, not the file: share the file itself
  through Files. They are not kept in the chat history.
* The away timer watches Kodiak's own windows, not the whole desktop.
* The push-to-talk key is taken from the whole desktop while Talk or Call
  is ticked, so pick one you do not need elsewhere.
* An older client on a server that requires the welcome text to be
  accepted cannot do anything there; it needs 0.6.0 or later.
* Emoji are drawn at 16 pixels; text in the terminal client shows their
  names instead.
* What 0.8 added needs a 0.8 server, and Go and Connect Four a 0.8 client on
  both sides. On an older server Kodiak says that it does not know the
  request.
* Voice was tested with synthetic audio through ALSA test devices, not yet
  with real microphones and speakers on a busy server.
* Voice over UDP needs the server's UDP port open in its firewall; when it
  is not, voice goes over the normal connection, with more delay.
* Noise suppression and echo cancellation were measured on computed signals,
  not in a real room.
* The browser client was tested in Chrome, at desktop and phone sizes; not
  yet in Safari, Firefox or on a real phone.
* A whiteboard lasts as long as its room and is not saved.
* Profile pictures are small and are not kept by the server between
  sessions; your client sends yours each time you log in.
* A tracker lists whatever servers announce themselves; it does not check
  that they are reachable.
* The client's source is one large file with four included parts; it wants
  splitting up properly.
