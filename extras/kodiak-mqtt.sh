#!/bin/sh
# Bridge a Kodiak server's main chat to MQTT and back, using kodiak-cli --bot
# and the mosquitto command-line tools.
#
#   What people say in the main chat is published to  TOPIC/chat  as "nick: text"
#   (joins and leaves go to TOPIC/presence).
#   Whatever is published to  TOPIC/say  is said in the main chat by the bot.
#
# usage: kodiak-mqtt.sh KODIAK-HOST[:PORT] MQTT-HOST [TOPIC]
#
# Settings from the environment: BOT_NICK (default "mqtt"), BOT_LOGIN and
# KODIAK_PASSWORD to log in with an account instead of as a guest,
# KODIAK_ACCEPT=1 if the server wants its welcome text accepted,
# MQTT_PORT (default 1883).
set -eu
[ $# -ge 2 ] || { sed -n '2,14p' "$0"; exit 1; }
SERVER=$1
BROKER=$2
TOPIC=${3:-kodiak}
NICK=${BOT_NICK:-mqtt}
MPORT=${MQTT_PORT:-1883}
CLI=${KODIAK_CLI:-kodiak-cli}
command -v "$CLI" >/dev/null || { echo "kodiak-cli is not installed (or set KODIAK_CLI to where it is)"; exit 1; }
command -v mosquitto_sub >/dev/null || { echo "install the mosquitto command-line tools (mosquitto-clients)"; exit 1; }

DIR=$(mktemp -d)
trap 'kill 0 2>/dev/null; rm -rf "$DIR"' EXIT INT TERM
mkfifo "$DIR/say"

# MQTT -> chat. A line that begins with "/" would be a command to the bot
# (it could send files or private messages), so it is said as plain text.
mosquitto_sub -h "$BROKER" -p "$MPORT" -t "$TOPIC/say" | sed -u 's|^/| /|' > "$DIR/say" &

# chat -> MQTT
"$CLI" --bot -n "$NICK" ${BOT_LOGIN:+-l "$BOT_LOGIN"} "$SERVER" < "$DIR/say" | while IFS="$(printf '\t')" read -r kind a b c; do
    case $kind in
        chat)  [ "$a" = main ] && mosquitto_pub -h "$BROKER" -p "$MPORT" -t "$TOPIC/chat" -m "$b: $c" ;;
        emote) [ "$a" = main ] && mosquitto_pub -h "$BROKER" -p "$MPORT" -t "$TOPIC/chat" -m "* $b $c" ;;
        join)  mosquitto_pub -h "$BROKER" -p "$MPORT" -t "$TOPIC/presence" -m "$a joined" ;;
        leave) mosquitto_pub -h "$BROKER" -p "$MPORT" -t "$TOPIC/presence" -m "$a left" ;;
        lost|kicked|refused) echo "kodiak-mqtt: $kind $a" >&2; exit 1 ;;
    esac || true
done
