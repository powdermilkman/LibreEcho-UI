#!/bin/sh
# Owner-staged wake model selection in init/libreecho-waked.init: a valid
# selection runs the stock detector against it, and every kind of bad
# selection, including one that fails to load, falls back to the stock model.
set -eu

T=$(mktemp -d /tmp/libreecho-waked-init-XXXXXX)
INIT=$(pwd)/init/libreecho-waked.init
cleanup() {
    if [ -s "$T/waked.pid" ]; then kill "$(cat "$T/waked.pid")" 2>/dev/null || true; fi
    rm -rf "$T"
}
trap cleanup EXIT

mkdir -p "$T/bin" "$T/root/usr/local/sbin" "$T/models"
STOCK=$T/root/usr/local/share/libreecho/wakeword
STOCK_WORD=$STOCK/alexa
# word <dir> <name>: the microWakeWord pair the contract expects.
word() {
    mkdir -p "$1"
    echo tflite >"$1/$2.tflite"
    echo json >"$1/$2.json"
}
word "$STOCK_WORD" alexa
word "$STOCK/vad" vad
: >"$T/payload"
printf '#!/bin/sh\nexit 0\n' >"$T/bin/mount"
cp "$T/bin/mount" "$T/bin/umount"
cat >"$T/bin/start-stop-daemon" <<'EOF'
#!/bin/sh
mode=; pidfile=; daemon=
while [ "$#" -gt 0 ]; do
    case "$1" in
        -S) mode=start ;; -K) mode=stop ;;
        -p) pidfile=$2; shift ;; -x) daemon=$2; shift ;;
        -R) shift ;; --) shift; break ;;
    esac
    shift
done
if [ "$mode" = stop ]; then
    kill "$(cat "$pidfile")" 2>/dev/null || true
    exit 0
fi
"$daemon" "$@" </dev/null >/dev/null 2>&1 &
echo "$!" >"$pidfile"
EOF
# Records its arguments; a model directory named bad-load fails like an
# unloadable model does, by exiting at startup.
cat >"$T/root/usr/local/sbin/libreecho-waked" <<EOF
#!/bin/sh
echo "\$*" >>"$T/args"
case "\$*" in *"/bad-load "*) exit 1 ;; esac
exec sleep 20
EOF
chmod +x "$T/bin/"* "$T/root/usr/local/sbin/libreecho-waked"
python3 -c 'import socket,sys; socket.socket(socket.AF_UNIX).bind(sys.argv[1])' "$T/mic.sock"

run() {
    PATH="$T/bin:$PATH" PAYLOAD="$T/payload" RUNTIME_ROOT="$T/root" \
    PIDFILE="$T/waked.pid" LOGFILE="$T/waked.log" SOCKET="$T/wake.sock" \
    MIC_SOCKET="$T/mic.sock" REFERENCE_SOCKET="$T/ref.sock" \
    VAD_FLOOR_FILE="$T/none" AEC_FILE="$T/none" DUMP_FILE="$T/none" \
    WAKE_MODEL_FILE="$T/wake-model" WAKE_MODEL_BASE="$T/models" \
    WAKE_SECOND_FILE="$T/wake-second" \
    WAKE_MODEL_SETTLE_SECONDS=1 timeout 20 sh "$INIT" "$1" 2>>"$T/stderr"
}

# The fake start-stop-daemon backgrounds the daemon, which writes its argv a
# moment later; wait for that many records instead of racing it. A start that
# falls back on the stock model adds a second record after its settle delay.
wait_args() {
    need=${1:-1}
    count=0
    while [ "$(wc -l <"$T/args")" -lt "$need" ] && [ "$count" -lt 100 ]; do
        sleep 0.1
        count=$((count + 1))
    done
}

