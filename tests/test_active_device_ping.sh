#!/bin/sh
# The anonymous active-device ping is removed from this build.
#
# Platform's libreecho-ping reads privacy_active_ping from the saved
# configuration before every attempt, so the web daemon must always save it
# as false: a configuration written by an older build is rewritten at start,
# nothing in the API can switch it back on, and neither the Privacy page nor
# setup offers or mentions it. The two stored-consent switches are unchanged.
set -eu
cd "$(dirname "$0")/.."
make -s build/libreecho-web >/dev/null
PORT=${LIBREECHO_PING_TEST_PORT:-18093}
URL="http://127.0.0.1:$PORT"
WORK=$(mktemp -d "${TMPDIR:-$PWD/build}/le-ping-XXXXXX")
pid=0
cleanup(){ [ "$pid" -gt 1 ] && kill "$pid" 2>/dev/null && wait "$pid" 2>/dev/null; rm -rf "$WORK"; }
trap cleanup EXIT INT TERM

start(){
    ./build/libreecho-web --backend mock --config "$WORK/config.json" \
        --web-root ./web --listen "127.0.0.1:$PORT" --seed 42 --dev-controls >"$WORK/server.log" 2>&1 &
    pid=$!
    i=0
    until curl -fsS "$URL/api/v1/config" >/dev/null 2>&1; do
        i=$((i + 1)); [ "$i" -lt 100 ] || { cat "$WORK/server.log"; exit 1; }; sleep 0.1
    done
}
stop(){ kill "$pid" 2>/dev/null; wait "$pid" 2>/dev/null || true; pid=0; }
ping_off(){ grep -Eq '"privacy_active_ping"[[:space:]]*:[[:space:]]*false' "$WORK/config.json"; }

# Setup saves the configuration with the ping off, and the privacy API no
# longer reports it.
start
CSRF="X-LibreEcho-CSRF: $(curl -fsS "$URL/api/v1/config" | jq -r '.data.csrf_token')"
code=$(curl -sS -o /dev/null -w '%{http_code}' -X POST "$URL/api/v1/setup" -H "$CSRF" -H 'Content-Type: application/json' \
    --data '{"hostname":"ping-echo","ssid":"Open","security":"open","password":"","volume":40,"wake_word":"LibreEcho","wake_sensitivity":60,"local_only":true,"diagnostic_telemetry":true,"crash_reports":"yes"}')
[ "$code" = 400 ]
curl -fsS -X POST "$URL/api/v1/setup" -H "$CSRF" -H 'Content-Type: application/json' \
    --data '{"hostname":"ping-echo","ssid":"Open","security":"open","password":"","volume":40,"wake_word":"LibreEcho","wake_sensitivity":60,"local_only":true,"diagnostic_telemetry":true,"crash_reports":true}' |
    jq -e '.ok and .data.completed' >/dev/null
curl -fsS "$URL/api/v1/privacy" | jq -e '
    (.data | has("active_device_ping") | not) and
    .data.diagnostic_telemetry == true and .data.crash_reports == true' >/dev/null
ping_off

# The old switch is ignored: it cannot turn the ping back on.
curl -fsS -X PUT "$URL/api/v1/privacy" -H "$CSRF" -H 'Content-Type: application/json' \
    --data '{"active_device_ping_enabled":true}' | jq -e '.data | has("active_device_ping") | not' >/dev/null
ping_off
curl -fsS "$URL/api/v1/config/export" | jq -e '.data.privacy_active_ping == false or .privacy_active_ping == false' >/dev/null
stop

# A configuration saved by an older build, with the ping on or with no key at
# all, is rewritten with it off as soon as the daemon starts.
sed -i 's/"privacy_active_ping"[[:space:]]*:[[:space:]]*false/"privacy_active_ping": true/' "$WORK/config.json"
grep -Eq '"privacy_active_ping"[[:space:]]*:[[:space:]]*true' "$WORK/config.json"
start; stop
ping_off
grep -v '"privacy_active_ping"' "$WORK/config.json" > "$WORK/config.tmp"
mv "$WORK/config.tmp" "$WORK/config.json"
! grep -q privacy_active_ping "$WORK/config.json"
start
ping_off
curl -fsS "$URL/api/v1/config" | jq -e '.data.setup_completed == true' >/dev/null
stop

# Neither setup nor the Privacy page mentions the ping any more; the two
# stored-consent switches still start ticked.
! grep -qi 'stats.libreecho.org\|active-device\|active_device_ping' web/setup.html web/js/setup.js web/js/privacy-ui.js web/js/app.js
grep -q '<input id="setup-telemetry" type="checkbox" checked>' web/setup.html
grep -q '<input id="setup-crash-reports" type="checkbox" checked>' web/setup.html
grep -q 'diagnostic_telemetry:true,crash_reports:true}}' web/js/setup.js
echo "active-device ping removed: ok"
