#!/usr/bin/env python3
"""A web save keeps settings it does not own.

esphomed, the sound-event and sensor switches and other writers keep top-level keys in
web-config.json that the web API never names. Saving any setting from the control centre
rewrites the file from the keys the API knows; every other stored key must survive that
save unchanged, including nested values. Mock backend, loopback only."""
import json
import os
from pathlib import Path
import socket
import subprocess
import tempfile
import time
import urllib.error
import urllib.request

ROOT = Path(__file__).resolve().parents[1]
SCRATCH = Path(os.environ.get("TMPDIR", ROOT / "build"))
SCRATCH.mkdir(parents=True, exist_ok=True)
KEY = "AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA="  # explicit, public test fixture
UNOWNED = {
    "esphome_sound_activity_sensor": True,
    "esphome_voice_heard_sensor": True,
    "sound_events": {"smoke_alarm": True, "glass": False},
    "future_feature_level": 7,
    "future_feature_name": "kitchen \"left\"",
}
with tempfile.TemporaryDirectory(prefix="test-config-unowned-", dir=SCRATCH) as directory:
    fixture = Path(directory)
    config = fixture / "config.json"
    config.write_text(json.dumps(dict({"voice_pipeline_mode": "home-assistant", "integrations": 1,
                                       "esphome_noise_key": KEY}, **UNOWNED)))
    config.chmod(0o600)
    with socket.socket() as sock:
        sock.bind(("127.0.0.1", 0))
        port = sock.getsockname()[1]
    base = "http://127.0.0.1:" + str(port)
    with (fixture / "server.log").open("w") as log:
        server = subprocess.Popen([os.environ.get("LIBREECHO_WEB_BIN", str(ROOT / "build/libreecho-web")), "--backend", "mock",
                                   "--mock-config", str(ROOT / "config/mock-state.json"),
                                   "--config", str(config), "--web-root", str(ROOT / "web"),
                                   "--listen", "127.0.0.1:" + str(port), "--seed", "42", "--dev-controls"],
                                  cwd=ROOT, stdout=log, stderr=log)
        try:
            csrf = ""
            def request(path, body=None, method=None):
                data = json.dumps(body).encode() if body is not None else None
                headers = {"Content-Type": "application/json"}
                if csrf:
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
            # Three different saves, each a full rewrite of the file.
            for path, body in (("/ui/preferences", {"color_mode": "light"}),
                               ("/device", {"room": "Kitchen"}),
                               ("/voice-sounds", {"end": True})):
                code, result = request(path, body)
                assert code == 200, (path, code, result)
                stored = json.loads(config.read_text())
                for key, value in UNOWNED.items():
                    assert stored.get(key) == value, (path, key, stored.get(key))
            stored = json.loads(config.read_text())
            assert stored["color_mode"] == "light" and stored["room"] == "Kitchen", stored
            assert stored["voice_sound_end"] is True and stored["esphome_noise_key"] == KEY, stored
            raw = config.read_text()
            for key in UNOWNED:
                assert raw.count('"' + key + '"') == 1, ("carried more than once", key)
        finally:
            server.terminate()
            server.wait(5)
print("test_config_keeps_unowned_keys: ok")