# expect <case> <model-dir> [<model-dir> ...]: each start's --model-dir, in order.
expect() {
    name=$1; shift
    : >"$T/args"
    run start
    wait_args "$#"
    count=0
    for dir in "$@"; do
        count=$((count + 1))
        line=$(sed -n "${count}p" "$T/args")
        case "$line" in
            *"--model-dir $dir "*) ;;
            *) echo "FAIL $name: start $count used: $line" >&2; cat "$T/stderr" >&2; exit 1 ;;
        esac
    done
    [ "$(wc -l <"$T/args")" -eq "$count" ] || {
        echo "FAIL $name: expected $count start(s)" >&2; cat "$T/args" >&2; exit 1; }
    run status >/dev/null || { echo "FAIL $name: waked not running" >&2; exit 1; }
    run stop
    echo "waked init: $name"
}

expect "no selection runs the stock model" "$STOCK_WORD"
[ ! -e "$T/models/vad" ] || { echo "FAIL: VAD seeded without an owner model" >&2; exit 1; }

word "$T/models/mine" mine
echo mine >"$T/wake-model"
expect "a staged model is selected" "$T/models/mine"
# The engine takes the shared VAD model from the selected word's parent.
[ -f "$T/models/vad/vad.tflite" ] && [ -f "$T/models/vad/vad.json" ] || {
    echo "FAIL: the owner VAD model was not seeded" >&2; exit 1; }
rm -rf "$T/models/vad"

echo "../mine" >"$T/wake-model"
expect "a path-like model name falls back to stock" "$STOCK_WORD"

word "$T/models/partial" partial
rm "$T/models/partial/partial.tflite"
echo partial >"$T/wake-model"
expect "an incomplete model falls back to stock" "$STOCK_WORD"

word "$T/models/linked" linked
rm "$T/models/linked/linked.tflite"
ln -s "$STOCK_WORD/alexa.tflite" "$T/models/linked/linked.tflite"
echo linked >"$T/wake-model"
expect "a symlinked model file falls back to stock" "$STOCK_WORD"

# A half-seeded owner VAD copy is completed from the payload, so an
# interrupted first run does not strand the owner model.
mkdir -p "$T/models/vad"
echo stale >"$T/models/vad/vad.tflite"
echo mine >"$T/wake-model"
expect "a partial owner VAD copy is refreshed" "$T/models/mine"
[ -f "$T/models/vad/vad.json" ] || { echo "FAIL: the VAD manifest was not seeded" >&2; exit 1; }
rm -rf "$T/models/vad"

word "$T/models/bad-load" bad-load
echo bad-load >"$T/wake-model"
expect "a model that fails to load restarts on stock" "$T/models/bad-load" "$STOCK_WORD"
grep -q "owner-staged model failed to start; using stock model" "$T/stderr"

# expect_second <case> <folder-or-empty>: the last start's --second-model-dir,
# or none when empty. The second word never changes the primary model.
expect_second() {
    name=$1; folder=$2
    : >"$T/args"
    run start
    wait_args 1
    line=$(tail -n 1 "$T/args")
    if [ -n "$folder" ]; then
        case "$line" in
            *"--second-model-dir $folder"*) ;;
            *) echo "FAIL $name: $line" >&2; cat "$T/stderr" >&2; exit 1 ;;
        esac
    else
        case "$line" in
            *--second-model-dir*) echo "FAIL $name: $line" >&2; exit 1 ;;
        esac
    fi
    run stop
    echo "waked init: $name"
}

rm -f "$T/wake-model"
rm -f "$T/wake-second"
expect_second "no second word file runs one word" ""
echo mine >"$T/wake-second"
expect_second "a staged folder is the second word" "$T/models/mine"
echo "../mine" >"$T/wake-second"
expect_second "a path-like second word is ignored" ""
word "$T/models/linked" linked
rm "$T/models/linked/linked.tflite"
ln -s "$STOCK_WORD/alexa.tflite" "$T/models/linked/linked.tflite"
echo linked >"$T/wake-second"
expect_second "a second word with a symlinked model is ignored" ""
echo missing >"$T/wake-second"
expect_second "a second word with no folder is ignored" ""

