#!/bin/sh
# Home Assistant voice transitions, exercised against the live mock server:
#
#   1. Enabling Home Assistant from an off, local-only configuration must
#      clear the persisted local-only requirement in the same transition, so
#      the device never claims network processing is forbidden while
#      libreecho-esphomed streams microphone audio to Home Assistant. The state
#      the privacy endpoint refuses to author must not be reachable by toggling
#      the integration either.
#   2. The mode and the integration bit always move together, and the modes of
#      builds that carried an on-device assistant are rejected.
#   3. The Home Assistant status document must expose the satellite readiness
#      field.
set -eu
URL=${LIBREECHO_TEST_URL:-http://127.0.0.1:18082}
CFG=${LIBREECHO_TEST_CONFIG:-./build/test-suite-config.json}
CSRF="X-LibreEcho-CSRF: $(curl -fsS "$URL/api/v1/config" | jq -r '.data.csrf_token')"
# Preserve the mode this test found so later API tests see the same state.
initial_mode=$(curl -fsS "$URL/api/v1/voice-pipeline" | jq -r '.data.mode')

put() {
    curl -fsS -X PUT "$URL$1" -H "$CSRF" -H 'Content-Type: application/json' --data "$2"
}
status_of() {
    curl -sS -o "${CFG}.ha-transition.out" -w '%{http_code}' \
        -X PUT "$URL$1" -H "$CSRF" -H 'Content-Type: application/json' --data "$2"
}

# --- 1. off + local-only -> enable Home Assistant clears the flag -----------
put /api/v1/voice-pipeline '{"mode":"off"}' >/dev/null
put /api/v1/privacy '{"local_only":true}' >/dev/null
curl -fsS "$URL/api/v1/privacy" | jq -e '.data.local_only == true' >/dev/null

put /api/v1/integrations/home-assistant '{"enabled":true}' >/dev/null
curl -fsS "$URL/api/v1/voice-pipeline" |
    jq -e '.ok and .data.mode == "home-assistant"' >/dev/null
curl -fsS "$URL/api/v1/privacy" | jq -e '.data.local_only == false' >/dev/null
jq -e '.voice_pipeline_mode == "home-assistant" and .privacy_local_only == false and
       (.integrations % 2) == 1' "$CFG" >/dev/null

# The privacy endpoint rejects recreating the contradictory state...
[ "$(status_of /api/v1/privacy '{"local_only":true}')" = 409 ]
# ...and disabling turns voice off.
put /api/v1/integrations/home-assistant '{"enabled":false}' >/dev/null
curl -fsS "$URL/api/v1/voice-pipeline" | jq -e '.data.mode == "off"' >/dev/null
jq -e '.voice_pipeline_mode == "off" and (.integrations % 2) == 0' "$CFG" >/dev/null

# --- 2. a direct selection moves the integration bit with the mode ----------
put /api/v1/voice-pipeline '{"mode":"home-assistant"}' >/dev/null
curl -fsS "$URL/api/v1/voice-pipeline" |
    jq -e '.data.mode == "home-assistant"' >/dev/null
jq -e '.voice_pipeline_mode == "home-assistant" and (.integrations % 2) == 1 and
       (has("voice_pipeline_previous_mode") | not) and
       (has("stt_wyoming_uri") | not) and (has("stt_max_utterance_ms") | not)' "$CFG" >/dev/null
curl -fsS "$URL/api/v1/integrations" |
    jq -e '([.data.items[] | select(.id == "home-assistant") | .enabled] | .[0]) == true' >/dev/null
for gone in local custom; do
    [ "$(status_of /api/v1/voice-pipeline "{\"mode\":\"$gone\"}")" = 400 ]
done
curl -fsS "$URL/api/v1/voice-pipeline" |
    jq -e '.data.mode == "home-assistant"' >/dev/null
put /api/v1/integrations/home-assistant '{"enabled":false}' >/dev/null

# --- 3. Home Assistant status exposes the satellite readiness field ---------
put /api/v1/integrations/home-assistant '{"enabled":true}' >/dev/null
curl -fsS "$URL/api/v1/voice-pipeline" | jq -e \
    '.ok and .data.home_assistant.protocol == "esphome" and
     .data.home_assistant.port == 6053 and
     (.data.home_assistant.connected | type) == "boolean" and
     (.data.home_assistant.ready | type) == "boolean" and
     (.data | has("stt") | not) and (.data | has("tts") | not)' >/dev/null
put /api/v1/integrations/home-assistant '{"enabled":false}' >/dev/null


# --- 4. Non-Home-Assistant integration toggles are persisted (finding disproved)
# The review claimed PUT /api/v1/integrations/<id> only mutates memory for every
# id other than home-assistant, so the toggle reverts on restart. It does not:
# the shared HTTP server persists every successful integration PUT through
# api_persist_configuration() after the handler runs (src/http_server.c), so the
# stored mask changes here too. This pins that behaviour so a second write is
# never added inside after_integration_change (which would double-write and can
# replace the saved configuration's backup).
put /api/v1/integrations/mqtt '{"enabled":true}' >/dev/null
jq -e '(.integrations % 4) >= 2' "$CFG" >/dev/null
curl -fsS "$URL/api/v1/integrations" |
    jq -e '([.data.items[] | select(.id == "mqtt") | .enabled] | .[0]) == true' >/dev/null
put /api/v1/integrations/mqtt '{"enabled":false}' >/dev/null
jq -e '(.integrations % 4) < 2' "$CFG" >/dev/null

# Restore the mode this test found so later API tests start from the same state.
put /api/v1/voice-pipeline "{\"mode\":\"$initial_mode\"}" >/dev/null

printf '%s\n' 'voice pipeline Home Assistant transitions: ok'
