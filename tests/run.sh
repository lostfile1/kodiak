#!/bin/sh
# Self-contained test: starts a scratch server and tracker on spare ports,
# runs the end-to-end test and the fuzz test against them, and cleans up.
set -e
cd "$(dirname "$0")/.."
KODIAKD=server/target/release/kodiakd
[ -x "$KODIAKD" ] || { echo "build the server first: make server"; exit 1; }
cc -O2 -Wall tests/ktest.c client/knet.c -o tests/ktest -lssl -lcrypto -lpthread
cc -O2 -Wall tests/ktest7.c client/knet.c client/crypt.c client/uvoice.c -o tests/ktest7 -lssl -lcrypto -lpthread
cc -O2 -Wall tests/ktest8.c client/knet.c -o tests/ktest8 -lssl -lcrypto -lpthread
cc -O2 -Wall tests/kgames.c client/games.c -o tests/kgames
cc -O2 -Wall tests/kfuzz.c client/knet.c -o tests/kfuzz -lssl -lcrypto -lpthread

SCRATCH=$(mktemp -d /tmp/kodiak-test.XXXXXX)
PW="test-$(od -An -N8 -tx1 /dev/urandom | tr -d ' \n')"
SRV=""
TRK=""
cleanup() {
    [ -n "$SRV" ] && kill "$SRV" 2>/dev/null
    [ -n "$TRK" ] && kill "$TRK" 2>/dev/null
    case "$SCRATCH" in /tmp/kodiak-test.*) rm -rf "$SCRATCH" ;; esac
}
trap cleanup EXIT

mkdir -p "$SCRATCH/trk" "$SCRATCH/srv/files/Drop" "$SCRATCH/srv/files/Locked"
"$KODIAKD" --data "$SCRATCH/trk" init >/dev/null
sed -i 's/^tracker_port = .*/tracker_port = 10791/' "$SCRATCH/trk/config.toml"
"$KODIAKD" --data "$SCRATCH/srv" init >/dev/null
KODIAK_PASSWORD="$PW" "$KODIAKD" --data "$SCRATCH/srv" user add admin --admin >/dev/null
{
    echo 'name = "Test Server"'
    echo 'port = 10790'
    echo 'bind = "127.0.0.1"'
    echo 'description = "scratch server for tests"'
    echo 'trackers = ["127.0.0.1:10791"]'
    echo 'registration = "open"'
    echo 'upload_quota_mb = 1'
    echo 'web_port = 10792'
    echo
    echo '[[folders]]'
    echo 'path = "Drop"'
    echo 'mode = "dropbox"'
    echo
    echo '[[folders]]'
    echo 'path = "Locked"'
    echo 'mode = "readonly"'
    echo
    echo '[[folders]]'
    echo 'path = "Old"'
    echo 'expire_days = 7'
} > "$SCRATCH/srv/config.toml"
mkdir -p "$SCRATCH/srv/files/Old"
echo new > "$SCRATCH/srv/files/Old/fresh.txt"
echo old > "$SCRATCH/srv/files/Old/stale.txt"
touch -d '30 days ago' "$SCRATCH/srv/files/Old/stale.txt"

"$KODIAKD" --data "$SCRATCH/trk" tracker >"$SCRATCH/trk.log" 2>&1 &
TRK=$!
sleep 0.5
"$KODIAKD" --data "$SCRATCH/srv" run >"$SCRATCH/srv.log" 2>&1 &
SRV=$!
sleep 2