# A default owner word in the payload is copied and selected once, and an
# owner's later choice (stock, or another word) is kept on the next start.
rm -f "$T/wake-model" "$T/wake-second"
rm -rf "$T/models/hey_test"
word "$STOCK/hey_test" hey_test
run_seed() { WAKE_MODEL_DEFAULT_NAME=hey_test WAKE_MODEL_DEFAULT_SEEDED="$T/seeded" run "$1"; }
: >"$T/args"; run_seed start; wait_args 1
case "$(tail -n 1 "$T/args")" in *"--model-dir $T/models/hey_test "*) ;; *)
    echo "FAIL: the default owner word was not selected" >&2; cat "$T/args" "$T/stderr" >&2; exit 1 ;; esac
[ "$(cat "$T/wake-model")" = hey_test ] && [ -e "$T/seeded" ] || {
    echo "FAIL: default seeding did not record its choice" >&2; exit 1; }
run_seed stop
echo "waked init: the image's default owner word is selected on first start"
rm -f "$T/wake-model"
: >"$T/args"; run_seed start; wait_args 1
case "$(tail -n 1 "$T/args")" in *"--model-dir $STOCK_WORD "*) ;; *)
    echo "FAIL: returning to stock was overridden by the default word" >&2; exit 1 ;; esac
run_seed stop
echo "waked init: an owner's return to stock is kept"
rm -f "$T/seeded" "$T/wake-model"; rm -rf "$T/models/hey_test"
echo mine >"$T/wake-model"
: >"$T/args"; run_seed start; wait_args 1
case "$(tail -n 1 "$T/args")" in *"--model-dir $T/models/mine "*) ;; *)
    echo "FAIL: the default word replaced the owner's selection" >&2; exit 1 ;; esac
[ -f "$T/models/hey_test/hey_test.tflite" ] || { echo "FAIL: default word not copied" >&2; exit 1; }
run_seed stop
echo "waked init: an existing selection is kept and the default word is still offered"

# A newer image's copy of the default word replaces an untouched seeded copy,
# never one the owner changed. A pre-digest (empty) marker refreshes only the
# manifest, and only when the model file is still the payload's.
rm -f "$T/seeded" "$T/wake-model"; rm -rf "$T/models/hey_test"
: >"$T/args"; run_seed start; wait_args 1; run_seed stop
[ -s "$T/seeded" ] || { echo "FAIL: seeding recorded no digests" >&2; exit 1; }
echo json-v2 >"$STOCK/hey_test/hey_test.json"
: >"$T/args"; run_seed start; wait_args 1; run_seed stop
[ "$(cat "$T/models/hey_test/hey_test.json")" = json-v2 ] || {
    echo "FAIL: an untouched default word did not follow the image" >&2; exit 1; }
echo owner-tuned >"$T/models/hey_test/hey_test.json"
echo json-v3 >"$STOCK/hey_test/hey_test.json"
: >"$T/args"; run_seed start; wait_args 1; run_seed stop
[ "$(cat "$T/models/hey_test/hey_test.json")" = owner-tuned ] || {
    echo "FAIL: the image overwrote the owner's copy of the default word" >&2; exit 1; }
echo "waked init: a newer default word replaces only an untouched copy"
echo json >"$T/models/hey_test/hey_test.json"; : >"$T/seeded"
: >"$T/args"; run_seed start; wait_args 1; run_seed stop
[ "$(cat "$T/models/hey_test/hey_test.json")" = json-v3 ] && [ -s "$T/seeded" ] || {
    echo "FAIL: an old seeded copy did not take the image's manifest" >&2; exit 1; }
echo owner-model >"$T/models/hey_test/hey_test.tflite"; echo json >"$T/models/hey_test/hey_test.json"; : >"$T/seeded"
: >"$T/args"; run_seed start; wait_args 1; run_seed stop
[ "$(cat "$T/models/hey_test/hey_test.json")" = json ] || {
    echo "FAIL: an old marker refreshed a manifest beside the owner's model" >&2; exit 1; }
echo "waked init: an old seeded copy takes only a corrected manifest"
rm -rf "$STOCK/hey_test"
