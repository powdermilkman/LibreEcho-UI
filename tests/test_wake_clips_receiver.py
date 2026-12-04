#!/usr/bin/env python3
"""tools/wake_clips_receiver.py: token check, filing by label, relabel moves."""
import os
import pathlib
import socket
import struct
import subprocess
import sys
import tempfile
import time
import urllib.error
import urllib.request

ROOT = pathlib.Path(__file__).resolve().parents[1]
TOKEN = "receiver-test-token"


def wav():
    pcm = b"\x01\x00" * 160
    return (b"RIFF" + struct.pack("<I", 36 + len(pcm)) + b"WAVEfmt " +
            struct.pack("<IHHIIHH", 16, 1, 1, 16000, 32000, 2, 16) + b"data" +
            struct.pack("<I", len(pcm)) + pcm)


def post(url, fields, token=TOKEN):
    boundary = "le-test-boundary"
    body = b""
    for name, value in fields.items():
        if name == "clip":
            body += (f"--{boundary}\r\nContent-Disposition: form-data; name=\"clip\"; "
                     f"filename=\"x.wav\"\r\nContent-Type: audio/wav\r\n\r\n").encode() + value + b"\r\n"
        else:
            body += (f"--{boundary}\r\nContent-Disposition: form-data; name=\"{name}\"\r\n\r\n"
                     f"{value}\r\n").encode()
    body += f"--{boundary}--\r\n".encode()
    request = urllib.request.Request(url, data=body, method="POST")
    request.add_header("Content-Type", f"multipart/form-data; boundary={boundary}")
    if token:
        request.add_header("Authorization", f"Bearer {token}")
    try:
        with urllib.request.urlopen(request, timeout=10) as response:
            return response.status
    except urllib.error.HTTPError as error:
        return error.code


def post_raw(url, clip_id, device, data, token=TOKEN):
    """How Echos send a clip: a raw WAV body, details in headers."""
    request = urllib.request.Request(url, data=data, method="POST")
    request.add_header("Content-Type", "audio/wav")
    request.add_header("X-LibreEcho-Clip", clip_id)
    request.add_header("X-LibreEcho-Device", device)
    if token:
        request.add_header("Authorization", f"Bearer {token}")
    try:
        with urllib.request.urlopen(request, timeout=10) as response:
            return response.status
    except urllib.error.HTTPError as error:
        return error.code


def main():
    with tempfile.TemporaryDirectory() as out:
        with socket.socket() as probe:
            probe.bind(("127.0.0.1", 0))
            port = probe.getsockname()[1]
        env = dict(os.environ, WAKE_CLIPS_TOKEN=TOKEN)
        server = subprocess.Popen([sys.executable, str(ROOT / "tools/wake_clips_receiver.py"),
                                   "--out", out, "--port", str(port), "--bind", "127.0.0.1", "--quiet"],
                                  env=env, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        url = f"http://127.0.0.1:{port}/clips"
        try:
            for _ in range(100):
                try:
                    urllib.request.urlopen(url, timeout=1).read()
                    break
                except OSError:
                    time.sleep(0.05)
            clip = wav()
            base = {"clip": clip, "id": "wake-1700000000-0001", "kind": "wake", "device": "kitchen"}
            assert post(url, base, token=None) == 401, "missing token refused"
            assert post(url, base, token="wrong") == 401, "wrong token refused"
            assert post(url, dict(base, id="../etc-1700000000-0001")) == 400, "bad id refused"
            assert post(url, dict(base, device="a/b")) == 400, "bad device refused"
            assert post(url, dict(base, clip=b"not a wav file at all")) == 400, "non-WAV refused"
            assert post(url, base) == 200, "clip accepted"
            unlabelled = pathlib.Path(out, "unlabelled", "wake", "kitchen-wake-1700000000-0001.wav")
            assert unlabelled.read_bytes() == clip, "clip filed under unlabelled/wake"
            assert post(url, dict(base, id="neg-1700000000-0001", kind="neg")) == 200, "relabel accepted"
            negative = pathlib.Path(out, "negative", "kitchen-neg-1700000000-0001.wav")
            assert negative.exists() and not unlabelled.exists(), "relabel moves the clip"
            assert post(url, dict(base, id="pos-1700000000-0001", kind="pos")) == 200, "relabel again"
            positive = pathlib.Path(out, "positive", "kitchen-pos-1700000000-0001.wav")
            assert positive.exists() and not negative.exists(), "second relabel moves it again"
            assert post(url, dict(base, id="near-1700000000-0002", device="bedroom")) == 200
            assert pathlib.Path(out, "unlabelled", "near", "bedroom-near-1700000000-0002.wav").exists()
            assert positive.exists(), "another device's clip leaves this one alone"
            assert post_raw(url, "near-1700000000-0003", "den", clip, token=None) == 401, "raw needs the token"
            assert post_raw(url, "../x-1700000000-0003", "den", clip) == 400, "raw bad id refused"
            assert post_raw(url, "near-1700000000-0003", "den", b"not a wav") == 400, "raw non-WAV refused"
            assert post_raw(url, "near-1700000000-0003", "den", clip) == 200, "raw clip accepted"
            raw = pathlib.Path(out, "unlabelled", "near", "den-near-1700000000-0003.wav")
            assert raw.read_bytes() == clip, "raw clip filed under unlabelled/near"
            assert post_raw(url, "pos-1700000000-0003", "den", clip) == 200, "raw relabel"
            assert pathlib.Path(out, "positive", "den-pos-1700000000-0003.wav").exists() and not raw.exists()
        finally:
            server.terminate()
            server.wait(timeout=10)
    print("wake clips receiver: ok")


if __name__ == "__main__":
    main()
