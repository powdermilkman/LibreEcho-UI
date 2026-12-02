#!/usr/bin/env python3
"""Owner switches for the ESPHome satellite options: GET/PUT /api/v1/home-assistant/options.

A save writes only the named esphome_* keys, keeps the others and every unrelated setting, and sends
SIGHUP to the satellite only when the pidfile names the trusted daemon. Mock backend, loopback only."""
import json
import os
from pathlib import Path
import signal
import socket
import subprocess
import sys
import tempfile
import time
import urllib.error
import urllib.request

ROOT = Path(__file__).resolve().parents[1]
SCRATCH = Path(os.environ.get("TMPDIR", ROOT / "build"))
SCRATCH.mkdir(parents=True, exist_ok=True)
KEY = "AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA="  # explicit, public test fixture
NAMES = ("server_wake", "bluetooth_proxy", "speech_text_sensors", "room_level_sensor")
# Stands in for libreecho-esphomed: writes the status the web daemon binds identity to, counts SIGHUPs.
DAEMON = r"""
import json, os, signal, sys, time
status, marker = sys.argv[1], sys.argv[2]
count = [0]
def hup(*_):
    count[0] += 1
    open(marker, "w").write(str(count[0]))
signal.signal(signal.SIGHUP, hup)
stat = open("/proc/self/stat").read()
start = stat[stat.rindex(")") + 2:].split()[19]
boot = open("/proc/sys/kernel/random/boot_id").read().strip()
open(status + ".tmp", "w").write(json.dumps({"pid": os.getpid(), "start_time": start, "boot_id": boot}))
os.rename(status + ".tmp", status)
while True:
    time.sleep(0.05)
"""
with tempfile.TemporaryDirectory(prefix="test-ha-options-", dir=SCRATCH) as directory:
    fixture = Path(directory)
    config = fixture / "config.json"
    config.write_text(json.dumps({"voice_pipeline_mode": "local", "integrations": 0,
                                  "esphome_noise_key": KEY, "esphome_active_wake_word": "alexa_v0.1",
                                  "wake_word": "HeyJarvis", "wake_sensitivity": 55,
                                  "esphome_room_level_sensor": True}))
    config.chmod(0o600)
    pidfile, status_file, marker = fixture / "esphomed.pid", fixture / "status.json", fixture / "hup"
    python = os.path.realpath(sys.executable)
    with socket.socket() as sock:
        sock.bind(("127.0.0.1", 0))
        port = sock.getsockname()[1]
    base = "http://127.0.0.1:" + str(port)
    env = dict(os.environ, LIBREECHO_ESPHOMED_PIDFILE=str(pidfile),
               LIBREECHO_ESPHOME_STATUS_FILE=str(status_file), LIBREECHO_ESPHOMED_DAEMON=python)
    daemon = None
    with (fixture / "server.log").open("w") as log:
        server = subprocess.Popen([os.environ.get("LIBREECHO_WEB_BIN", str(ROOT / "build/libreecho-web")), "--backend", "mock",
                                   "--mock-config", str(ROOT / "config/mock-state.json"),
                                   "--config", str(config), "--web-root", str(ROOT / "web"),
                                   "--listen", "127.0.0.1:" + str(port), "--seed", "42", "--dev-controls"],
                                  cwd=ROOT, env=env, stdout=log, stderr=log)
        try:
            csrf = ""
            def request(path, body=None, method=None, authorized=True, raw=None):
                data = raw if raw is not None else (json.dumps(body).encode() if body is not None else None)
                headers = {"Content-Type": "application/json"}
                if csrf and authorized:
                    headers["X-LibreEcho-CSRF"] = csrf
                req = urllib.request.Request(base + "/api/v1" + path, data=data, headers=headers,
                                             method=method or ("PUT" if data else "GET"))
                try:
                    with urllib.request.urlopen(req, timeout=3) as result:
                        return result.status, json.loads(result.read())
                except urllib.error.HTTPError as error:
                    return error.code, json.loads(error.read())
            for attempt in range(60):
                if server.poll() is not None:
                    raise RuntimeError("mock server exited during startup")
                try:
                    code, result = request("/config")
                    if code == 200:
                        csrf = result["data"]["csrf_token"]
                        break
                except urllib.error.URLError:
                    time.sleep(0.05)
            else:
                raise RuntimeError("mock HTTP server did not become ready")
            path = "/home-assistant/options"
            # Stored values are reported; an absent key reads as off.
            code, result = request(path)
            assert code == 200 and result["ok"], result
            assert result["data"] == {"server_wake": False, "bluetooth_proxy": False, "speech_text_sensors": False,
                                      "room_level_sensor": True, "sound_activity_sensor": False,
                                      "voice_heard_sensor": False, "sound_events": False, "reloaded": False}, result
            # Method, CSRF and validation gates; none of them changes the file.
            before = config.read_text()
            assert request(path, {}, method="POST")[0] == 405
            assert request(path, {"server_wake": True}, authorized=False)[0] == 403
            for bad in (b"{}", b'{"unknown":true}', b'{"server_wake":1}', b'{"bluetooth_proxy":"true"}',
                        b'{"server_wake":true,"server_wake":false}', b'{"room_level_sensor":null}', b"[true]",
                        b'{"server_wake":true,"speech_text_sensors":"yes"}'):
                code, result = request(path, raw=bad)
                assert code == 400 and result["ok"] is False and result["data"] is None, (bad, code, result)
            assert config.read_text() == before
            # One key changes only that key; an unrelated save afterwards keeps all four.
            code, result = request(path, {"bluetooth_proxy": True})
            assert code == 200 and result["data"]["bluetooth_proxy"] is True and result["data"]["reloaded"] is False, result
            stored = json.loads(config.read_text())
            assert stored["esphome_bluetooth_proxy"] is True and stored["esphome_room_level_sensor"] is True
            assert "esphome_server_wake" not in stored and "esphome_speech_text_sensors" not in stored
            assert stored["esphome_noise_key"] == KEY and stored["esphome_active_wake_word"] == "alexa_v0.1"
            assert stored["wake_word"] == "HeyJarvis" and stored["wake_sensitivity"] == 55
            code, result = request(path, {"server_wake": True, "speech_text_sensors": True, "room_level_sensor": False})
            assert code == 200, result
            want = {"server_wake": True, "bluetooth_proxy": True, "speech_text_sensors": True, "room_level_sensor": False}
            assert {name: result["data"][name] for name in NAMES} == want, result
            for enabled in (True, False):
                assert request("/integrations/mqtt", {"enabled": enabled})[0] == 200
                stored = json.loads(config.read_text())
                assert {name: stored["esphome_" + name] for name in NAMES} == want, stored
            assert {name: request(path)[1]["data"][name] for name in NAMES} == want
            # The sensors added later sit in the same list; sound_events keeps soundd's unprefixed key.
            code, result = request(path, {"sound_activity_sensor": True, "voice_heard_sensor": True, "sound_events": True})
            assert code == 200, result
            assert (result["data"]["sound_activity_sensor"], result["data"]["voice_heard_sensor"], result["data"]["sound_events"]) == (True, True, True), result
            stored = json.loads(config.read_text())
            assert stored["esphome_sound_activity_sensor"] is True and stored["esphome_voice_heard_sensor"] is True
            assert stored["sound_events"] is True and "esphome_sound_events" not in stored
            assert {name: stored["esphome_" + name] for name in NAMES} == want, stored
            assert config.stat().st_mode & 0o777 == 0o600
            # The key never appears in the options document.
            assert KEY not in json.dumps(request(path)[1])
            # A pidfile naming some other program is never signalled.
            sleeper = subprocess.Popen(["sleep", "30"])
            try:
                pidfile.write_text(str(sleeper.pid) + "\n")
                code, result = request(path, {"server_wake": False})
                assert code == 200 and result["data"]["reloaded"] is False, result
                time.sleep(0.2)
                assert sleeper.poll() is None, "an unrelated process was signalled"
            finally:
                sleeper.kill()
                sleeper.wait()
            # The trusted daemon is asked to reload exactly once per save.
            daemon = subprocess.Popen([python, "-c", DAEMON, str(status_file), str(marker)])
            for attempt in range(100):
                if status_file.exists():
                    break
                time.sleep(0.05)
            else:
                raise RuntimeError("fixture daemon did not write its status")
            pidfile.write_text(str(daemon.pid) + "\n")
            code, result = request(path, {"server_wake": True})
            assert code == 200 and result["data"]["server_wake"] is True and result["data"]["reloaded"] is True, result
            for attempt in range(100):
                if marker.exists() and marker.read_text() == "1":
                    break
                time.sleep(0.05)
            else:
                raise RuntimeError("the satellite was not asked to reload")
            # A read never reloads.
            assert request(path)[1]["data"]["reloaded"] is False
            time.sleep(0.2)
            assert marker.read_text() == "1"
        finally:
            for process in (daemon, server):
                if process is None:
                    continue
                process.send_signal(signal.SIGTERM)
                try:
                    process.wait(timeout=3)
                except subprocess.TimeoutExpired:
                    process.kill()
                    process.wait()
print("test_home_assistant_options_http: ok")
