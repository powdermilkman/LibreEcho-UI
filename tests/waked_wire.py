#!/usr/bin/env python3
"""Shared harness for the waked detector wire tests (knock, smoke alarm).

Runs the real libreecho-waked against a scripted microphone that streams room
noise with sounds in it, and talks to it over its control and subscriber
sockets. Not a test file on its own.
"""
import json
import os
import pathlib
import random
import socket
import subprocess
import sys
import tempfile
import threading
import time
import unittest

ROOT = pathlib.Path(__file__).resolve().parents[1]
sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
from test_waked_subscriber_slots import call  # noqa: E402

WAKED = os.environ.get('WAKED_BIN', str(ROOT / 'build' / 'libreecho-waked'))
RATE = 16000
CHUNK_SAMPLES = 320  # 20 ms per write, as the scripted mic streams it


def room_noise(rng, count):
    return [rng.randint(-20, 20) for _ in range(count)]


class ScriptedMic(threading.Thread):
    """Answers stream_mono, then streams the scripted samples in real time."""

    def __init__(self, path, samples):
        super().__init__(daemon=True)
        self.path = path
        self.samples = samples
        self.stop = threading.Event()
        self.server = socket.socket(socket.AF_UNIX)
        self.server.bind(path)
        self.server.listen(4)
        self.server.settimeout(.2)

    def run(self):
        client = None
        offset = 0
        while not self.stop.is_set():
            if client is None:
                try:
                    client, _ = self.server.accept()
                    client.recv(4096)
                    client.sendall(b'{"v":1,"id":1,"ok":true,"data":{"streaming":true,"format":"pcm_s16_le","calibration_applied":true},"error":null}\n')
                except socket.timeout:
                    continue
            chunk = self.samples[offset:offset + CHUNK_SAMPLES]
            if len(chunk) < CHUNK_SAMPLES:
                chunk = chunk + [0] * (CHUNK_SAMPLES - len(chunk))
            else:
                offset += CHUNK_SAMPLES
            try:
                client.sendall(b''.join(int(v).to_bytes(2, 'little', signed=True) for v in chunk))
            except OSError:
                break
            time.sleep(CHUNK_SAMPLES / RATE)
        if client:
            client.close()
        self.server.close()


class WakedWire(unittest.TestCase):
    def setUp(self):
        if not os.access(WAKED, os.X_OK):
            if os.environ.get('WAKED_REQUIRED') == '1':
                self.fail('libreecho-waked not built: ' + WAKED)
            self.skipTest('libreecho-waked not built')
        self.dir = tempfile.mkdtemp(prefix='waked-wire-', dir=os.environ.get('TMPDIR'))
        self.mic = None
        self.proc = None

    def start(self, samples):
        self.mic = ScriptedMic(os.path.join(self.dir, 'mic.sock'), samples)
        self.mic.start()
        self.sock = os.path.join(self.dir, 'wake.sock')
        self.proc = subprocess.Popen(
            [WAKED, '--foreground', '--socket', self.sock,
             '--mic-socket', self.mic.path,
             '--led-socket', os.path.join(self.dir, 'led.sock'),
             '--reference-socket', os.path.join(self.dir, 'ref.sock')],
            stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
        deadline = time.time() + 5
        while not os.path.exists(self.sock):
            if self.proc.poll() is not None or time.time() > deadline:
                err = self.proc.stderr.read() if self.proc.stderr else b''
                raise AssertionError('waked did not start: %s' % err.decode(errors='replace'))
            time.sleep(.05)

    def tearDown(self):
        if self.proc and self.proc.poll() is None:
            self.proc.terminate()
            self.proc.wait(5)
        if self.proc and self.proc.stderr:
            self.proc.stderr.close()
        if self.mic:
            self.mic.stop.set()
            self.mic.join(2)

    def subscribe(self):
        s, reply = call(self.sock, 'subscribe')
        self.assertTrue(reply['ok'], reply)
        return s

    def command(self, cmd, args=None, timeout=3.0):
        s = socket.socket(socket.AF_UNIX)
        s.settimeout(timeout)
        s.connect(self.sock)
        s.sendall(json.dumps({'v': 1, 'id': 1, 'cmd': cmd, 'args': args or {}}).encode() + b'\n')
        line = b''
        while not line.endswith(b'\n'):
            chunk = s.recv(4096)
            if not chunk:
                break
            line += chunk
        s.close()
        return json.loads(line)
