#!/bin/sh
# Builds two Debian packages from an already compiled tree:
#   kodiak   the Window Maker client, the terminal client and the dockapp
#   kodiakd  the server, with a systemd unit
# Run "make" first, then "make deb". The packages land in packaging/out/.
set -e
cd "$(dirname "$0")/.."
VERSION=$(sed -n 's/^version = "\(.*\)"/\1/p' server/Cargo.toml | head -1)
ARCH=$(dpkg --print-architecture)
OUT=packaging/out
for f in client/kodiak client/kodiak-cli dockapp/wmkodiak server/target/release/kodiakd; do
    [ -x "$f" ] || { echo "missing $f: run make first"; exit 1; }
done

# The packages a binary needs: the libraries it names itself (not the ones
# those pull in), looked up in the package database.
needs() {
    for bin in "$@"; do
        objdump -p "$bin" | awk '/NEEDED/{print $2}' | while read -r name; do
            lib=$(ldd "$bin" | awk -v n="$name" '$1 == n {print $3}')
            [ -n "$lib" ] || continue
            dpkg -S "$(readlink -f "$lib")" 2>/dev/null | grep -v diversion | head -1 | cut -d: -f1 | cut -d, -f1
        done
    done | grep . | sort -u | paste -sd, | sed 's/,/, /g'
}

rm -rf "$OUT"
mkdir -p "$OUT"

# ---- kodiak (client side)
P="$OUT/kodiak_${VERSION}_${ARCH}"
install -Dm755 client/kodiak "$P/usr/bin/kodiak"
install -Dm755 client/kodiak-cli "$P/usr/bin/kodiak-cli"
[ ! -x client/kodiak-dj ] || install -Dm755 client/kodiak-dj "$P/usr/bin/kodiak-dj"
install -Dm755 extras/kodiak-mqtt.sh "$P/usr/share/doc/kodiak/kodiak-mqtt.sh"
install -Dm644 extras/kodiak-dj.service "$P/usr/share/doc/kodiak/kodiak-dj.service"
install -Dm755 dockapp/wmkodiak "$P/usr/bin/wmkodiak"
install -Dm644 extras/kodiak.desktop "$P/usr/share/applications/kodiak.desktop"
install -Dm644 README.md "$P/usr/share/doc/kodiak/README.md"
install -Dm644 extras/window-maker-menu.txt "$P/usr/share/doc/kodiak/window-maker-menu.txt"
install -Dm644 LICENSE "$P/usr/share/doc/kodiak/copyright"
strip "$P/usr/bin/kodiak" "$P/usr/bin/kodiak-cli" "$P/usr/bin/wmkodiak"
[ ! -x "$P/usr/bin/kodiak-dj" ] || strip "$P/usr/bin/kodiak-dj"
mkdir -p "$P/DEBIAN"
{
    echo "Package: kodiak"
    echo "Version: $VERSION"
    echo "Architecture: $ARCH"
    echo "Maintainer: Kodiak authors <noreply@example.org>"
    echo "Section: net"
    echo "Priority: optional"
    echo "Depends: $(needs "$P/usr/bin/kodiak" "$P/usr/bin/kodiak-cli" "$P/usr/bin/wmkodiak")"
    echo "Recommends: wmaker"
    echo "Description: chat, files and news client for Window Maker"
    echo " Kodiak connects to Kodiak servers: chat rooms with voice, private"
    echo " messages, file sharing and a threaded news board. Includes a terminal"
    echo " client (kodiak-cli) and a dockapp (wmkodiak)."
} > "$P/DEBIAN/control"
dpkg-deb --root-owner-group --build "$P" >/dev/null

# ---- kodiakd (server)
P="$OUT/kodiakd_${VERSION}_${ARCH}"
install -Dm755 server/target/release/kodiakd "$P/usr/bin/kodiakd"
install -Dm644 extras/kodiakd.service "$P/lib/systemd/system/kodiakd.service"
install -Dm644 README.md "$P/usr/share/doc/kodiakd/README.md"
install -Dm644 doc/PROTOCOL.md "$P/usr/share/doc/kodiakd/PROTOCOL.md"
install -Dm644 LICENSE "$P/usr/share/doc/kodiakd/copyright"
mkdir -p "$P/DEBIAN"
{
    echo "Package: kodiakd"
    echo "Version: $VERSION"
    echo "Architecture: $ARCH"
    echo "Maintainer: Kodiak authors <noreply@example.org>"
    echo "Section: net"
    echo "Priority: optional"
    echo "Depends: $(needs "$P/usr/bin/kodiakd"), adduser"
    echo "Description: Kodiak server"
    echo " A small server for a group of friends: chat rooms with voice, private"
    echo " messages, file sharing and a threaded news board, over TLS."
} > "$P/DEBIAN/control"
cat > "$P/DEBIAN/postinst" <<'POST'
#!/bin/sh
set -e
if ! getent passwd kodiak >/dev/null; then
    adduser --system --group --home /var/lib/kodiakd --no-create-home kodiak
fi
mkdir -p /var/lib/kodiakd
chown kodiak:kodiak /var/lib/kodiakd
chmod 750 /var/lib/kodiakd
if [ -d /run/systemd/system ]; then
    systemctl daemon-reload || true
    if [ "$1" = configure ] && [ -n "$2" ]; then
        if systemctl is-enabled --quiet kodiakd; then systemctl restart kodiakd || true; fi       # an update: go on with the new version
    fi
fi
if [ "$1" = configure ] && [ -z "$2" ]; then
    echo
    echo "Kodiak server installed. Next:"
    echo "  sudo -u kodiak kodiakd --data /var/lib/kodiakd user add YOURNAME --admin"
    echo "  sudo systemctl enable --now kodiakd"
    echo "Settings are in /var/lib/kodiakd/config.toml (created on first start)."
fi
POST
cat > "$P/DEBIAN/prerm" <<'PRE'
#!/bin/sh
set -e
if [ "$1" = remove ] && [ -d /run/systemd/system ]; then
    systemctl stop kodiakd 2>/dev/null || true
fi
PRE
chmod 755 "$P/DEBIAN/postinst" "$P/DEBIAN/prerm"
dpkg-deb --root-owner-group --build "$P" >/dev/null

rm -rf "$OUT"/kodiak_*/ "$OUT"/kodiakd_*/
ls -1 "$OUT"
