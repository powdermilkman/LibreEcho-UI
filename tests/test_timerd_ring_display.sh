#!/bin/sh
# timerd shows the soonest timer on the light ring (ledd "timer" command):
# a countdown for local and Home Assistant timers, a ringing pulse, frozen when
# HA pauses, and cleared when nothing is left. Stand-in audiod and ledd record
# every command; nothing touches ALSA or the LEDs.
set -eu

WD=./build/libreecho-timerd
[ -x "$WD" ] || { echo "timerd not built"; exit 1; }

dir=$(mktemp -d)
sock="$dir/timer.sock"
calls="$dir/calls"
: > "$calls"

cleanup() {
    for p in timerd audio led; do
        [ -f "$dir/$p.pid" ] && kill "$(cat "$dir/$p.pid")" 2>/dev/null || true
    done
    rm -rf "$dir"
}
trap cleanup EXIT INT TERM

stand_in() { # stand_in <name> : records "<name> <cmd> <args>" lines
    python3 - "$dir/$1.sock" "$calls" "$1" <<'PY' >"$dir/$1.log" 2>&1 &
import json, socket, sys
path, calls, name = sys.argv[1:4]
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
                f.write(name + " " + req["cmd"] + " " + json.dumps(req.get("args", {}), sort_keys=True) + "\n")
            conn.sendall((json.dumps({"v": 1, "id": req.get("id", 0), "ok": True, "data": {"custom": False}}) + "\n").encode())
    except (socket.timeout, ConnectionError):
        pass
    conn.close()
PY
    echo $! > "$dir/$1.pid"
    waited=0
    while [ ! -S "$dir/$1.sock" ] && [ "$waited" -lt 50 ]; do sleep 0.1; waited=$((waited+1)); done
    [ -S "$dir/$1.sock" ] || { echo "FAIL: stand-in $1 did not start"; exit 1; }
}
stand_in audio
stand_in led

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

last_led() { grep '^led timer ' "$calls" | tail -1 | cut -d' ' -f3-; }
expect_led() { # expect_led <python condition on a = args dict> <message>
    waited=0
    while [ "$waited" -lt 30 ]; do
        line=$(last_led)
        if [ -n "$line" ] && python3 -c "import json,sys; a=json.loads(sys.argv[1]); sys.exit(0 if ($1) else 1)" "$line"; then return 0; fi
        sleep 0.1; waited=$((waited+1))
    done
    echo "FAIL: $2"; cat "$calls"; cat "$dir/timerd.log"; exit 1
}

"$WD" --foreground --socket "$sock" --state "$dir/timers" --audio-socket "$dir/audio.sock" \
    --led-socket "$dir/led.sock" >>"$dir/timerd.log" 2>&1 &
echo $! > "$dir/timerd.pid"
waited=0
while [ ! -S "$sock" ] && [ "$waited" -lt 50 ]; do sleep 0.1; waited=$((waited+1)); done
[ -S "$sock" ] || { echo "FAIL: timerd did not start"; cat "$dir/timerd.log"; exit 1; }

sleep 0.3
if grep -q '^led timer' "$calls"; then echo "FAIL: ring touched with no timers"; cat "$calls"; exit 1; fi

# --- a local countdown shows its full length --------------------------------
call add '{"seconds":600,"label":"pasta"}' >/dev/null
expect_led 'a["active"] and a["total_ms"]==600000 and 598000<=a["remaining_ms"]<=600000 and not a["paused"]' "local countdown not shown"
echo "  local countdown shown on the ring: ok"

# --- a sooner Home Assistant timer takes over; HA's totals are used ---------
call remote_event '{"event_type":0,"timer_id":"ha-1","name":"tea","total_seconds":300,"seconds_left":120,"is_active":true}' >/dev/null
expect_led 'a["total_ms"]==300000 and 118000<=a["remaining_ms"]<=120000' "sooner HA timer not shown"
echo "  soonest timer wins, HA total and time left: ok"

# --- paused: HA's timer is frozen, so the running local one shows -----------
call remote_event '{"event_type":1,"timer_id":"ha-1","name":"tea","total_seconds":300,"seconds_left":100,"is_active":false}' >/dev/null
expect_led 'a["total_ms"]==600000 and not a["paused"]' "a running timer should be shown before a paused one"
call cancel_all '{}' >/dev/null
expect_led 'a["total_ms"]==300000 and a["paused"] and a["remaining_ms"]==100000' "paused HA timer not shown frozen"
echo "  paused timer shown frozen only when nothing runs: ok"

# --- finished: the ring pulses until dismissed, then clears -----------------
call remote_event '{"event_type":3,"timer_id":"ha-1","name":"tea","total_seconds":300,"seconds_left":0,"is_active":false}' >/dev/null
expect_led 'a.get("ringing") is True' "ringing timer not shown"
call dismiss '{}' >/dev/null
expect_led 'a["active"] is False' "ring not cleared after dismiss"
echo "  ringing pulse and clear on dismiss: ok"

# --- a cancelled HA timer clears the ring ----------------------------------
call remote_event '{"event_type":0,"timer_id":"ha-2","name":"","total_seconds":60,"seconds_left":60,"is_active":true}' >/dev/null
expect_led 'a["active"] and a["total_ms"]==60000' "second HA timer not shown"
call remote_event '{"event_type":2,"timer_id":"ha-2","name":"","total_seconds":60,"seconds_left":50,"is_active":false}' >/dev/null
expect_led 'a["active"] is False' "ring not cleared after HA cancelled the timer"
echo "  HA cancel clears the ring: ok"
echo "timerd ring display: ok"
