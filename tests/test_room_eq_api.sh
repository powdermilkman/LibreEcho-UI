#!/bin/sh
# Room equaliser through the HTTP API (mock backend): GET shape and sweep
# contract, PUT filters and the switch, rounding to the stored steps,
# validation (nothing changes on a 400), and the sweep start/stop. Leaves the
# room equaliser off with no filters.
set -eu
URL=${LIBREECHO_TEST_URL:-http://127.0.0.1:18082}
OUT=${TMPDIR:-/tmp}/le-room-eq.out
CSRF="X-LibreEcho-CSRF: $(curl -fsS "$URL/api/v1/config" | jq -r '.data.csrf_token')"
put(){ curl -fsS -X PUT "$URL/api/v1/audio/room" -H "$CSRF" -H 'Content-Type: application/json' --data "$1"; }
code_of(){ curl -sS -o "$OUT" -w '%{http_code}' -X PUT "$URL/api/v1/audio/room" -H "$CSRF" -H 'Content-Type: application/json' --data "$1"; }
state(){ curl -fsS "$URL/api/v1/audio/room" | jq -c '.data | {enabled, active, filters}'; }
fail(){ echo "room eq api: $*" >&2; exit 1; }

curl -fsS "$URL/api/v1/audio/room" | jq -e '.ok and .data.enabled == false and .data.active == false and .data.filters == [] and
    .data.max_filters == 8 and .data.sweep == {"playing":false,"start_hz":20,"end_hz":16000,"sweep_ms":3000,"gap_ms":700,
    "lead_ms":1000,"fade_ms":20,"level_dbfs":-12,"sample_rate":48000,"repeats_default":10,"repeats_max":16} and
    .data.ident == {"tones":8,"slots_max":8,"low_hz":1000,"span_hz":3000,"tone_ms":1500,"fade_ms":50,"level_dbfs":-18}' >/dev/null ||
    fail 'default GET shape'

# Filters, rounded to 0.1 Hz / 0.01 Q / 0.1 dB; not active until enabled.
put '{"filters":[{"frequency":63.04,"q":4.504,"gain_db":-6.46},{"gain_db":-3,"frequency":118.5,"q":2}]}' |
    jq -e '.data.enabled == false and .data.active == false and
        .data.filters == [{"frequency":63.0,"q":4.5,"gain_db":-6.5},{"frequency":118.5,"q":2,"gain_db":-3}]' >/dev/null ||
    fail 'filters rounded and stored'
put '{"enabled":true}' | jq -e '.data.enabled and .data.active and (.data.filters | length) == 2' >/dev/null || fail 'enable keeps filters'
put '{"enabled":false}' | jq -e '(.data.enabled | not) and (.data.active | not) and (.data.filters | length) == 2' >/dev/null ||
    fail 'disable keeps filters'
put '{"enabled":true,"filters":[{"frequency":20,"q":0.3,"gain_db":-15},{"frequency":20000,"q":16,"gain_db":6}]}' |
    jq -e '.data.active and .data.filters == [{"frequency":20.0,"q":0.3,"gain_db":-15.0},{"frequency":20000.0,"q":16,"gain_db":6.0}]' >/dev/null ||
    fail 'range ends'

before=$(state)
for bad in \
    '{}' '[]' '{"enabled":1}' '{"enabled":"true"}' '{"filters":{}}' '{"filters":[1]}' '{"filters":"63,4,-6"}' \
    '{"filters":[{"frequency":19.9,"q":1,"gain_db":-3}]}' '{"filters":[{"frequency":20001,"q":1,"gain_db":-3}]}' \
    '{"filters":[{"frequency":63,"q":0.29,"gain_db":-3}]}' '{"filters":[{"frequency":63,"q":16.1,"gain_db":-3}]}' \
    '{"filters":[{"frequency":63,"q":1,"gain_db":-15.1}]}' '{"filters":[{"frequency":63,"q":1,"gain_db":6.1}]}' \
    '{"filters":[{"frequency":63,"q":1}]}' '{"filters":[{"frequency":63,"q":1,"gain_db":-3,"type":"peak"}]}' \
    '{"filters":[{"frequency":"63","q":1,"gain_db":-3}]}' '{"filters":[{"frequency":0x3f,"q":1,"gain_db":-3}]}' \
    '{"filters":[{"frequency":63,"q":1,"gain_db":-3},]}' '{"filters":[{"frequency":63,"frequency":64,"q":1}]}' \
    '{"filters":[{"frequency":40,"q":1,"gain_db":-1},{"frequency":41,"q":1,"gain_db":-1},{"frequency":42,"q":1,"gain_db":-1},{"frequency":43,"q":1,"gain_db":-1},{"frequency":44,"q":1,"gain_db":-1},{"frequency":45,"q":1,"gain_db":-1},{"frequency":46,"q":1,"gain_db":-1},{"frequency":47,"q":1,"gain_db":-1},{"frequency":48,"q":1,"gain_db":-1}]}' \
    '{"enabled":true,"enabled":false}' '{"enabled":true,"other":1}'; do
    code=$(code_of "$bad")
    [ "$code" = 400 ] || fail "accepted $bad ($code)"
    jq -e '.ok == false and .error.code == "invalid_request"' "$OUT" >/dev/null || fail "error envelope for $bad"
done
[ "$(state)" = "$before" ] || fail "a rejected request changed the state: $(state)"

# The calibration sweep.
post_sweep(){ curl -sS -o "$OUT" -w '%{http_code}' -X POST "$URL/api/v1/audio/room/sweep" -H "$CSRF" -H 'Content-Type: application/json' --data "$1"; }
[ "$(post_sweep '{"repeats":3}')" = 200 ] && jq -e '.data == {"playing":true,"repeats":3}' "$OUT" >/dev/null || fail 'sweep start'
curl -fsS "$URL/api/v1/audio/room" | jq -e '.data.sweep.playing' >/dev/null || fail 'sweep reported playing'
for bad in '{"repeats":0}' '{"repeats":17}' '{"repeats":"3"}' '{"repeats":2.5}'; do
    [ "$(post_sweep "$bad")" = 400 ] || fail "sweep accepted $bad"
done
curl -fsS -X DELETE "$URL/api/v1/audio/room/sweep" -H "$CSRF" | jq -e '.data.playing == false' >/dev/null || fail 'sweep stop'
curl -fsS "$URL/api/v1/audio/room" | jq -e '.data.sweep.playing == false' >/dev/null || fail 'sweep reported stopped'
[ "$(curl -sS -o /dev/null -w '%{http_code}' -X PATCH "$URL/api/v1/audio/room" -H "$CSRF")" = 405 ] || fail 'PATCH not 405'

# The identifying chord.
post_ident(){ curl -sS -o "$OUT" -w '%{http_code}' -X POST "$URL/api/v1/audio/room/ident" -H "$CSRF" -H 'Content-Type: application/json' --data "$1"; }
[ "$(post_ident '{"slot":2,"slots":3}')" = 200 ] && jq -e '.data == {"playing":true,"slot":2,"slots":3}' "$OUT" >/dev/null || fail 'ident'
[ "$(post_ident '{"slot":0,"slots":1}')" = 200 ] || fail 'ident single Echo'
for bad in '{}' '{"slot":0}' '{"slots":2}' '{"slot":2,"slots":2}' '{"slot":0,"slots":9}' '{"slot":-1,"slots":2}' \
    '{"slot":"0","slots":2}' '{"slot":0.5,"slots":2}'; do
    [ "$(post_ident "$bad")" = 400 ] || fail "ident accepted $bad"
done
[ "$(curl -sS -o /dev/null -w '%{http_code}' -X GET "$URL/api/v1/audio/room/ident")" = 405 ] || fail 'ident GET not 405'
[ "$(curl -sS -o /dev/null -w '%{http_code}' -X POST "$URL/api/v1/audio/room/ident" --data '{"slot":0,"slots":1}')" = 403 ] ||
    fail 'ident without CSRF not refused'
[ "$(curl -sS -o /dev/null -w '%{http_code}' -X POST "$URL/api/v1/audio/room/sweep")" = 403 ] || fail 'sweep without CSRF not refused'

put '{"enabled":false,"filters":[]}' | jq -e '.data == {"enabled":false,"active":false,"filters":[]} or (.data.enabled == false and .data.filters == [])' >/dev/null ||
    fail 'cleared'
echo "room eq api: ok"
