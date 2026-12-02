#!/usr/bin/env python3
"""Knock detection through the real libreecho-waked control and event wire.

The knock detector is off by default. These cases run the real daemon against a
scripted microphone (room noise with low thumps in it) and check what buttond
sees on the wake subscriber stream:

- off by default: no knock_detected event;
- set_knock enabled: two knocks 300 ms apart are one knock_detected with
  knocks=2, and a lone knock is never reported;
- knocks while the device plays (the AEC reference stream is active) are not
  screened, and status counts the held frames;
- set_knock takes integer tuning fields, echoes the result, and refuses
  malformed, duplicated or out-of-range values without changing anything.

The decision rules are pinned by tests/test_knock_detector.c.
"""
import json
import math
import os
import random
import socket
import sys
import pathlib
import unittest

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
import waked_wire as wire  # noqa: E402

RATE = wire.RATE
room_noise = wire.room_noise


def knock(amplitude=9000.0):
    out = []
    for n in range(int(0.04 * RATE)):
        t = n / RATE
        envelope = math.exp(-t / 0.008)
        out.append(amplitude * envelope * (0.7 * math.sin(2 * math.pi * 150 * t) +
                                           0.3 * math.sin(2 * math.pi * 320 * t)))
    return out


def knock_signal(knocks_at, total_seconds, seed):
    rng = random.Random(seed)
    samples = room_noise(rng, int(total_seconds * RATE))
    for start in knocks_at:
        begin = int(start * RATE)
        for n, value in enumerate(knock()):
            samples[begin + n] = int(max(-32768, min(32767, samples[begin + n] + value)))
    return samples


def knock_events(subscriber, timeout):
    import time
    found = []
    subscriber.settimeout(0.2)
    buffer = b''
    deadline = time.time() + timeout
    while time.time() < deadline:
        try:
            chunk = subscriber.recv(4096)
        except socket.timeout:
            continue
        if not chunk:
            break
        buffer += chunk
        while b'\n' in buffer:
            line, buffer = buffer.split(b'\n', 1)
            try:
                message = json.loads(line)
            except ValueError:
                continue
            if message.get('event') == 'knock_detected':
                found.append(message['data'])
            if message.get('event') == 'wake_detected':
                found.append('wake')
    return found


class KnockWire(wire.WakedWire):
    def test_off_by_default(self):
        self.start(knock_signal([1.5, 1.8], 3.5, seed=11))
        subscriber = self.subscribe()
        self.assertFalse(self.command('status')['data']['knock_enabled'])
        events = knock_events(subscriber, 3.0)
        subscriber.close()
        self.assertEqual(events, [])

    def test_double_knock_reported_single_ignored(self):
        # A lone knock at 2.0 s, then a double at 4.0 and 4.3 s.
        self.start(knock_signal([2.0, 4.0, 4.3], 6.5, seed=12))
        subscriber = self.subscribe()
        reply = self.command('set_knock', {'enabled': True})
        self.assertTrue(reply['ok'], reply)
        self.assertTrue(reply['data']['enabled'])
        events = knock_events(subscriber, 6.0)
        subscriber.close()
        self.assertEqual([e['knocks'] for e in events], [2], events)
        self.assertEqual(self.command('status')['data']['knock_count'], 1)

    def test_knocks_during_playback_are_ignored(self):
        # The same double knock, but audiod is streaming playback reference
        # (silence, marked active) the whole time.
        import struct
        import threading
        import time
        self.start(knock_signal([2.0, 2.3], 3.5, seed=14))
        ref_path = os.path.join(self.dir, 'ref.sock')
        stop = threading.Event()

        def feed():
            s = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
            sequence = 0
            frames = 960
            while not stop.is_set():
                header = struct.pack('<IHHIIHHIQQ', 0x5241454c, 1, 40, sequence,
                                     48000, 1, frames, 1, sequence * frames,
                                     time.monotonic_ns())
                try:
                    s.sendto(header + b'\0' * (frames * 2), ref_path)
                except OSError:
                    pass
                sequence += 1
                time.sleep(0.02)
            s.close()

        feeder = threading.Thread(target=feed, daemon=True)
        feeder.start()
        try:
            subscriber = self.subscribe()
            self.assertTrue(self.command('set_knock', {'enabled': True})['ok'])
            events = knock_events(subscriber, 3.5)
            status = self.command('status')['data']
        finally:
            stop.set()
            feeder.join(2)
        subscriber.close()
        self.assertEqual(events, [])
        self.assertTrue(status['aec_active'], status)
        self.assertGreater(status['knock_held_frames'], 100, status)
        self.assertEqual(status['knock_count'], 0)

    def test_tuning_is_applied_and_validated(self):
        self.start(knock_signal([], 1.0, seed=13))
        reply = self.command('set_knock', {'enabled': True, 'gap_max_ms': 900,
                                           'crest_tenths': 25, 'decay_percent': 30})
        self.assertTrue(reply['ok'], reply)
        self.assertEqual((reply['data']['gap_max_ms'], reply['data']['crest_tenths'],
                          reply['data']['decay_percent']), (900, 25, 30))
        for args in ({'enabled': 'yes'}, {}, {'enabled': True, 'gap_max_ms': 5000},
                     {'enabled': True, 'gap_min_ms': 800, 'gap_max_ms': 700},
                     {'enabled': True, 'decay_percent': 100},
                     {'enabled': True, 'watch_frames': -1}):
            self.assertFalse(self.command('set_knock', args)['ok'], args)
        # A refused request changes nothing: still on, still the tuned gap.
        again = self.command('set_knock', {'enabled': True})
        self.assertEqual(again['data']['gap_max_ms'], 900)
        self.assertTrue(self.command('status')['data']['knock_enabled'])


if __name__ == '__main__':
    unittest.main()
