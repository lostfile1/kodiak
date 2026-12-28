#!/bin/sh
# Self-contained test: starts a scratch server and tracker on spare ports,
# runs the end-to-end test and the fuzz test against them, and cleans up.
set -e
cd "$(dirname "$0")/.."
KODIAKD=server/target/release/kodiakd
[ -x "$KODIAKD" ] || { echo "build the server first: make server"; exit 1; }
cc -O2 -Wall tests/ktest.c client/knet.c -o tests/ktest -lssl -lcrypto -lpthread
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
echo "      ($(grep -c '^ok' "$SCRATCH/ktest.out") checks passed)"
KTEST_PASSWORD="$PW" ./tests/kfuzz 127.0.0.1 10790 "${FUZZ_ROUNDS:-15000}" || STATUS=1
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
exit $STATUS
