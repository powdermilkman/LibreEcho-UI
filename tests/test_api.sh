#!/bin/sh
set -eu
URL=${LIBREECHO_TEST_URL:-http://127.0.0.1:18082}
CFG=${LIBREECHO_TEST_CONFIG:-./build/test-suite-config.json}
OS_VERSION=$(tr -d '\r\n' < VERSION)
CSRF="X-LibreEcho-CSRF: $(curl -fsS "$URL/api/v1/config" | jq -r '.data.csrf_token')"
expect(){ printf '%s' "$1" | grep -q "$2" || { echo "expected $2 in $1" >&2; exit 1; }; }
expect "$(curl -fsS "$URL/api/v1/status")" '"backend":"mock"'
curl -fsS "$URL/api/v1/status" | jq -e '.ok and (.data.light_lux | type == "number")' >/dev/null
code=$(curl -sS -o /tmp/le-light-post.out -w '%{http_code}' -X POST "$URL/api/v1/light" -H "$CSRF" -H 'Content-Type: application/json' --data '{}')
[ "$code" = 405 ]
code=$(curl -sS -o /tmp/le-light-head.out -w '%{http_code}' -I "$URL/api/v1/light")
[ "$code" = 405 ]
code=$(curl -sS -o /tmp/le-light-get.out -w '%{http_code}' "$URL/api/v1/light")
[ "$code" = 501 ]
# Do not disturb: GET reports the switch, PUT persists it (mock backend).
curl -fsS "$URL/api/v1/dnd" | jq -e '.ok and .data.enabled == false' >/dev/null
code=$(curl -sS -o /tmp/le-dnd-post.out -w '%{http_code}' -X POST "$URL/api/v1/dnd" -H "$CSRF" -H 'Content-Type: application/json' --data '{}')
[ "$code" = 405 ]
code=$(curl -sS -o /tmp/le-dnd-csrf.out -w '%{http_code}' -X PUT "$URL/api/v1/dnd" -H 'Content-Type: application/json' --data '{"enabled":true}')
[ "$code" = 403 ]
code=$(curl -sS -o /tmp/le-dnd-invalid.out -w '%{http_code}' -X PUT "$URL/api/v1/dnd" -H "$CSRF" -H 'Content-Type: application/json' --data '{"enabled":"true"}')
[ "$code" = 400 ]
curl -fsS -X PUT "$URL/api/v1/dnd" -H "$CSRF" -H 'Content-Type: application/json' --data '{"enabled":true}' | jq -e '.ok and .data.enabled == true' >/dev/null
curl -fsS "$URL/api/v1/dnd" | jq -e '.ok and .data.enabled == true' >/dev/null
curl -fsS -X PUT "$URL/api/v1/dnd" -H "$CSRF" -H 'Content-Type: application/json' --data '{"enabled":false}' | jq -e '.ok and .data.enabled == false' >/dev/null
# One mode: defaults, partial updates, validation and the schedule (src/dnd.h).
curl -fsS "$URL/api/v1/dnd" | jq -e '.data.schedule == false and .data.start_minute == 1320 and .data.end_minute == 420 and .data.ring == "dim" and .data.pulse == false and .data.quiet_brightness == 12 and .data.indicator == true and .data.announcements == false' >/dev/null
curl -fsS -X PUT "$URL/api/v1/dnd" -H "$CSRF" -H 'Content-Type: application/json' --data '{"ring":"night_light","pulse":true,"quiet_brightness":5,"indicator":false,"announcements":true}' | jq -e '.data.ring == "night_light" and .data.pulse and .data.quiet_brightness == 5 and .data.indicator == false and .data.announcements and .data.enabled == false' >/dev/null
for bad in '{"ring":"bright"}' '{"quiet_brightness":101}' '{"start_minute":1440}' '{"end_minute":-1}' '{"schedule":1}' '{"volume":3}' '{}' '[]'; do
  code=$(curl -sS -o /tmp/le-dnd-bad.out -w '%{http_code}' -X PUT "$URL/api/v1/dnd" -H "$CSRF" -H 'Content-Type: application/json' --data "$bad")
  [ "$code" = 400 ] || { echo "dnd accepted $bad ($code)"; exit 1; }
done
# A whole-day window: the schedule turns the mode on by itself, and switching off holds until the window ends.
curl -fsS -X PUT "$URL/api/v1/dnd" -H "$CSRF" -H 'Content-Type: application/json' --data '{"schedule":true,"start_minute":0,"end_minute":1439}' | jq -e '.data.schedule and .data.enabled and .data.until > 0' >/dev/null
curl -fsS -X PUT "$URL/api/v1/dnd" -H "$CSRF" -H 'Content-Type: application/json' --data '{"enabled":false}' | jq -e '.data.enabled == false and .data.until > now' >/dev/null
curl -fsS -X PUT "$URL/api/v1/dnd" -H "$CSRF" -H 'Content-Type: application/json' --data '{"schedule":false,"ring":"dim","pulse":false,"quiet_brightness":12,"indicator":true,"announcements":false,"start_minute":1320,"end_minute":420}' | jq -e '.data.enabled == false' >/dev/null
# Night mode and the sleep light are part of do not disturb now.
for route in led/night led/sleep; do
  code=$(curl -sS -o /tmp/le-dnd-old.out -w '%{http_code}' -X PUT "$URL/api/v1/$route" -H "$CSRF" -H 'Content-Type: application/json' --data '{"enabled":true,"start_minute":0,"end_minute":1,"mode":"solid"}')
  [ "$code" = 404 ] || { echo "$route still answers ($code)"; exit 1; }
done
curl -fsS "$URL/api/v1/network" | jq -e '.ok and .data.connectivity == "healthy" and .data.recovery_stage == "none" and .data.gateway_reachable == true and .data.liveness_failures == 0' >/dev/null
expect "$(curl -fsS "$URL/api/v1/device")" "\"os_version\":\"LibreEcho OS $OS_VERSION\""
curl -fsS "$URL/api/v1/config" | jq -e --arg version "LibreEcho OS $OS_VERSION" '.ok and .data.os_version == $version' >/dev/null
expect "$(curl -fsS "$URL/api/v1")" '"swagger":"/swagger.html"'
# The on-device assistant and GPT-Live are not part of this build.
for removed in assistant assistant/history assistant/latency live; do
    code=$(curl -sS -o /tmp/le-removed.out -w '%{http_code}' "$URL/api/v1/$removed")
    [ "$code" = 404 ]
done
code=$(curl -sS -o /tmp/le-usb-nul.out -w '%{http_code}' "$URL/api/v1/storage/usb?path=Music%00/Other")
[ "$code" = 400 ]
# Owner-staged wake models: listing, the selection and chunk rejections, and a
# staged folder that fails the check is refused and cleaned up. The test
# server keeps its configuration in ./build, so models live in ./build/wakeword-models.
curl -fsS "$URL/api/v1/wake-word/models" | jq -e '.ok and .data.stock.name == "alexa" and .data.stock.wake_word == "Alexa" and (.data.models | type == "array")' >/dev/null
code=$(curl -sS -o /tmp/le-wake-model-csrf.out -w '%{http_code}' -X PUT "$URL/api/v1/wake-word/model" -H 'Content-Type: application/json' --data '{"model":"alexa"}')
[ "$code" = 403 ]
code=$(curl -sS -o /tmp/le-wake-model-missing.out -w '%{http_code}' -X PUT "$URL/api/v1/wake-word/model" -H "$CSRF" -H 'Content-Type: application/json' --data '{"model":"no-such-word"}')
[ "$code" = 404 ]
code=$(curl -sS -o /tmp/le-wake-model-traversal.out -w '%{http_code}' -X PUT "$URL/api/v1/wake-word/model" -H "$CSRF" -H 'Content-Type: application/json' --data '{"model":"../etc"}')
[ "$code" = 400 ]
code=$(curl -sS -o /tmp/le-wake-model-nofield.out -w '%{http_code}' -X PUT "$URL/api/v1/wake-word/model" -H "$CSRF" -H 'Content-Type: application/json' --data '{}')
[ "$code" = 400 ]
code=$(curl -sS -o /tmp/le-wake-model-stock.out -w '%{http_code}' -X PUT "$URL/api/v1/wake-word/model" -H "$CSRF" -H 'Content-Type: application/json' --data '{"model":"alexa"}')
[ "$code" = 200 ]
code=$(curl -sS -o /tmp/le-wake-chunk-name.out -w '%{http_code}' -X POST "$URL/api/v1/wake-word/models/bad%20name/files/bad%20name.tflite" -H "$CSRF" -H 'Content-Type: application/json' --data '{"offset":0,"data":"AAAA"}')
[ "$code" = 400 ]
code=$(curl -sS -o /tmp/le-wake-chunk-file.out -w '%{http_code}' -X POST "$URL/api/v1/wake-word/models/test-word/files/other.bin" -H "$CSRF" -H 'Content-Type: application/json' --data '{"offset":0,"data":"AAAA"}')
[ "$code" = 400 ]
code=$(curl -sS -o /tmp/le-wake-chunk-b64.out -w '%{http_code}' -X POST "$URL/api/v1/wake-word/models/test-word/files/test-word.tflite" -H "$CSRF" -H 'Content-Type: application/json' --data '{"offset":0,"data":"a!b"}')
[ "$code" = 400 ]
code=$(curl -sS -o /tmp/le-wake-chunk.out -w '%{http_code}' -X POST "$URL/api/v1/wake-word/models/test-word/files/test-word.json" -H "$CSRF" -H 'Content-Type: application/json' --data '{"offset":0,"data":"AAAA"}')
[ "$code" = 200 ]
code=$(curl -sS -o /tmp/le-wake-commit.out -w '%{http_code}' -X POST "$URL/api/v1/wake-word/models/test-word/commit" -H "$CSRF" -H 'Content-Type: application/json' --data '{}')
[ "$code" = 422 ]
grep -q 'Model rejected' /tmp/le-wake-commit.out
code=$(curl -sS -o /tmp/le-wake-delete.out -w '%{http_code}' -X DELETE "$URL/api/v1/wake-word/models/test-word" -H "$CSRF")
[ "$code" = 404 ]
expect "$(curl -fsS "$URL/api/v1/setup")" '"completed":false'
expect "$(curl -fsS "$URL/")" 'First-boot setup'
code=$(curl -sS -o /tmp/le-bad-setup.out -w '%{http_code}' -X POST "$URL/api/v1/setup" -H "$CSRF" -H 'Content-Type: application/json' --data '{"hostname":"bad host"}')
[ "$code" = 400 ]
setup='{"hostname":"kitchen-echo","ssid":"LibreNet-IoT","security":"wpa2","password":"top-secret","volume":52,"wake_word":"LibreEcho","wake_sensitivity":72,"local_only":true,"diagnostic_telemetry":false}'
expect "$(curl -fsS -X POST "$URL/api/v1/setup" -H "$CSRF" -H 'Content-Type: application/json' --data "$setup")" '"completed":true'
expect "$(curl -fsS "$URL/api/v1/config")" '"setup_completed":true'
expect "$(curl -fsS "$URL/")" 'LibreEcho Control Centre'
code=$(curl -sS -o /tmp/le-repeat-setup.out -w '%{http_code}' -X POST "$URL/api/v1/setup" -H "$CSRF" -H 'Content-Type: application/json' --data "$setup")
[ "$code" = 409 ]
code=$(curl -sS -o /tmp/le-invalid-wifi-security.out -w '%{http_code}' \
    -X POST "$URL/api/v1/network/wifi/connect" -H "$CSRF" \
    -H 'Content-Type: application/json' \
    --data '{"ssid":"LibreNet-IoT","password":"top-secret","security":"none"}')
[ "$code" = 400 ]
code=$(curl -sS -o /tmp/le-malformed-wifi-security.out -w '%{http_code}' \
    -X POST "$URL/api/v1/network/wifi/connect" -H "$CSRF" \
    -H 'Content-Type: application/json' \
    --data '{"ssid":"LibreNet-IoT","password":"top-secret","security":"open\\nrest"}')
[ "$code" = 400 ]
code=$(curl -sS -o /tmp/le-malformed-features.out -w '%{http_code}' \
    -X PUT "$URL/api/v1/system/features" -H "$CSRF" \
    -H 'Content-Type: application/json' \
    --data '{"https":"false","simulation":true}')
[ "$code" = 400 ]
curl -fsS "$URL/api/v1/system/features" | jq -e '.ok and .data.simulation == false' >/dev/null
code=$(curl -sS -o /tmp/le-malformed-usb-feature.out -w '%{http_code}' \
    -X PUT "$URL/api/v1/system/features" -H "$CSRF" \
    -H 'Content-Type: application/json' \
    --data '{"usb_host":"false","simulation":true}')
[ "$code" = 400 ]
curl -fsS "$URL/api/v1/system/features" | jq -e '.ok and .data.simulation == false' >/dev/null
code=$(curl -sS -o /tmp/le-malformed-mac-type.out -w '%{http_code}' \
    -X PUT "$URL/api/v1/network" -H "$CSRF" \
    -H 'Content-Type: application/json' \
    --data '{"ssh":false,"wifi_mac":123}')
[ "$code" = 400 ]
curl -fsS "$URL/api/v1/network" | jq -e '.ok and .data.ssh == true' >/dev/null
mac64=$(python3 -c 'print("a" * 64)')
code=$(curl -sS -o /tmp/le-malformed-mac-length.out -w '%{http_code}' \
    -X PUT "$URL/api/v1/network" -H "$CSRF" \
    -H 'Content-Type: application/json' \
    --data "{\"wifi_mac\":\"$mac64\"}")
[ "$code" = 400 ]
code=$(curl -sS -o /tmp/le-malformed-radio-enabled.out -w '%{http_code}' \
    -X PUT "$URL/api/v1/integrations/radio" -H "$CSRF" \
    -H 'Content-Type: application/json' \
    --data '{"station_count":1,"station_0_word":"test","station_0_name":"Test","station_0_url":"https://example.com/test","station_0_enabled":"yes"}')
[ "$code" = 400 ]
code=$(curl -sS -o /tmp/le-malformed-radio-name.out -w '%{http_code}' \
    -X PUT "$URL/api/v1/integrations/radio" -H "$CSRF" \
    -H 'Content-Type: application/json' \
    --data '{"station_count":1,"station_0_word":"test","station_0_name":123,"station_0_url":"http://example.com/test"}')
[ "$code" = 400 ]
curl -fsS "$URL/api/v1/integrations/radio" | jq -e '.ok and (.data.stations | length) == 0' >/dev/null
! grep -q 'top-secret' "$CFG"
curl -fsS "$URL/openapi.json" | grep -Eq '"openapi"[[:space:]]*:[[:space:]]*"3.0.3"'
features=$(curl -fsS "$URL/api/v1/system/features")
printf '%s' "$features" | jq -e '.ok and .data.acoustic_events == false and .data.acoustic_events_available == false' >/dev/null
for flag in simulation https acoustic_events usb_host; do
    code=$(curl -sS -o "/tmp/le-nested-$flag.out" -w '%{http_code}' \
        -X PUT "$URL/api/v1/system/features" -H "$CSRF" \
        -H 'Content-Type: application/json' --data "{\"wrapper\":{\"$flag\":true}}")
    [ "$code" = 400 ]
done
curl -fsS -X PUT "$URL/api/v1/system/features" -H "$CSRF" \
    -H 'Content-Type: application/json' \
    --data '{"simulation":false,"wrapper":{"https":true,"acoustic_events":true,"usb_host":true}}' |
    jq -e '.ok and .data.simulation == false and .data.https == false and .data.acoustic_events == false' >/dev/null
curl -fsS -X PUT "$URL/api/v1/system/features" -H "$CSRF" \
    -H 'Content-Type: application/json' --data '{"acoustic_events":true}' |
    jq -e '.ok and .data.acoustic_events == true and .data.acoustic_events_available == false' >/dev/null
curl -fsS -X PUT "$URL/api/v1/system/features" -H "$CSRF" \
    -H 'Content-Type: application/json' --data '{"simulation":false,"acoustic_events":false}' |
    jq -e '.ok and .data.simulation == false and .data.acoustic_events == false' >/dev/null
code=$(curl -sS -o /tmp/le-invalid-acoustic-mixed.out -w '%{http_code}' \
    -X PUT "$URL/api/v1/system/features" -H "$CSRF" \
    -H 'Content-Type: application/json' --data '{"simulation":true,"acoustic_events":"enabled"}')
[ "$code" = 400 ]
curl -fsS -X PUT "$URL/api/v1/system/features" -H "$CSRF" \
    -H 'Content-Type: application/json' --data '{"acoustic\u005fevents":true}' |
    jq -e '.ok and .data.acoustic_events == true and .data.acoustic_events_available == false' >/dev/null
curl -fsS -X PUT "$URL/api/v1/system/features" -H "$CSRF" \
    -H 'Content-Type: application/json' --data '{"acoustic_events":false}' >/dev/null
for payload in \
    '{"acoustic_events":true,"acoustic_events":"enabled"}' \
    '{"acoustic_events":true,"acoustic_events":false}' \
    '{"acoustic_events":true,"acoustic\u005fevents":"enabled"}'; do
    code=$(curl -sS -o /tmp/le-duplicate-acoustic.out -w '%{http_code}' \
        -X PUT "$URL/api/v1/system/features" -H "$CSRF" \
        -H 'Content-Type: application/json' --data "$payload")
    [ "$code" = "400" ]
done
curl -fsS "$URL/api/v1/system/features" |
    jq -e '.ok and .data.acoustic_events == false' >/dev/null
code=$(curl -sS -o /tmp/le-nested-acoustic.out -w '%{http_code}' \
    -X PUT "$URL/api/v1/system/features" -H "$CSRF" \
    -H 'Content-Type: application/json' --data '{"wrapper":{"acoustic_events":true}}')
[ "$code" = 400 ]
curl -fsS "$URL/api/v1/system/features" |
    jq -e '.ok and .data.simulation == false and .data.acoustic_events == false and .data.acoustic_events_available == false' >/dev/null
code=$(curl -sS -o /tmp/le-invalid-acoustic-usb-mixed.out -w '%{http_code}' \
    -X PUT "$URL/api/v1/system/features" -H "$CSRF" \
    -H 'Content-Type: application/json' --data '{"usb_host":false,"simulation":true,"acoustic_events":"enabled"}')
[ "$code" = 400 ]
curl -fsS "$URL/api/v1/system/features" |
    jq -e '.ok and .data.simulation == false and .data.acoustic_events == false' >/dev/null
expect "$(curl -fsS "$URL/swagger.html")" 'API reference · LibreEcho'
expect "$(curl -fsS "$URL/js/swagger.js")" 'executeOperation'
expect "$(curl -fsS "$URL/api/v1/device")" '"serial":"DEV-MOCK'
curl -fsS "$URL/api/v1/playback" | jq -e \
    '.ok and .data.state == "playing" and
     .data.source == "airplay2" and .data.buses.media == true and
     .data.metadata.available == true and
     .data.metadata.title == "Open Source Radio"' >/dev/null
# Music Assistant over Sendspin (mock): track, length, position, cover and the
# controls the server offers; next/previous/pause reach it, stop does not.
mock_playback(){ curl -fsS -X POST "$URL/api/v1/dev/mock" -H "$CSRF" -H 'Content-Type: application/json' --data "{\"action\":\"set-playback\",\"value\":\"$1\"}" >/dev/null; }
curl -fsS "$URL/api/v1/playback" | jq -e '.data.metadata.duration_ms == null and .data.metadata.position_ms == null and .data.metadata.artwork_url == null and .data.transport.next == false and .data.transport.previous == false' >/dev/null
mock_playback music-assistant
curl -fsS "$URL/api/v1/playback" | jq -e \
    '.ok and .data.state == "playing" and .data.source == "sendspin" and
     .data.metadata.title == "Wonderwall" and .data.metadata.artist == "Oasis" and
     .data.metadata.duration_ms == 258000 and .data.metadata.position_ms == 61000 and
     .data.metadata.artwork_url == "/api/v1/playback/artwork?v=1" and
     .data.transport.pause and (.data.transport.play | not) and (.data.transport.stop | not) and
     .data.transport.next and .data.transport.previous' >/dev/null
curl -fsS -X POST "$URL/api/v1/playback/transport" -H "$CSRF" -H 'Content-Type: application/json' --data '{"action":"next"}' |
    jq -e '.data.metadata.title == "Bitter Sweet Symphony" and .data.metadata.artwork_url == "/api/v1/playback/artwork?v=2"' >/dev/null
curl -fsS -X POST "$URL/api/v1/playback/transport" -H "$CSRF" -H 'Content-Type: application/json' --data '{"action":"previous"}' |
    jq -e '.data.metadata.title == "Wonderwall"' >/dev/null
code=$(curl -sS -o /tmp/le-ma-play.out -w '%{http_code}' -X POST "$URL/api/v1/playback/transport" -H "$CSRF" -H 'Content-Type: application/json' --data '{"action":"play"}')
[ "$code" = 409 ]
code=$(curl -sS -o /tmp/le-ma-stop.out -w '%{http_code}' -X POST "$URL/api/v1/playback/transport" -H "$CSRF" -H 'Content-Type: application/json' --data '{"action":"stop"}')
[ "$code" = 409 ]
code=$(curl -sS -o /tmp/le-ma-bad.out -w '%{http_code}' -X POST "$URL/api/v1/playback/transport" -H "$CSRF" -H 'Content-Type: application/json' --data '{"action":"shuffle"}')
[ "$code" = 400 ]
code=$(curl -sS -o /tmp/le-ma-csrf.out -w '%{http_code}' -X POST "$URL/api/v1/playback/transport" -H 'Content-Type: application/json' --data '{"action":"pause"}')
[ "$code" = 403 ]
curl -fsS -X POST "$URL/api/v1/playback/transport" -H "$CSRF" -H 'Content-Type: application/json' --data '{"action":"pause"}' |
    jq -e '.data.state == "paused" and .data.buses.media == false and .data.transport.play and (.data.transport.pause | not) and .data.metadata.title == "Wonderwall"' >/dev/null
curl -fsS -X POST "$URL/api/v1/playback/transport" -H "$CSRF" -H 'Content-Type: application/json' --data '{"action":"play"}' |
    jq -e '.data.state == "playing"' >/dev/null
# The cover: served as JPEG when one is on disk, a JSON 404 when not; GET/HEAD only.
if [ -n "${LIBREECHO_SENDSPIN_ARTWORK:-}" ] && [ -f "$LIBREECHO_SENDSPIN_ARTWORK" ]; then
  curl -fsS -D /tmp/le-art.h -o /tmp/le-art.jpg "$URL/api/v1/playback/artwork?v=1"
  grep -qi '^content-type: image/jpeg' /tmp/le-art.h
  cmp -s /tmp/le-art.jpg "$LIBREECHO_SENDSPIN_ARTWORK"
  code=$(curl -sS -o /dev/null -w '%{http_code}' "$URL/api/v1/playback/artwork")
  [ "$code" = 200 ]
fi
code=$(curl -sS -o /tmp/le-art-post.out -w '%{http_code}' -X POST "$URL/api/v1/playback/artwork" -H "$CSRF" -H 'Content-Type: application/json' --data '{}')
[ "$code" = 405 ]
code=$(curl -sS -o /tmp/le-art-other.out -w '%{http_code}' "$URL/api/v1/playback/artworks")
[ "$code" = 404 ]
mock_playback music-assistant-paused
curl -fsS "$URL/api/v1/playback" | jq -e '.data.state == "paused" and .data.transport.play' >/dev/null
mock_playback idle
curl -fsS "$URL/api/v1/playback" | jq -e '.data.state == "idle" and .data.source == null' >/dev/null
code=$(curl -sS -o /tmp/le-idle-next.out -w '%{http_code}' -X POST "$URL/api/v1/playback/transport" -H "$CSRF" -H 'Content-Type: application/json' --data '{"action":"next"}')
[ "$code" = 409 ]
mock_playback airplay
curl -fsS "$URL/api/v1/led" | jq -e \
    '.ok and (.data.visualizer_enabled == true) and
     (.data.visualizer_active == false) and
     (.data.visualizer_owner == "") and
     (.data.visualizer_mood == "idle") and
     (.data.visualizer_levels | length == 12) and
     (.data.pixels | length == 12) and
     all(.data.pixels[]; (.r >= 0 and .r <= 255) and
                         (.g >= 0 and .g <= 255) and
                         (.b >= 0 and .b <= 255))' >/dev/null
curl -fsS -X PUT "$URL/api/v1/led" -H "$CSRF" \
    -H 'Content-Type: application/json' \
    --data '{"visualizer_enabled":false}' |
    jq -e '.ok and .data.visualizer_enabled == false and
           .data.visualizer_active == false' >/dev/null
curl -fsS -X PUT "$URL/api/v1/led" -H "$CSRF" \
    -H 'Content-Type: application/json' \
    --data '{"visualizer_enabled":true}' |
    jq -e '.ok and .data.visualizer_enabled == true' >/dev/null
code=$(curl -sS -o /tmp/le-invalid-visualizer.out -w '%{http_code}' \
    -X PUT "$URL/api/v1/led" -H "$CSRF" \
    -H 'Content-Type: application/json' \
    --data '{"visualizer_enabled":"yes"}')
[ "$code" = 400 ]
# The ring follows the assistant's voice by default; the preference is a
# strict boolean on the same endpoint and leaves the other fields alone.
curl -fsS "$URL/api/v1/led" | jq -e '.ok and .data.speech_reactive == true and .data.speech_style == "glow"' >/dev/null
# The look is one of glow, bloom or drift; anything else is refused whole.
curl -fsS -X PUT "$URL/api/v1/led" -H "$CSRF" \
    -H 'Content-Type: application/json' \
    --data '{"speech_style":"bloom"}' |
    jq -e '.ok and .data.speech_style == "bloom" and .data.speech_reactive == true' >/dev/null
for bad in '{"speech_style":"sparkle"}' '{"speech_style":true}' '{"speech_style":"drift","speech_reactive":"yes"}'; do
    code=$(curl -sS -o /tmp/le-invalid-speech-style.out -w '%{http_code}' \
        -X PUT "$URL/api/v1/led" -H "$CSRF" \
        -H 'Content-Type: application/json' --data "$bad")
    [ "$code" = 400 ]
done
curl -fsS "$URL/api/v1/led" | jq -e '.ok and .data.speech_style == "bloom"' >/dev/null
curl -fsS -X PUT "$URL/api/v1/led" -H "$CSRF" \
    -H 'Content-Type: application/json' \
    --data '{"speech_style":"glow"}' |
    jq -e '.ok and .data.speech_style == "glow"' >/dev/null
curl -fsS -X PUT "$URL/api/v1/led" -H "$CSRF" \
    -H 'Content-Type: application/json' \
    --data '{"speech_reactive":false}' |
    jq -e '.ok and .data.speech_reactive == false and
           .data.visualizer_enabled == true' >/dev/null
curl -fsS -X PUT "$URL/api/v1/led" -H "$CSRF" \
    -H 'Content-Type: application/json' \
    --data '{"speech_reactive":true}' |
    jq -e '.ok and .data.speech_reactive == true' >/dev/null
code=$(curl -sS -o /tmp/le-invalid-speech.out -w '%{http_code}' \
    -X PUT "$URL/api/v1/led" -H "$CSRF" \
    -H 'Content-Type: application/json' \
    --data '{"speech_reactive":"yes"}')
[ "$code" = 400 ]
curl -fsS "$URL/api/v1/led" | jq -e '.ok and .data.speech_reactive == true' >/dev/null
# The music visualizer look: lively by default, or a calm album-coloured look;
# anything else is refused whole.
curl -fsS "$URL/api/v1/led" | jq -e '.ok and .data.music_style == "lively"' >/dev/null
curl -fsS -X PUT "$URL/api/v1/led" -H "$CSRF" \
    -H 'Content-Type: application/json' \
    --data '{"music_style":"tide"}' |
    jq -e '.ok and .data.music_style == "tide" and .data.visualizer_enabled == true' >/dev/null
for bad in '{"music_style":"sparkle"}' '{"music_style":1}' '{"music_style":"drift","speech_style":"sparkle"}'; do
    code=$(curl -sS -o /tmp/le-invalid-music-style.out -w '%{http_code}' \
        -X PUT "$URL/api/v1/led" -H "$CSRF" \
        -H 'Content-Type: application/json' --data "$bad")
    [ "$code" = 400 ]
done
curl -fsS "$URL/api/v1/led" | jq -e '.ok and .data.music_style == "tide"' >/dev/null
# Bands: a segment per album colour.
curl -fsS -X PUT "$URL/api/v1/led" -H "$CSRF" \
    -H 'Content-Type: application/json' \
    --data '{"music_style":"bands"}' |
    jq -e '.ok and .data.music_style == "bands"' >/dev/null
curl -fsS -X PUT "$URL/api/v1/led" -H "$CSRF" \
    -H 'Content-Type: application/json' \
    --data '{"music_style":"lively"}' |
    jq -e '.ok and .data.music_style == "lively"' >/dev/null
# Pointing the ring at the talker is on by default, a strict boolean, and an
# invalid value refuses the whole request (nothing else is applied).
curl -fsS "$URL/api/v1/led" | jq -e '.ok and .data.ring_aim == true' >/dev/null
curl -fsS -X PUT "$URL/api/v1/led" -H "$CSRF" \
    -H 'Content-Type: application/json' \
    --data '{"ring_aim":false}' |
    jq -e '.ok and .data.ring_aim == false and .data.speech_reactive == true and
           .data.speech_style == "glow"' >/dev/null
for bad in '{"ring_aim":"yes"}' '{"ring_aim":1}' '{"speech_style":"bloom","ring_aim":"on"}'; do
    code=$(curl -sS -o /tmp/le-invalid-ring-aim.out -w '%{http_code}' \
        -X PUT "$URL/api/v1/led" -H "$CSRF" \
        -H 'Content-Type: application/json' --data "$bad")
    [ "$code" = 400 ]
done
curl -fsS "$URL/api/v1/led" | jq -e '.ok and .data.ring_aim == false and .data.speech_style == "glow"' >/dev/null
curl -fsS -X PUT "$URL/api/v1/led" -H "$CSRF" \
    -H 'Content-Type: application/json' \
    --data '{"ring_aim":true}' |
    jq -e '.ok and .data.ring_aim == true' >/dev/null
# Auto ring brightness from the room light: off by default, a strict boolean.
curl -fsS "$URL/api/v1/led" | jq -e '.ok and .data.auto_brightness == false and .data.room_light.scale_percent == 100' >/dev/null
curl -fsS -X PUT "$URL/api/v1/led" -H "$CSRF" -H 'Content-Type: application/json' \
    --data '{"auto_brightness":true}' | jq -e '.ok and .data.auto_brightness == true and .data.ring_aim == true' >/dev/null
for bad in '{"auto_brightness":1}' '{"auto_brightness":"on","ring_aim":false}'; do
    code=$(curl -sS -o /tmp/le-invalid-auto.out -w '%{http_code}' -X PUT "$URL/api/v1/led" -H "$CSRF" \
        -H 'Content-Type: application/json' --data "$bad")
    [ "$code" = 400 ]
done
curl -fsS "$URL/api/v1/led" | jq -e '.data.auto_brightness == true and .data.ring_aim == true' >/dev/null
curl -fsS -X PUT "$URL/api/v1/led" -H "$CSRF" -H 'Content-Type: application/json' \
    --data '{"auto_brightness":false}' | jq -e '.data.auto_brightness == false' >/dev/null
curl -fsS -X PUT "$URL/api/v1/led/profile" -H "$CSRF" \
    -H 'Content-Type: application/json' \
    --data '{"name":"listening","r":72,"g":216,"b":118,"brightness":80}' | \
    jq -e '.ok and .data.profiles.listening != null' >/dev/null
code=$(curl -sS -o /tmp/le-invalid-led-profile.out -w '%{http_code}' \
    -X PUT "$URL/api/v1/led/profile" -H "$CSRF" \
    -H 'Content-Type: application/json' \
    --data '{"name":"unknown","r":72,"g":216,"b":118}')
[ "$code" = 400 ]
curl -fsS "$URL/api/v1/microphones/beams" | jq -e \
    '.ok and .data.running and .data.simulated and
     (.data.beams | length) == 12 and .data.beams[3].deg == 90 and
     .data.doa_deg >= 0 and .data.doa_deg < 360 and
     ([.data.beams[].power_db] | max) == .data.peak_db' >/dev/null
curl -fsS "$URL/api/v1/bluetooth" | jq -e \
    '.data.profile_state == "pairing-only" and
     (.data.profile_error | length) > 0 and
     (.data.profile_services.sdp == false) and
     (.data.profile_services.a2dp_sink == false) and
     (.data.profile_services.avrcp == false) and
     (.data.profile_services.rfcomm == false) and
     (.data.profile_services.bnep == false) and
     (.data.profile_services.hidp == false)' >/dev/null
curl -fsS -X PUT "$URL/api/v1/bluetooth" -H "$CSRF" -H 'Content-Type: application/json' --data '{"enabled":true}' | jq -e '.ok and .data.enabled == true' >/dev/null
curl -fsS -X PUT "$URL/api/v1/bluetooth" -H "$CSRF" -H 'Content-Type: application/json' --data '{"connectable":false}' | jq -e '.ok and .data.capabilities.connectable == false' >/dev/null
curl -fsS -X PUT "$URL/api/v1/bluetooth" -H "$CSRF" -H 'Content-Type: application/json' --data '{"discoverable":true}' | jq -e '.ok and .data.capabilities.discoverable == true' >/dev/null
curl -fsS -X POST "$URL/api/v1/bluetooth/scan" -H "$CSRF" -H 'Content-Type: application/json' --data '{}' | jq -e '.ok and .data.scanning == true' >/dev/null
# Starting a scan clears the previous results; the device is only discovered,
# and so only pairable, once the scan has ended on its own.
i=0
while curl -fsS "$URL/api/v1/bluetooth" | jq -e '.data.scanning == true' >/dev/null; do
    i=$((i+1)); [ "$i" -lt 30 ] || { echo 'bluetooth scan never finished' >&2; exit 1; }
    sleep 0.5
done
curl -fsS -X POST "$URL/api/v1/bluetooth/pair" -H "$CSRF" -H 'Content-Type: application/json' --data '{"address":"10:20:30:40:50:60","type":0,"io_capability":3}' | jq -e '.ok and (.data.known_devices | length) == 1' >/dev/null
curl -fsS -X POST "$URL/api/v1/bluetooth/unpair" -H "$CSRF" -H 'Content-Type: application/json' --data '{"address":"10:20:30:40:50:60","type":0}' | jq -e '.ok and (.data.known_devices | length) == 0' >/dev/null
curl -fsS "$URL/api/v1/network" | jq -e '.ok and (.data.connectivity == "unknown" or .data.connectivity == "healthy") and .data.recovery_stage == "none" and ((.data.gateway_reachable | type) == "boolean" or .data.gateway_reachable == null) and .data.liveness_failures == 0' >/dev/null
expect "$(curl -fsS "$URL/api/v1/network/wifi/scan")" 'LibreNet-5G'
# Home Assistant onboarding link: defaults to homeassistant.local, owner-editable,
# validated as a plain http(s) address, persisted, and never exposes the key outside HA mode.
curl -fsS "$URL/api/v1/home-assistant" | jq -e '.ok and .data.url == "http://homeassistant.local:8123" and .data.default_url == "http://homeassistant.local:8123" and .data.encryption_key == ""' >/dev/null
# The voice status document keeps its fixed home_assistant shape and never carries the key.
curl -fsS "$URL/api/v1/voice-pipeline" | jq -e '.data.home_assistant | has("encryption_key") | not' >/dev/null
code=$(curl -sS -o /tmp/le-ha-url-post.out -w '%{http_code}' -X POST "$URL/api/v1/home-assistant" -H "$CSRF" -H 'Content-Type: application/json' --data '{}')
[ "$code" = 405 ]
for body in '{"url":"javascript:alert(1)"}' '{"url":"http://ha\"><img>"}' '{"url":"ftp://ha.local"}' '{"url":"http://"}' '{"url":"http://ha local"}' '{"url":7}' '{}'; do
    code=$(curl -sS -o /tmp/le-ha-url-invalid.out -w '%{http_code}' -X PUT "$URL/api/v1/home-assistant" -H "$CSRF" -H 'Content-Type: application/json' --data "$body")
    [ "$code" = 400 ] || { echo "HA url accepted: $body" >&2; exit 1; }
done
code=$(curl -sS -o /tmp/le-ha-url-csrf.out -w '%{http_code}' -X PUT "$URL/api/v1/home-assistant" -H 'Content-Type: application/json' --data '{"url":"http://ha.example.test:8123"}')
[ "$code" = 403 ]
curl -fsS -X PUT "$URL/api/v1/home-assistant" -H "$CSRF" -H 'Content-Type: application/json' --data '{"url":"http://ha.example.test:8123"}' |
    jq -e '.ok and .data.url == "http://ha.example.test:8123"' >/dev/null
jq -e '.home_assistant_url == "http://ha.example.test:8123"' "$CFG" >/dev/null
# Home Assistant is the only voice pipeline: the mode is home-assistant or
# off, and the speech engines and listening tunables of the removed on-device
# assistant are gone from the document.
curl -fsS -X PUT "$URL/api/v1/voice-pipeline" -H "$CSRF" \
    -H 'Content-Type: application/json' --data '{"mode":"off"}' |
    jq -e '.ok and .data.mode == "off" and
     (.data | has("stt") | not) and (.data | has("tts") | not) and
     (.data.listening | has("max_utterance_ms") | not) and
     .data.home_assistant.ready == false and
     .data.wake_word.processing == "on-device"' >/dev/null
for body in '{"mode":"local"}' '{"mode":"custom"}' '{"mode":"invalid"}' '{"mode":7}'; do
    code=$(curl -sS -o /tmp/le-invalid-pipeline.out -w '%{http_code}' \
        -X PUT "$URL/api/v1/voice-pipeline" -H "$CSRF" \
        -H 'Content-Type: application/json' --data "$body")
    [ "$code" = 400 ] || { echo "voice mode accepted: $body" >&2; exit 1; }
done
curl -fsS "$URL/api/v1/voice-pipeline" | jq -e '.data.mode == "off"' >/dev/null
# #401: noise suppression on the voice audio is off by default, a boolean
# only, persisted as voice_noise_suppression, and leaves the mode alone.
curl -fsS "$URL/api/v1/voice-pipeline" |
    jq -e '.data.listening.noise_suppression == false' >/dev/null
jq -e '.voice_noise_suppression == false' "$CFG" >/dev/null
curl -fsS -X PUT "$URL/api/v1/voice-pipeline" -H "$CSRF" \
    -H 'Content-Type: application/json' \
    --data '{"noise_suppression":true}' |
    jq -e '.ok and .data.listening.noise_suppression == true and
           .data.mode == "off"' >/dev/null
jq -e '.voice_noise_suppression == true' "$CFG" >/dev/null
for body in '{"mode":"off","noise_suppression":"true"}' \
            '{"mode":"off","noise_suppression":1}' \
            '{"mode":"off","noise_suppression":false,"noise_suppression":true}'; do
    code=$(curl -sS -o /tmp/le-invalid-noise-suppression.out -w '%{http_code}' \
        -X PUT "$URL/api/v1/voice-pipeline" -H "$CSRF" \
        -H 'Content-Type: application/json' --data "$body")
    [ "$code" = 400 ] || { echo "noise_suppression accepted: $body" >&2; exit 1; }
done
curl -fsS "$URL/api/v1/voice-pipeline" |
    jq -e '.data.listening.noise_suppression == true' >/dev/null
curl -fsS -X PUT "$URL/api/v1/voice-pipeline" -H "$CSRF" \
    -H 'Content-Type: application/json' \
    --data '{"mode":"off","noise_suppression":false}' |
    jq -e '.data.listening.noise_suppression == false' >/dev/null
jq -e '.voice_noise_suppression == false' "$CFG" >/dev/null
# Local-only processing cannot be required while Home Assistant owns voice.
curl -fsS -X PUT "$URL/api/v1/voice-pipeline" -H "$CSRF" \
    -H 'Content-Type: application/json' --data '{"mode":"home-assistant"}' |
    jq -e '.ok and .data.mode == "home-assistant"' >/dev/null
curl -fsS "$URL/api/v1/privacy" |
    jq -e '.ok and .data.local_only == false' >/dev/null
code=$(curl -sS -o /tmp/le-local-only-conflict.out -w '%{http_code}' \
    -X PUT "$URL/api/v1/privacy" -H "$CSRF" \
    -H 'Content-Type: application/json' --data '{"local_only":true}')
[ "$code" = 409 ]
curl -fsS -X PUT "$URL/api/v1/privacy" -H "$CSRF" \
    -H 'Content-Type: application/json' --data '{"audio_retention":"local","audio_retention_hours":168,"audio_retention_max_mb":16}' |
    jq -e '.ok and .data.audio_retention_mode == "local" and .data.audio_retention_hours == 168 and .data.audio_retention_max_mb == 16 and .data.audio_remote_destination.effective_mode == "local"' >/dev/null
code=$(curl -sS -o /tmp/le-retention-http.out -w '%{http_code}' -X PUT "$URL/api/v1/privacy" -H "$CSRF" -H 'Content-Type: application/json' --data '{"audio_retention":"remote","audio_remote_url":"http://nas.example/audio"}')
[ "$code" = 400 ]
code=$(curl -sS -o /tmp/le-retention-no-url.out -w '%{http_code}' -X PUT "$URL/api/v1/privacy" -H "$CSRF" -H 'Content-Type: application/json' --data '{"audio_retention":"remote"}')
[ "$code" = 400 ]
curl -fsS -X PUT "$URL/api/v1/privacy" -H "$CSRF" \
    -H 'Content-Type: application/json' --data '{"audio_retention":"remote","audio_retention_hours":720,"audio_retention_max_mb":256,"audio_remote_url":"https://nas.example/retained-audio"}' |
    jq -e '.ok and .data.audio_retention_mode == "remote" and .data.audio_retention_hours == 720 and .data.audio_retention_max_mb == 256 and .data.audio_remote_destination.available == false and .data.audio_remote_destination.state == "unavailable" and .data.audio_remote_destination.effective_mode == "none" and .data.audio_remote_destination.fallback == "disabled" and (.data.audio_remote_destination.last_error | contains("unavailable"))' >/dev/null
code=$(curl -sS -o /tmp/le-retention-clear-url.out -w '%{http_code}' -X PUT "$URL/api/v1/privacy" -H "$CSRF" -H 'Content-Type: application/json' --data '{"audio_remote_url":""}')
[ "$code" = 400 ]
curl -fsS "$URL/api/v1/privacy" | jq -e '.data.audio_retention_mode == "remote" and .data.audio_remote_destination.url == "https://nas.example/retained-audio"' >/dev/null
code=$(curl -sS -o /tmp/le-retention-csrf.out -w '%{http_code}' -X PUT "$URL/api/v1/privacy" -H 'Content-Type: application/json' --data '{"audio_retention":"none"}')
[ "$code" = 403 ]
curl -fsS "$URL/api/v1/config/export" | jq -e '.ok and .data.privacy_audio_mode == "remote" and .data.privacy_audio_remote_url == "https://nas.example/retained-audio"' >/dev/null
! curl -fsS "$URL/api/v1/config/export" | grep -Eqi 'password|secret|bearer|api[_-]?key'
exported=$(curl -fsS "$URL/api/v1/config/export" | jq -c '.data')
curl -fsS -X POST "$URL/api/v1/config/import" -H "$CSRF" -H 'Content-Type: application/json' --data "$exported" | jq -e '.ok and .data.restored == true' >/dev/null
curl -fsS "$URL/api/v1/privacy" | jq -e '.data.audio_retention_mode == "remote" and .data.audio_remote_destination.effective_mode == "none"' >/dev/null
curl -fsS -X PUT "$URL/api/v1/voice-pipeline" -H "$CSRF" \
    -H 'Content-Type: application/json' --data '{"mode":"off"}' >/dev/null
curl -fsS -X PUT "$URL/api/v1/privacy" -H "$CSRF" \
    -H 'Content-Type: application/json' --data '{"local_only":true}' |
    jq -e '.ok and .data.local_only == true' >/dev/null
expect "$(curl -fsS "$URL/api/v1/system")" '"ntp":false'
expect "$(curl -fsS "$URL/api/v1/system")" '"clock_valid":true'
expect "$(curl -fsS "$URL/api/v1/system")" '"ntp_state":"unavailable"'
expect "$(curl -fsS "$URL/api/v1/system")" '"rtc_available":false'
# Boot-slot diagnostics: this environment has no recorded boot state, so the
# endpoint reports the absence instead of inventing one.
curl -fsS "$URL/api/v1/system/boot" | jq -e \
    '.ok and .data.available == false and .data.state == "unavailable" and
     .data.confirmed == false and .data.running_slot == "-" and
     .data.running_slot_tries == -1 and .data.boot_count == 0 and
     .data.history == []' >/dev/null
code=$(curl -sS -o /tmp/le-boot-control-method.out -w '%{http_code}' \
    -X POST "$URL/api/v1/system/boot" -H "$CSRF" -H 'Content-Type: application/json' --data '{}')
[ "$code" = 405 ]
curl -fsS "$URL/api/v1/system/update" | jq -e --arg version "$OS_VERSION" \
    '.ok and .data.supported == false and
     .data.current_slot == "-" and .data.inactive_slot == "-" and
     .data.pending_reboot == false and
     .data.max_upload_ceiling_bytes == 33554432 and
     .data.max_upload_bytes <= .data.max_upload_ceiling_bytes and
     .data.max_upload_bytes >= 0 and
     .data.installed_version == ("LibreEcho OS " + $version) and .data.latest_version == "" and
     .data.channel == "stable" and .data.source == "github-releases" and
     .data.source_reachable == "unknown" and
     .data.check_status == "not-checked" and .data.check_error == "" and
     .data.last_check_epoch == 0 and .data.last_success_epoch == 0 and
     .data.automatic_updates == false and
     # The resolved candidate identity is additive: the keys are always present,
     # as strings, and a device with no finished check reports them empty, never
     # stale. Every field of this envelope is read from one snapshot of the check
     # record, so a check that lands mid-read cannot mix fields of two different
     # checks (tests/test_update_identity.c drives that torn-read regression).
     .data.rollback_version == "" and
     (.data.resolved_release_tag | type == "string") and
     (.data.ota_sha256 | type == "string") and
     .data.resolved_release_tag == "" and .data.ota_sha256 == ""' \
    >/dev/null
for endpoint in check apply; do
    code=$(curl -sS -o "/tmp/le-update-$endpoint.out" -w '%{http_code}' \
        -X POST "$URL/api/v1/system/update/$endpoint" -H "$CSRF" \
        -H 'Content-Type: application/json' --data '{}')
    [ "$code" = 501 ]
done
code=$(curl -sS -o /tmp/le-update-channel.out -w '%{http_code}' \
    -X PUT "$URL/api/v1/system/update/channel" -H "$CSRF" \
    -H 'Content-Type: application/json' --data '{"channel":"stable"}')
[ "$code" = 501 ]
code=$(curl -sS -o /tmp/le-update-channel-invalid.out -w '%{http_code}' \
    -X PUT "$URL/api/v1/system/update/channel" -H "$CSRF" \
    -H 'Content-Type: application/json' --data '{"channel":"bogus"}')
[ "$code" = 501 ]
code=$(curl -sS -o /tmp/le-update-upload.out -w '%{http_code}' \
    -X POST "$URL/api/v1/system/update/upload" -H "$CSRF" \
    -H 'Content-Type: application/x-tar' --data-binary 'not-an-update')
[ "$code" = 501 ]
code=$(curl -sS -o /tmp/le-update-automatic.out -w '%{http_code}' \
    -X PUT "$URL/api/v1/system/update/automatic" -H "$CSRF" \
    -H 'Content-Type: application/json' --data '{"enabled":true}')
[ "$code" = 501 ]
expect "$(curl -fsS "$URL/api/v1/logs")" '"boot_seconds":'
curl -fsS -D /tmp/le-log-stream.headers "$URL/api/v1/logs/stream" -o /tmp/le-log-stream.out
grep -qi '^content-type: text/event-stream' /tmp/le-log-stream.headers
grep -q '^event: logs$' /tmp/le-log-stream.out
grep -q '^data: {"ok":true' /tmp/le-log-stream.out
code=$(curl -sS -o /tmp/le-invalid.out -w '%{http_code}' -X PUT "$URL/api/v1/audio" -H "$CSRF" -H 'Content-Type: application/json' --data '{bad')
[ "$code" = 400 ]
code=$(curl -sS -o /tmp/le-csrf.out -w '%{http_code}' -X PUT "$URL/api/v1/audio" -H 'Content-Type: application/json' --data '{"volume":20}')
[ "$code" = 403 ]
code=$(curl -sS -o /tmp/le-confirm.out -w '%{http_code}' -X POST "$URL/api/v1/system/reboot" -H "$CSRF" -H 'Content-Type: application/json' --data '{}')
[ "$code" = 403 ]
# Destructive paths share a 3-second window that a refused request also arms,
# so each reboot-bootloader check is spaced past it.
sleep 3.2
code=$(curl -sS -o /tmp/le-bootloader-confirm.out -w '%{http_code}' -X POST "$URL/api/v1/system/reboot-bootloader" -H "$CSRF" -H 'Content-Type: application/json' --data '{}')
[ "$code" = 403 ]
sleep 3.2
code=$(curl -sS -o /tmp/le-bootloader.out -w '%{http_code}' -X POST "$URL/api/v1/system/reboot-bootloader" -H "$CSRF" -H 'Content-Type: application/json' -H 'X-LibreEcho-Confirm: confirm-device-action' --data '{}')
[ "$code" = 200 ]
jq -e '.ok and .data.accepted == true' /tmp/le-bootloader.out >/dev/null
code=$(curl -sS -o /tmp/le-method.out -w '%{http_code}' -X DELETE "$URL/api/v1/buttons" -H "$CSRF")
[ "$code" = 405 ]
code=$(curl -sS -o /tmp/le-method.out -w '%{http_code}' "$URL/api/v1/integrations/home-assistant")
[ "$code" = 405 ]
# Action sounds use audiod's lowercase, 48-character sample-name contract and
# the preview endpoint is POST-only.
for method in GET PUT DELETE; do
    if [ "$method" = GET ]; then
        code=$(curl -sS -o /tmp/le-sample-method.out -w '%{http_code}' \
            -X "$method" "$URL/api/v1/audio/sample" -H "$CSRF")
    else
        code=$(curl -sS -o /tmp/le-sample-method.out -w '%{http_code}' \
            -X "$method" "$URL/api/v1/audio/sample" -H "$CSRF" \
            -H 'Content-Type: application/json' --data '{}')
    fi
    [ "$code" = 405 ]
done
code=$(curl -sS -o /tmp/le-sample-uppercase.out -w '%{http_code}' \
    -X POST "$URL/api/v1/audio/sample" -H "$CSRF" \
    -H 'Content-Type: application/json' --data '{"name":"Action-1"}')
[ "$code" = 400 ]
name49=$(python3 -c 'print("a" * 49)')
code=$(curl -sS -o /tmp/le-sample-too-long.out -w '%{http_code}' \
    -X POST "$URL/api/v1/audio/sample" -H "$CSRF" \
    -H 'Content-Type: application/json' --data "{\"name\":\"$name49\"}")
[ "$code" = 400 ]
name48=$(python3 -c 'print("a" * 48)')
code=$(curl -sS -o /tmp/le-sample-valid.out -w '%{http_code}' \
    -X POST "$URL/api/v1/audio/sample" -H "$CSRF" \
    -H 'Content-Type: application/json' --data "{\"name\":\"$name48\"}")
[ "$code" = 501 ]
buttons=$(curl -fsS -X PUT "$URL/api/v1/buttons" -H "$CSRF" \
    -H 'Content-Type: application/json' \
    --data '{"action_sounds":"action-2,action-3"}')
printf '%s' "$buttons" | jq -e '.ok and .data.action_sounds == "action-2,action-3"' >/dev/null
curl -fsS "$URL/api/v1/buttons" | jq -e \
    '.ok and .data.action_sounds == "action-2,action-3" and (.data.available_sounds | type == "array")' >/dev/null
# Knock commands: off by default, saved, and only a boolean is accepted.
curl -fsS "$URL/api/v1/buttons" | jq -e '.ok and .data.knock_commands == false' >/dev/null
curl -fsS -X PUT "$URL/api/v1/buttons" -H "$CSRF" -H 'Content-Type: application/json' \
    --data '{"knock_commands":true}' | jq -e '.ok and .data.knock_commands == true' >/dev/null
[ ! -f "$CFG" ] || jq -e '.knock_commands == true' "$CFG" >/dev/null
code=$(curl -sS -o /tmp/le-knock.out -w '%{http_code}' -X PUT "$URL/api/v1/buttons" -H "$CSRF" \
    -H 'Content-Type: application/json' --data '{"knock_commands":"yes"}')
[ "$code" = 400 ]
curl -fsS "$URL/api/v1/buttons" | jq -e '.data.knock_commands == true' >/dev/null
curl -fsS -X PUT "$URL/api/v1/buttons" -H "$CSRF" -H 'Content-Type: application/json' \
    --data '{"knock_commands":false}' | jq -e '.data.knock_commands == false' >/dev/null
escaped=$(curl -fsS -X PUT "$URL/api/v1/buttons" -H "$CSRF" -H 'Content-Type: application/json' --data '{"short_press":"say \"hi\"","long_press":"path\\test"}')
printf '%s' "$escaped" | jq -e '.ok and .data.short_press == "say \"hi\"" and .data.long_press == "path\\test"' >/dev/null
curl -fsS "$URL/api/v1/buttons" | jq -e '.ok and .data.short_press == "say \"hi\"" and .data.long_press == "path\\test"' >/dev/null
# Announce API: mock backend returns 501 (not supported), but the endpoint
# must exist and reject empty text with 400.
code=$(curl -sS -o /tmp/le-announce-empty.out -w '%{http_code}' -X POST "$URL/api/v1/audio/announce" -H "$CSRF" -H 'Content-Type: application/json' --data '{}')
[ "$code" = 400 ]
code=$(curl -sS -o /tmp/le-announce-mock.out -w '%{http_code}' -X POST "$URL/api/v1/audio/announce" -H "$CSRF" -H 'Content-Type: application/json' --data '{"text":"Now playing \"Don’t Look Back in Anger\" by Oasis"}')
[ "$code" = 501 ]
code=$(curl -sS -o /tmp/le-announce-stop.out -w '%{http_code}' -X POST "$URL/api/v1/audio/announce/stop" -H "$CSRF" -H 'Content-Type: application/json' --data '{}')
[ "$code" = 501 ]
curl -fsS -X PUT "$URL/api/v1/audio" -H "$CSRF" -H 'Content-Type: application/json' --data '{"tts_voice":"northern-male"}' | grep -q '"tts_voice":"northern-male"'
# Music volume leveling: experimental, off by default, switchable, boolean-only.
curl -fsS "$URL/api/v1/audio" | grep -q '"volume_leveling":false'
curl -fsS -X PUT "$URL/api/v1/audio" -H "$CSRF" -H 'Content-Type: application/json' --data '{"volume_leveling":true}' | grep -q '"volume_leveling":true'
curl -fsS "$URL/api/v1/audio" | grep -q '"volume_leveling":true'
code=$(curl -sS -o /tmp/le-leveling-invalid.out -w '%{http_code}' -X PUT "$URL/api/v1/audio" -H "$CSRF" -H 'Content-Type: application/json' --data '{"volume_leveling":"on"}')
[ "$code" = 400 ] || { echo "volume_leveling accepted a non-boolean ($code)" >&2; exit 1; }
curl -fsS -X PUT "$URL/api/v1/audio" -H "$CSRF" -H 'Content-Type: application/json' --data '{"volume_leveling":false}' | grep -q '"volume_leveling":false'
# Separate reply volume (#409): follows the master until set, own level, back to following, validated.
curl -fsS "$URL/api/v1/audio" | grep -q '"reply_volume_custom":false'
master=$(curl -fsS "$URL/api/v1/audio" | sed -n 's/.*"data":{"volume":\([0-9]*\).*/\1/p')
curl -fsS "$URL/api/v1/audio" | grep -q "\"reply_volume\":$master,"
curl -fsS -X PUT "$URL/api/v1/audio" -H "$CSRF" -H 'Content-Type: application/json' --data '{"reply_volume":35}' | grep -q '"reply_volume":35,"reply_volume_custom":true'
curl -fsS "$URL/api/v1/audio" | grep -q "\"data\":{\"volume\":$master,"
# A bad reply level is rejected before any other field in the same request is applied.
for bad in '{"reply_volume":101}' '{"reply_volume":-1}' '{"reply_volume":"loud"}' '{"reply_volume":35.5}' '{"reply_volume":4294967346}' '{"reply_volume_custom":true}' '{"reply_volume_custom":"no"}' '{"volume":7,"reply_volume":101}' '{"volume":7,"reply_volume_custom":"no"}'; do
  code=$(curl -sS -o /tmp/le-reply-invalid.out -w '%{http_code}' -X PUT "$URL/api/v1/audio" -H "$CSRF" -H 'Content-Type: application/json' --data "$bad")
  [ "$code" = 400 ] || { echo "reply volume accepted $bad ($code)" >&2; exit 1; }
done
curl -fsS "$URL/api/v1/audio" | grep -q '"reply_volume":35,"reply_volume_custom":true'
curl -fsS "$URL/api/v1/audio" | grep -q "\"data\":{\"volume\":$master,"
curl -fsS -X PUT "$URL/api/v1/audio" -H "$CSRF" -H 'Content-Type: application/json' --data '{"reply_volume_custom":false}' | grep -q "\"reply_volume\":$master,\"reply_volume_custom\":false"
# Media duck level: engine default until set, own percent, back to default, validated.
curl -fsS "$URL/api/v1/audio" | grep -q '"duck_percent_custom":false'
curl -fsS -X PUT "$URL/api/v1/audio" -H "$CSRF" -H 'Content-Type: application/json' --data '{"duck_percent":5}' | grep -q '"duck_percent":5,"duck_percent_custom":true'
# A bad duck level is rejected before any other field in the same request is applied.
for bad in '{"duck_percent":101}' '{"duck_percent":-1}' '{"duck_percent":"low"}' '{"duck_percent":5.5}' '{"duck_percent_custom":true}' '{"duck_percent_custom":"no"}' '{"volume":7,"duck_percent":101}'; do
  code=$(curl -sS -o /tmp/le-duck-invalid.out -w '%{http_code}' -X PUT "$URL/api/v1/audio" -H "$CSRF" -H 'Content-Type: application/json' --data "$bad")
  [ "$code" = 400 ] || { echo "duck percent accepted $bad ($code)" >&2; exit 1; }
done
curl -fsS "$URL/api/v1/audio" | grep -q '"duck_percent":5,"duck_percent_custom":true'
curl -fsS -X PUT "$URL/api/v1/audio" -H "$CSRF" -H 'Content-Type: application/json' --data '{"duck_percent_custom":false}' | grep -q '"duck_percent_custom":false'
code=$(curl -sS -o /tmp/le-voice-invalid.out -w '%{http_code}' -X PUT "$URL/api/v1/audio" -H "$CSRF" -H 'Content-Type: application/json' --data '{"tts_voice":"not-a-voice"}')
[ "$code" = 400 ]
# Learned null toward steady noise: off by default, set live, must be boolean.
curl -fsS "$URL/api/v1/audio" | grep -q '"microphone_null":false'
curl -fsS -X PUT "$URL/api/v1/audio" -H "$CSRF" -H 'Content-Type: application/json' --data '{"microphone_null":true}' | grep -q '"microphone_null":true'
curl -fsS "$URL/api/v1/audio" | grep -q '"microphone_null":true'
code=$(curl -sS -o /tmp/le-null-invalid.out -w '%{http_code}' -X PUT "$URL/api/v1/audio" -H "$CSRF" -H 'Content-Type: application/json' --data '{"microphone_null":"yes"}')
[ "$code" = 400 ] || { echo "microphone_null accepted a non-boolean ($code)" >&2; exit 1; }
curl -fsS -X PUT "$URL/api/v1/audio" -H "$CSRF" -H 'Content-Type: application/json' --data '{"microphone_null":false}' | grep -q '"microphone_null":false'
# Microphone dev settings: per-microphone echo cancelling and the ring following voice, off by default.
curl -fsS "$URL/api/v1/audio" | jq -e '.data.microphone_lane_aec == false and .data.ring_follow_voice == false' >/dev/null
curl -fsS -X PUT "$URL/api/v1/audio" -H "$CSRF" -H 'Content-Type: application/json' --data '{"microphone_lane_aec":true,"ring_follow_voice":true}' | jq -e '.data.microphone_lane_aec and .data.ring_follow_voice' >/dev/null
for bad in '{"microphone_lane_aec":"yes"}' '{"ring_follow_voice":1}'; do
  code=$(curl -sS -o /tmp/le-micdev-bad.out -w '%{http_code}' -X PUT "$URL/api/v1/audio" -H "$CSRF" -H 'Content-Type: application/json' --data "$bad")
  [ "$code" = 400 ] || { echo "audio accepted $bad ($code)" >&2; exit 1; }
done
curl -fsS -X PUT "$URL/api/v1/audio" -H "$CSRF" -H 'Content-Type: application/json' --data '{"microphone_lane_aec":false,"ring_follow_voice":false}' | jq -e '.data.microphone_lane_aec == false and .data.ring_follow_voice == false' >/dev/null
# Beam microphones dev setting: 4 by default, 6 or 7 accepted, anything else 400.
curl -fsS "$URL/api/v1/audio" | jq -e '.data.microphone_beam_mics == 4' >/dev/null
curl -fsS -X PUT "$URL/api/v1/audio" -H "$CSRF" -H 'Content-Type: application/json' --data '{"microphone_beam_mics":7}' | jq -e '.data.microphone_beam_mics == 7' >/dev/null
curl -fsS "$URL/api/v1/config/export" | jq -e ".data.microphone_beam_mics == 7" >/dev/null
for bad in '{"microphone_beam_mics":5}' '{"microphone_beam_mics":"6"}' '{"microphone_beam_mics":6.5}'; do
  code=$(curl -sS -o /tmp/le-micdev-bad.out -w '%{http_code}' -X PUT "$URL/api/v1/audio" -H "$CSRF" -H 'Content-Type: application/json' --data "$bad")
  [ "$code" = 400 ] || { echo "audio accepted $bad ($code)" >&2; exit 1; }
done
curl -fsS -X PUT "$URL/api/v1/audio" -H "$CSRF" -H 'Content-Type: application/json' --data '{"microphone_beam_mics":4}' | jq -e '.data.microphone_beam_mics == 4' >/dev/null
# Microphone mixing: beamformer by default, persisted choice, unknown mode rejected.
curl -fsS "$URL/api/v1/audio" | grep -q '"microphone_mix":"beamformer"'
curl -fsS -X PUT "$URL/api/v1/audio" -H "$CSRF" -H 'Content-Type: application/json' --data '{"microphone_mix":"average"}' | grep -q '"microphone_mix":"average"'
curl -fsS "$URL/api/v1/audio" | grep -q '"microphone_mix":"average"'
code=$(curl -sS -o /tmp/le-mix-invalid.out -w '%{http_code}' -X PUT "$URL/api/v1/audio" -H "$CSRF" -H 'Content-Type: application/json' --data '{"microphone_mix":"echo"}')
[ "$code" = 400 ] || { echo "microphone_mix accepted an unknown mode ($code)" >&2; exit 1; }
curl -fsS -X PUT "$URL/api/v1/audio" -H "$CSRF" -H 'Content-Type: application/json' --data '{"microphone_mix":"beamformer"}' | grep -q '"microphone_mix":"beamformer"'
curl -fsS "$URL/api/v1/audio" | grep -q '"microphone_lane":-1'
curl -fsS -X PUT "$URL/api/v1/audio" -H "$CSRF" -H 'Content-Type: application/json' --data '{"microphone_mix":"single","microphone_lane":3}' | grep -q '"microphone_lane":3'
curl -fsS "$URL/api/v1/audio" | grep -q '"microphone_lane":3'
code=$(curl -sS -o /tmp/le-lane-invalid.out -w '%{http_code}' -X PUT "$URL/api/v1/audio" -H "$CSRF" -H 'Content-Type: application/json' --data '{"microphone_lane":7}')
[ "$code" = 400 ] || { echo "microphone_lane accepted an out-of-range lane ($code)" >&2; exit 1; }
curl -fsS -X PUT "$URL/api/v1/audio" -H "$CSRF" -H 'Content-Type: application/json' --data '{"microphone_mix":"beamformer","microphone_lane":-1}' | grep -q '"microphone_lane":-1'
# Wake near-miss clips (issue #407): off by default, bounded, deletable, and
# stored owner-only. The suite points the daemon at a private directory.
voice_dir="${LIBREECHO_VOICE_CLIP_DIR:?voice clip directory is not set}"
rm -rf "$voice_dir"
curl -fsS "$URL/api/v1/voice/clips" | jq -e '.ok and .data.near_miss_enabled == false and .data.wake_enabled == false and .data.count == 0 and (.data.clips | length == 0) and .data.limits.max_count == 256 and .data.labelled.positive == 0' >/dev/null
code=$(curl -sS -o /tmp/le-clip-invalid.out -w '%{http_code}' -X PUT "$URL/api/v1/voice/clips" -H "$CSRF" -H 'Content-Type: application/json' --data '{"near_miss_enabled":"yes"}')
[ "$code" = 400 ] || { echo "voice clips accepted a non-boolean ($code)" >&2; exit 1; }
code=$(curl -sS -o /tmp/le-clip-nocsrf.out -w '%{http_code}' -X PUT "$URL/api/v1/voice/clips" -H 'Content-Type: application/json' --data '{"near_miss_enabled":true}')
[ "$code" = 403 ] || { echo "voice clips accepted a write without CSRF ($code)" >&2; exit 1; }
curl -fsS -X PUT "$URL/api/v1/voice/clips" -H "$CSRF" -H 'Content-Type: application/json' --data '{"near_miss_enabled":true}' | jq -e '.data.near_miss_enabled == true' >/dev/null
curl -fsS "$URL/api/v1/voice/clips" | jq -e '.data.near_miss_enabled == true and .data.wake_enabled == false' >/dev/null
# The accepted-wake switch is independent and a partial PUT keeps the other.
curl -fsS -X PUT "$URL/api/v1/voice/clips" -H "$CSRF" -H 'Content-Type: application/json' --data '{"wake_enabled":true}' | jq -e '.data.near_miss_enabled == true and .data.wake_enabled == true' >/dev/null
code=$(curl -sS -o /dev/null -w '%{http_code}' -X PUT "$URL/api/v1/voice/clips" -H "$CSRF" -H 'Content-Type: application/json' --data '{"wake_enabled":1}')
[ "$code" = 400 ] || { echo "voice clips accepted a non-boolean wake_enabled ($code)" >&2; exit 1; }
# Stand in for the device writer: one valid 1280-sample WAV at mode 0600.
python3 - "$voice_dir" <<'PY'
import os, struct, sys
d = sys.argv[1]
os.makedirs(d, mode=0o700, exist_ok=True)
pcm = b'\x01\x00' * 1280
header = b'RIFF' + struct.pack('<I', 36 + len(pcm)) + b'WAVEfmt ' + struct.pack('<IHHIIHH', 16, 1, 1, 16000, 32000, 2, 16) + b'data' + struct.pack('<I', len(pcm))
for name in ('near-1700000000-0001', 'near-1700000001-0002'):
    fd = os.open(os.path.join(d, name + '.wav'), os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600)
    os.write(fd, header + pcm)
    os.close(fd)
PY
curl -fsS "$URL/api/v1/voice/clips" | jq -e '.data.count == 2 and .data.clips[0].id == "near-1700000001-0002" and .data.clips[1].kind == "near" and .data.clips[0].bytes == 2604' >/dev/null
curl -fsS -D /tmp/le-clip-headers.out -o /tmp/le-clip.wav "$URL/api/v1/voice/clips/near-1700000000-0001"
grep -qi '^content-type: audio/wav' /tmp/le-clip-headers.out
[ "$(wc -c </tmp/le-clip.wav | tr -d ' ')" = 2604 ] || { echo "voice clip download size mismatch" >&2; exit 1; }
[ "$(head -c 4 /tmp/le-clip.wav)" = RIFF ] || { echo "voice clip download is not a WAV" >&2; exit 1; }
code=$(curl -sS -o /dev/null -w '%{http_code}' "$URL/api/v1/voice/clips/near-1700000009-0009")
[ "$code" = 404 ] || { echo "missing voice clip did not return 404 ($code)" >&2; exit 1; }
code=$(curl -sS -o /dev/null -w '%{http_code}' "$URL/api/v1/voice/clips/..%2Fsettings")
[ "$code" = 404 ] || { echo "traversal-shaped voice clip id did not return 404 ($code)" >&2; exit 1; }
code=$(curl -sS -o /dev/null -w '%{http_code}' -X DELETE "$URL/api/v1/voice/clips/near-1700000000-0001" -H "$CSRF")
[ "$code" = 200 ] || { echo "voice clip delete failed ($code)" >&2; exit 1; }
code=$(curl -sS -o /dev/null -w '%{http_code}' -X DELETE "$URL/api/v1/voice/clips/near-1700000000-0001" -H "$CSRF")
[ "$code" = 404 ] || { echo "second voice clip delete did not return 404 ($code)" >&2; exit 1; }
# Labelling renames the clip and moves it into the labelled counts.
curl -fsS -X POST "$URL/api/v1/voice/clips/near-1700000001-0002/label" -H "$CSRF" -H 'Content-Type: application/json' --data '{"label":"negative"}' | jq -e '.data.id == "neg-1700000001-0002" and .data.label == "negative"' >/dev/null
curl -fsS "$URL/api/v1/voice/clips" | jq -e '.data.count == 1 and .data.clips[0].kind == "neg" and .data.labelled.negative == 1 and .data.labelled.positive == 0' >/dev/null
curl -fsS -X POST "$URL/api/v1/voice/clips/neg-1700000001-0002/label" -H "$CSRF" -H 'Content-Type: application/json' --data '{"label":"positive"}' | jq -e '.data.id == "pos-1700000001-0002"' >/dev/null
code=$(curl -sS -o /dev/null -w '%{http_code}' -X POST "$URL/api/v1/voice/clips/pos-1700000001-0002/label" -H "$CSRF" -H 'Content-Type: application/json' --data '{"label":"maybe"}')
[ "$code" = 400 ] || { echo "voice clip label accepted an unknown label ($code)" >&2; exit 1; }
code=$(curl -sS -o /dev/null -w '%{http_code}' -X POST "$URL/api/v1/voice/clips/near-1700000009-0009/label" -H "$CSRF" -H 'Content-Type: application/json' --data '{"label":"positive"}')
[ "$code" = 404 ] || { echo "label of a missing voice clip did not return 404 ($code)" >&2; exit 1; }
code=$(curl -sS -o /dev/null -w '%{http_code}' -X POST "$URL/api/v1/voice/clips/pos-1700000001-0002/label" -H 'Content-Type: application/json' --data '{"label":"negative"}')
[ "$code" = 403 ] || { echo "voice clip label accepted a write without CSRF ($code)" >&2; exit 1; }
code=$(curl -sS -o /dev/null -w '%{http_code}' -X GET "$URL/api/v1/voice/clips/pos-1700000001-0002/label")
[ "$code" = 405 ] || { echo "voice clip label accepted GET ($code)" >&2; exit 1; }
# Upload server: off by default, token write-only, send-all queues the store.
curl -fsS "$URL/api/v1/voice/clips" | jq -e '.data.upload.enabled == false and .data.upload.token_set == false and .data.upload.url == ""' >/dev/null
code=$(curl -sS -o /dev/null -w '%{http_code}' -X POST "$URL/api/v1/voice/clips/upload/send" -H "$CSRF")
[ "$code" = 409 ] || { echo "clip send without a server did not return 409 ($code)" >&2; exit 1; }
for bad in '{"url":"ftp://nas/clips"}' '{"url":"http://nas/a b"}' '{"token":"has space"}' '{"device":"a/b"}' '{"delete_after":"yes"}' '{}'; do
    code=$(curl -sS -o /dev/null -w '%{http_code}' -X PUT "$URL/api/v1/voice/clips/upload" -H "$CSRF" -H 'Content-Type: application/json' --data "$bad")
    [ "$code" = 400 ] || { echo "clip upload accepted $bad ($code)" >&2; exit 1; }
done
code=$(curl -sS -o /dev/null -w '%{http_code}' -X PUT "$URL/api/v1/voice/clips/upload" -H 'Content-Type: application/json' --data '{"url":"http://127.0.0.1:9/clips"}')
[ "$code" = 403 ] || { echo "clip upload accepted a write without CSRF ($code)" >&2; exit 1; }
upload_out=$(curl -fsS -X PUT "$URL/api/v1/voice/clips/upload" -H "$CSRF" -H 'Content-Type: application/json' --data '{"url":"http://127.0.0.1:9/clips","token":"test-token-123","device":"suite-echo"}')
printf '%s' "$upload_out" | jq -e '.data.enabled and .data.url == "http://127.0.0.1:9/clips" and .data.device == "suite-echo" and .data.token_set and .data.delete_after == false' >/dev/null
if printf '%s' "$upload_out" | grep -q 'test-token-123'; then echo "clip upload echoed the token" >&2; exit 1; fi
if curl -fsS "$URL/api/v1/voice/clips" | grep -q 'test-token-123'; then echo "clip list exposed the token" >&2; exit 1; fi
[ "$(stat -c %a "$voice_dir/upload-token")" = 600 ] || { echo "clip upload token is not mode 0600" >&2; exit 1; }
curl -fsS -X PUT "$URL/api/v1/voice/clips/upload" -H "$CSRF" -H 'Content-Type: application/json' --data '{"delete_after":true}' | jq -e '.data.delete_after and .data.token_set and .data.url == "http://127.0.0.1:9/clips"' >/dev/null
curl -fsS -X PUT "$URL/api/v1/voice/clips/upload" -H "$CSRF" -H 'Content-Type: application/json' --data '{"delete_after":false}' >/dev/null
curl -fsS -X POST "$URL/api/v1/voice/clips/upload/send" -H "$CSRF" | jq -e '.data.queued == 1' >/dev/null
# Nothing listens on port 9: the attempt is recorded as a failure, the clip stays.
i=0
until curl -fsS "$URL/api/v1/voice/clips/upload" | jq -e '.data.failed == 1 and .data.last_error != 0 and .data.last_attempt > 0 and .data.pending == 1' >/dev/null; do
    i=$((i+1)); [ "$i" -lt 100 ] || { echo "clip upload failure was not recorded" >&2; exit 1; }; sleep 0.1
done
curl -fsS "$URL/api/v1/voice/clips" | jq -e '.data.count == 1' >/dev/null
# End to end: the device's curl uploads to the bundled receiver, and a relabel
# moves the receiver's copy.
receiver_dir=$(mktemp -d "${TMPDIR:-/tmp}/le-receiver-XXXXXX")
receiver_port=$(python3 -c 'import socket;s=socket.socket();s.bind(("127.0.0.1",0));print(s.getsockname()[1])')
WAKE_CLIPS_TOKEN=test-token-123 python3 tools/wake_clips_receiver.py --out "$receiver_dir/out" --port "$receiver_port" --bind 127.0.0.1 --quiet >/dev/null 2>&1 &
receiver_pid=$!
i=0
until curl -fsS "http://127.0.0.1:$receiver_port/" >/dev/null 2>&1; do i=$((i+1)); [ "$i" -lt 100 ] || { echo "clip receiver did not start" >&2; kill "$receiver_pid"; exit 1; }; sleep 0.1; done
curl -fsS -X PUT "$URL/api/v1/voice/clips/upload" -H "$CSRF" -H 'Content-Type: application/json' --data "{\"url\":\"http://127.0.0.1:$receiver_port/clips\"}" >/dev/null
curl -fsS -X POST "$URL/api/v1/voice/clips/upload/send" -H "$CSRF" | jq -e '.data.queued == 1' >/dev/null
i=0
until [ -f "$receiver_dir/out/positive/suite-echo-pos-1700000001-0002.wav" ]; do i=$((i+1)); [ "$i" -lt 100 ] || { echo "clip did not reach the receiver" >&2; kill "$receiver_pid"; exit 1; }; sleep 0.1; done
curl -fsS "$URL/api/v1/voice/clips/upload" | jq -e '.data.sent == 1 and .data.failed == 0 and .data.last_error == 0 and .data.last_success > 0 and .data.pending == 0' >/dev/null
curl -fsS -X POST "$URL/api/v1/voice/clips/pos-1700000001-0002/label" -H "$CSRF" -H 'Content-Type: application/json' --data '{"label":"negative"}' >/dev/null
i=0
until [ -f "$receiver_dir/out/negative/suite-echo-neg-1700000001-0002.wav" ] && [ ! -e "$receiver_dir/out/positive/suite-echo-pos-1700000001-0002.wav" ]; do i=$((i+1)); [ "$i" -lt 100 ] || { echo "relabel did not move the receiver's copy" >&2; kill "$receiver_pid"; exit 1; }; sleep 0.1; done
cmp -s "$receiver_dir/out/negative/suite-echo-neg-1700000001-0002.wav" "$voice_dir/neg-1700000001-0002.wav" || { echo "received clip differs from the device copy" >&2; kill "$receiver_pid"; exit 1; }
kill "$receiver_pid"; wait "$receiver_pid" 2>/dev/null || true
rm -rf "$receiver_dir"
code=$(curl -sS -o /dev/null -w '%{http_code}' -X GET "$URL/api/v1/voice/clips/upload/send")
[ "$code" = 405 ] || { echo "clip send accepted GET ($code)" >&2; exit 1; }
curl -fsS -X PUT "$URL/api/v1/voice/clips/upload" -H "$CSRF" -H 'Content-Type: application/json' --data '{"url":"","token":""}' | jq -e '.data.enabled == false and .data.token_set == false' >/dev/null
[ ! -e "$voice_dir/upload-token" ] || { echo "forgotten clip upload token is still on disk" >&2; exit 1; }
curl -fsS -X POST "$URL/api/v1/voice/clips/clear" -H "$CSRF" | jq -e '.data.removed == 1' >/dev/null
curl -fsS "$URL/api/v1/voice/clips" | jq -e '.data.count == 0' >/dev/null
[ "$(stat -c %a "$voice_dir/settings")" = 600 ] || { echo "voice clip settings are not mode 0600" >&2; exit 1; }
curl -fsS -X PUT "$URL/api/v1/voice/clips" -H "$CSRF" -H 'Content-Type: application/json' --data '{"near_miss_enabled":false,"wake_enabled":false}' | jq -e '.data.near_miss_enabled == false and .data.wake_enabled == false' >/dev/null
# Threshold tuner. The mock plays waked: a wake word (manifest cutoff 0.9)
# and a stop word (0.85), written under LIBREECHO_TUNER_DIR on each GET.
tuner_dir="${LIBREECHO_TUNER_DIR:?tuner directory is not set}"
wake_before=$(curl -fsS "$URL/api/v1/wake-word" | jq -r '.data.sensitivity')
tuner=$(curl -fsS "$URL/api/v1/tuner")
printf '%s' "$tuner" | jq -e --argjson s "$wake_before" '.ok and .data.available and .data.watching and .data.watch_ms == 30000 and ([.data.detectors[].name] == ["wake","stop"]) and (.data.detectors[0].control == "wake_sensitivity") and ((.data.detectors[0].threshold - (0.9 + (50 - $s) * 0.004)) | fabs < 0.0005) and (.data.detectors[1].threshold == 0.85) and (.data.detectors[0].scores | length == 600) and (.data.detectors[0].peaks | type == "array")' >/dev/null
[ "$(stat -c %a "$tuner_dir/wake.json")" = 600 ] || { echo "tuner trace is not mode 0600" >&2; exit 1; }
code=$(curl -sS -o /dev/null -w '%{http_code}' -X POST "$URL/api/v1/tuner" -H "$CSRF")
[ "$code" = 405 ] || { echo "tuner accepted POST ($code)" >&2; exit 1; }
code=$(curl -sS -o /dev/null -w '%{http_code}' -X PUT "$URL/api/v1/tuner/wake" -H 'Content-Type: application/json' --data '{"threshold":0.8}')
[ "$code" = 403 ] || { echo "tuner threshold accepted a request without CSRF ($code)" >&2; exit 1; }
for body in '{"threshold":"0.8"}' '{"threshold":1.5}' '{"threshold":-0.1}' '{}' '{"threshold":0.8,"threshold":0.9}'; do
    code=$(curl -sS -o /dev/null -w '%{http_code}' -X PUT "$URL/api/v1/tuner/wake" -H "$CSRF" -H 'Content-Type: application/json' --data "$body")
    [ "$code" = 400 ] || { echo "tuner threshold accepted $body ($code)" >&2; exit 1; }
done
for name in nope Wake ..%2Fwake; do
    code=$(curl -sS -o /dev/null -w '%{http_code}' -X PUT "$URL/api/v1/tuner/$name" -H "$CSRF" -H 'Content-Type: application/json' --data '{"threshold":0.8}')
    [ "$code" = 404 ] || { echo "tuner accepted detector $name ($code)" >&2; exit 1; }
done
# 0.75 is 37.5 steps under 0.9: sensitivity 88, which runs at 0.748.
curl -fsS -X PUT "$URL/api/v1/tuner/wake" -H "$CSRF" -H 'Content-Type: application/json' --data '{"threshold":0.75}' | jq -e '.data.sensitivity == 88 and .data.threshold == 0.748 and .data.control == "wake_sensitivity"' >/dev/null
curl -fsS "$URL/api/v1/wake-word" | jq -e '.data.sensitivity == 88' >/dev/null
# Out of reach is clamped to the reachable range.
curl -fsS -X PUT "$URL/api/v1/tuner/stop" -H "$CSRF" -H 'Content-Type: application/json' --data '{"threshold":1}' | jq -e '.data.sensitivity == 15 and .data.threshold == 0.99' >/dev/null
curl -fsS -X PUT "$URL/api/v1/tuner/stop" -H "$CSRF" -H 'Content-Type: application/json' --data '{"threshold":0.95}' | jq -e '.data.sensitivity == 25 and .data.threshold == 0.95' >/dev/null
jq -e '.stop_sensitivity == 25 and .wake_sensitivity == 88' "$CFG" >/dev/null || { echo "tuner thresholds were not saved" >&2; exit 1; }
curl -fsS "$URL/api/v1/tuner" | jq -e '.data.detectors[1].threshold == 0.95 and .data.detectors[0].threshold == 0.748' >/dev/null
# Clips are served as WAV; ids are checked before any path is built.
printf 'RIFF0000WAVEfmt ' >"$tuner_dir/wake-999.wav"
curl -fsS -D /tmp/le-tuner-clip-headers.out -o /tmp/le-tuner-clip.wav "$URL/api/v1/tuner/clips/wake-999"
grep -qi '^content-type: audio/wav' /tmp/le-tuner-clip-headers.out
[ "$(head -c 4 /tmp/le-tuner-clip.wav)" = RIFF ] || { echo "tuner clip is not a WAV" >&2; exit 1; }
for id in wake-998 wake ..%2Fwake-1 wake-1.wav WAKE-1; do
    code=$(curl -sS -o /dev/null -w '%{http_code}' "$URL/api/v1/tuner/clips/$id")
    [ "$code" = 404 ] || { echo "tuner clip $id did not return 404 ($code)" >&2; exit 1; }
done
code=$(curl -sS -o /dev/null -w '%{http_code}' -X DELETE "$URL/api/v1/tuner/clips/wake-999" -H "$CSRF")
[ "$code" = 405 ] || { echo "tuner clip accepted DELETE ($code)" >&2; exit 1; }
# Keep files a tuner peak into the wake training clips, as a real wake or a near miss.
python3 -c 'import struct,sys;n=320;sys.stdout.buffer.write(b"RIFF"+struct.pack("<I",36+2*n)+b"WAVEfmt "+struct.pack("<IHHIIHH",16,1,1,16000,32000,2,16)+b"data"+struct.pack("<I",2*n)+struct.pack("<%dh"%n,*range(n)))' >"$tuner_dir/wake-997.wav"
kept=$(curl -fsS -X POST "$URL/api/v1/tuner/clips/wake-997/keep" -H "$CSRF" -H 'Content-Type: application/json' --data '{"kind":"wake"}')
kept_id=$(printf '%s' "$kept" | jq -er 'select(.data.kind == "wake") | .data.id')
case "$kept_id" in wake-*) ;; *) echo "kept tuner clip has id $kept_id" >&2; exit 1 ;; esac
[ "$(stat -c %s "$voice_dir/$kept_id.wav")" = 684 ] || { echo "kept tuner clip is not in the wake clip store" >&2; exit 1; }
curl -fsS -X POST "$URL/api/v1/tuner/clips/wake-997/keep" -H "$CSRF" | jq -e '.data.kind == "near"' >/dev/null
for body in '{"kind":"pos"}' '{"kind":1}' '[1]'; do
    code=$(curl -sS -o /dev/null -w '%{http_code}' -X POST "$URL/api/v1/tuner/clips/wake-997/keep" -H "$CSRF" -H 'Content-Type: application/json' --data "$body")
    [ "$code" = 400 ] || { echo "tuner keep accepted $body ($code)" >&2; exit 1; }
