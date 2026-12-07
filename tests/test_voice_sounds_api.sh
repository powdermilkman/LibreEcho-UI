#!/bin/sh
# Voice sounds of the Home Assistant satellite over HTTP: defaults, partial
# PUTs, validation, and that the keys survive an unrelated web save. Runs its
# own mock server with a private config so it never touches /data.
set -eu

PORT=${LIBREECHO_VOICE_SOUNDS_TEST_PORT:-18143}
URL="http://127.0.0.1:$PORT"
dir=$(mktemp -d)
cleanup() {
    [ -n "${pid:-}" ] && kill "$pid" 2>/dev/null || true
    [ -n "${pid:-}" ] && wait "$pid" 2>/dev/null || true
    rm -rf "$dir"
}
trap cleanup EXIT INT TERM

./build/libreecho-web --backend mock --config "$dir/config.json" \
    --web-root ./web --listen "127.0.0.1:$PORT" --seed 42 >"$dir/server.log" 2>&1 &
pid=$!
i=0
while ! curl -fsS "$URL/api/v1/status" >/dev/null 2>&1; do i=$((i+1)); [ "$i" -lt 50 ] || { cat "$dir/server.log"; exit 1; }; sleep 0.1; done
CSRF="X-LibreEcho-CSRF: $(curl -fsS "$URL/api/v1/config" | jq -r '.data.csrf_token')"
JSON='Content-Type: application/json'

expect() { # expect <code> <curl args...>
    want=$1; shift
    code=$(curl -sS -o "$dir/out" -w '%{http_code}' "$@")
    [ "$code" = "$want" ] || { echo "FAIL: $* returned $code, expected $want"; cat "$dir/out"; exit 1; }
}

curl -fsS "$URL/api/v1/voice-sounds" | jq -e '.ok and .data == {"enabled":true,"listen":true,"followup":true,"end":false,"error":true,"whisper":true,"followup_seconds":6,"whisper_volume":25}' >/dev/null
echo "  defaults: ok"

expect 200 -X PUT "$URL/api/v1/voice-sounds" -H "$CSRF" -H "$JSON" -d '{"end":true,"followup_seconds":9}'
jq -e '.data.end == true and .data.followup_seconds == 9 and .data.listen == true' "$dir/out" >/dev/null
jq -e '.voice_sound_end == true and .voice_followup_seconds == 9 and (has("voice_sound_listen") | not)' "$dir/config.json" >/dev/null
echo "  partial PUT writes only the named keys: ok"

expect 200 -X PUT "$URL/api/v1/voice-sounds" -H "$CSRF" -H "$JSON" -d '{"enabled":false}'
jq -e '.data.enabled == false and .data.end == true' "$dir/out" >/dev/null
echo "  master switch: ok"

expect 200 -X PUT "$URL/api/v1/voice-sounds" -H "$CSRF" -H "$JSON" -d '{"whisper":false,"whisper_volume":40}'
jq -e '.data.whisper == false and .data.whisper_volume == 40' "$dir/out" >/dev/null
jq -e '.voice_whisper_replies == false and .voice_whisper_volume == 40' "$dir/config.json" >/dev/null
echo "  whisper replies: ok"

for body in '{}' '{"listen":"yes"}' '{"listen":1}' '{"followup_seconds":1}' '{"followup_seconds":16}' '{"followup_seconds":"6"}' '{"whisper_volume":5}' '{"whisper_volume":101}' '{"whisper":"no"}' '[]'; do
    expect 400 -X PUT "$URL/api/v1/voice-sounds" -H "$CSRF" -H "$JSON" -d "$body"
done
expect 403 -X PUT "$URL/api/v1/voice-sounds" -H "$JSON" -d '{"end":false}'
expect 405 -X POST "$URL/api/v1/voice-sounds" -H "$CSRF" -H "$JSON" -d '{"end":false}'
echo "  invalid requests refused: ok"

# An unrelated settings save rebuilds the config file; the voice keys must survive it.
expect 200 -X PUT "$URL/api/v1/device" -H "$CSRF" -H "$JSON" -d '{"room":"Kitchen"}'
jq -e '.room == "Kitchen"' "$dir/config.json" >/dev/null
jq -e '.voice_sounds == false and .voice_sound_end == true and .voice_followup_seconds == 9 and .voice_whisper_replies == false and .voice_whisper_volume == 40' "$dir/config.json" >/dev/null
curl -fsS "$URL/api/v1/voice-sounds" | jq -e '.data.enabled == false and .data.followup_seconds == 9' >/dev/null
echo "  keys survive another save: ok"
echo "voice sounds API: PASS"
