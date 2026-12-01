#!/bin/sh
# timerd holds waked's stop word while a timer rings, so a bare "stop" can end
# it, and lets go once nothing rings. Stand-in audiod and waked record every
# command; nothing touches ALSA or a microphone.
set -eu

WD=./build/libreecho-timerd
[ -x "$WD" ] || { echo "timerd not built"; exit 1; }

dir=$(mktemp -d)
sock="$dir/timer.sock"
cleanup() {
    for p in timerd audio wake; do
        [ -f "$dir/$p.pid" ] && kill "$(cat "$dir/$p.pid")" 2>/dev/null || true
    done
    rm -rf "$dir"
}
trap cleanup EXIT INT TERM

# A recorder that answers ok to every command on one socket.
recorder() { # recorder <name>
    : > "$dir/$1.calls"
    python3 - "$dir/$1.sock" "$dir/$1.calls" <<'PY' >"$dir/$1.log" 2>&1 &
import json, socket, sys
path, calls = sys.argv[1:3]
server = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
server.bind(path); server.listen(8); server.settimeout(60)
while True:
    try:
        conn, _ = server.accept()
    except socket.timeout:
        break
    conn.settimeout(2)
    data = b""
    try:
        while b"\n" not in data:
            chunk = conn.recv(4096)
            if not chunk:
                break
            data += chunk
        if data:
            req = json.loads(data.split(b"\n", 1)[0])
            with open(calls, "a") as f:
                f.write(req["cmd"] + " " + json.dumps(req.get("args", {}), sort_keys=True) + "\n")
            conn.sendall((json.dumps({"v": 1, "id": req.get("id", 0), "ok": True, "data": {}}) + "\n").encode())
    except (socket.timeout, ConnectionError):
        pass
    conn.close()
PY
    echo $! > "$dir/$1.pid"
    waited=0
    while [ ! -S "$dir/$1.sock" ] && [ "$waited" -lt 50 ]; do sleep 0.1; waited=$((waited+1)); done
    [ -S "$dir/$1.sock" ] || { echo "FAIL: stand-in $1 did not start"; cat "$dir/$1.log"; exit 1; }
}
recorder audio
recorder wake

call() {
    python3 - "$sock" "$1" "$2" <<'PY'
import json, socket, sys
sock, cmd, args = sys.argv[1], sys.argv[2], sys.argv[3]
s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
s.settimeout(5); s.connect(sock)
s.sendall((json.dumps({"v": 1, "id": 1, "cmd": cmd, "args": json.loads(args)}) + "\n").encode())
print(s.recv(65536).decode().strip())
s.close()
PY
}

"$WD" --foreground --socket "$sock" --state "$dir/timers" --audio-socket "$dir/audio.sock" \
    --wake-socket "$dir/wake.sock" >>"$dir/timerd.log" 2>&1 &
echo $! > "$dir/timerd.pid"
waited=0
while [ ! -S "$sock" ] && [ "$waited" -lt 50 ]; do sleep 0.1; waited=$((waited+1)); done
[ -S "$sock" ] || { echo "FAIL: timerd did not start"; cat "$dir/timerd.log"; exit 1; }

HOLD='set_stop {"active": true, "owner": "timer"}'
FREE='set_stop {"active": false, "owner": "timer"}'

# --- nothing rings: nothing is held ---------------------------------------
call add '{"seconds":30,"label":"pending"}' >/dev/null
sleep 1
[ ! -s "$dir/wake.calls" ] || { echo "FAIL: a pending timer held the stop word"; cat "$dir/wake.calls"; exit 1; }
echo "  a pending timer does not hold the stop word: ok"

# --- ringing holds it, and dismissal lets go -------------------------------
call add '{"seconds":1,"label":"tea"}' >/dev/null
sleep 2
[ "$(head -n 1 "$dir/wake.calls")" = "$HOLD" ] || { echo "FAIL: ringing did not hold the stop word"; cat "$dir/wake.calls"; exit 1; }
[ "$(grep -c '^set_stop' "$dir/wake.calls")" -eq 1 ] || { echo "FAIL: the hold was re-sent before it needed renewing"; cat "$dir/wake.calls"; exit 1; }
call dismiss_all '{}' >/dev/null
sleep 1
[ "$(tail -n 1 "$dir/wake.calls")" = "$FREE" ] || { echo "FAIL: dismissal did not release the stop word"; cat "$dir/wake.calls"; exit 1; }
echo "  a ringing timer holds the stop word until it is dismissed: ok"