done
code=$(curl -sS -o /dev/null -w '%{http_code}' -X POST "$URL/api/v1/tuner/clips/wake-996/keep" -H "$CSRF")
[ "$code" = 404 ] || { echo "tuner keep of a missing clip returned $code" >&2; exit 1; }
code=$(curl -sS -o /dev/null -w '%{http_code}' -X POST "$URL/api/v1/tuner/clips/wake-997/keep")
[ "$code" = 403 ] || { echo "tuner keep accepted a request without CSRF ($code)" >&2; exit 1; }
code=$(curl -sS -o /dev/null -w '%{http_code}' "$URL/api/v1/tuner/clips/wake-997/keep")
[ "$code" = 405 ] || { echo "tuner keep accepted GET ($code)" >&2; exit 1; }
curl -fsS -X DELETE "$URL/api/v1/voice/clips/$kept_id" -H "$CSRF" >/dev/null
# Clear deletes every clip, including ones it did not record itself.
code=$(curl -sS -o /dev/null -w '%{http_code}' -X GET "$URL/api/v1/tuner/clear")
[ "$code" = 405 ] || { echo "tuner clear accepted GET ($code)" >&2; exit 1; }
curl -fsS -X POST "$URL/api/v1/tuner/clear" -H "$CSRF" | jq -e '.data.cleared == true' >/dev/null
[ ! -e "$tuner_dir/wake-999.wav" ] || { echo "tuner clear left a clip behind" >&2; exit 1; }
curl -fsS -X PUT "$URL/api/v1/wake-word" -H "$CSRF" -H 'Content-Type: application/json' --data "{\"sensitivity\":$wake_before}" >/dev/null
curl -fsS -X PUT "$URL/api/v1/tuner/stop" -H "$CSRF" -H 'Content-Type: application/json' --data '{"threshold":0.85}' | jq -e '.data.sensitivity == 50' >/dev/null
echo 'api: ok'