STATUS=0
KTEST_FULL=1 KTEST_PASSWORD="$PW" ./tests/ktest 127.0.0.1 10790 10791 >"$SCRATCH/ktest.out" || STATUS=1
grep -E "^FAIL|PASSED|FAILED" "$SCRATCH/ktest.out" || true
KTEST_PASSWORD="$PW" ./tests/ktest7 127.0.0.1 10790 >"$SCRATCH/ktest7.out" || STATUS=1
grep -E "^FAIL|PASSED|FAILED|partner" "$SCRATCH/ktest7.out" || true
KTEST_PASSWORD="$PW" ./tests/ktest8 127.0.0.1 10790 >"$SCRATCH/ktest8.out" || STATUS=1
grep -E "^FAIL|PASSED|FAILED" "$SCRATCH/ktest8.out" || true
./tests/kgames >"$SCRATCH/kgames.out" || STATUS=1
grep -E "^FAIL|PASSED|FAILED" "$SCRATCH/kgames.out" || true
echo "      ($(cat "$SCRATCH/ktest.out" "$SCRATCH/ktest7.out" "$SCRATCH/ktest8.out" "$SCRATCH/kgames.out" | grep -c '^ok') checks passed)"
KTEST_PASSWORD="$PW" ./tests/kfuzz 127.0.0.1 10790 "${FUZZ_ROUNDS:-15000}" || STATUS=1

# the browser client's page, and who may open its connection
check() { if [ "$1" = 0 ]; then echo "ok    $2"; else echo "FAIL  $2"; STATUS=1; fi; }
if command -v curl >/dev/null; then
    web() { curl -sk --noproxy 127.0.0.1 --max-time 10 "$@"; }
    W=https://127.0.0.1:10792
    web "$W/app.js" | cmp -s - server/web/app.js; check $? "the browser client is served"
    web -D - -o /dev/null "$W/" | grep -qi "content-security-policy: default-src 'none'"; check $? "and may load nothing from elsewhere"
    [ "$(web -o /dev/null -w '%{http_code}' -H 'Origin: https://elsewhere.example' -H 'Sec-WebSocket-Key: eA==' "$W/ws")" = 403 ]; check $? "another site's page cannot use a visitor's browser to connect"
    [ "$(web -o /dev/null -w '%{http_code}' "$W/get/00112233445566778899aabbccddeeff")" = 410 ]; check $? "a made-up download ticket opens nothing"
    [ "$(web -o /dev/null -w '%{http_code}' --path-as-is "$W/../config.toml")" = 404 ]; check $? "nor does any other address"
fi
if grep -qi panic "$SCRATCH/srv.log"; then
    echo "FAIL  the server panicked:"
    grep -i -A5 panic "$SCRATCH/srv.log"
    STATUS=1
fi
if kill -0 "$SRV" 2>/dev/null; then
    echo "ok    server still running after everything"
else
    echo "FAIL  server died"
    STATUS=1
fi

# what has to survive a restart
kill "$SRV"; wait "$SRV" 2>/dev/null || true
"$KODIAKD" --data "$SCRATCH/srv" run >>"$SCRATCH/srv.log" 2>&1 &
SRV=$!
sleep 2
KTEST_PASSWORD="$PW" ./tests/ktest8 127.0.0.1 10790 again || STATUS=1
[ "$(find "$SCRATCH/srv/backups" -name 'kodiak-*.tar.gz' -perm 600 | wc -l)" = 1 ]; check $? "one daily backup, although it was started twice"

# backup and restore: everything comes back, and a damaged file changes nothing
kill "$SRV"; wait "$SRV" 2>/dev/null || true; SRV=""
"$KODIAKD" --data "$SCRATCH/srv" backup "$SCRATCH/b.tar.gz" --with-files >/dev/null && [ "$(stat -c %a "$SCRATCH/b.tar.gz")" = 600 ]
check $? "backup, readable only by its owner"
"$KODIAKD" --data "$SCRATCH/two" restore "$SCRATCH/b.tar.gz" >/dev/null && diff -r -x backups -x drops -x drops.json "$SCRATCH/srv" "$SCRATCH/two" >/dev/null
check $? "restored into an empty place it is the same server"
head -c 3000 "$SCRATCH/b.tar.gz" > "$SCRATCH/bad.tar.gz"
if "$KODIAKD" --data "$SCRATCH/two" restore "$SCRATCH/bad.tar.gz" >/dev/null 2>&1; then false; else diff -r -x backups -x drops -x drops.json "$SCRATCH/srv" "$SCRATCH/two" >/dev/null; fi
check $? "a damaged backup is refused and changes nothing"
exit $STATUS
