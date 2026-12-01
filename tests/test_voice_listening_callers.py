#!/usr/bin/env python3
"""Exercise silent ESPHome wake/LED transactions; local retains its wake chirp."""
from pathlib import Path
import os
import time
import unittest
from test_esphomed import Fixture, frame, num, receive

ROOT = Path(__file__).resolve().parents[1]


class SilentWake(Fixture):
    def test_esphome_wake_is_visual_only(self):
        self.hello()
        self.s.sendall(frame(89, num(1, 1) + num(2, 4)))
        wake = self.adapters['wake']
        wake.wait_streams()
        wake.samples(0)
        time.sleep(.15)
        wake.wake(100)
        self.assertEqual(receive(self.s)[0], 90)
        # Calls 0 and 1 are the daemon's startup releases of any stale HA light overlay (#395)
        # and of any stale set_ring overlay (#397). The turn start then sends the listening
        # indicator and releases the wakeword owner; the two are separate jobs, so ledd may
        # receive them in either order. Pick the esphome-owned one.
        self.wait_call('led', 'pattern', 3)
        turn_start = [req['args'] for req in self.adapters['led'].calls if req['cmd'] == 'pattern'][2:4]
        listening = next(args for args in turn_start if args.get('owner') == 'esphome')
        self.assertIn({'name': 'stop', 'owner': 'wakeword'}, turn_start)
        self.assertEqual((listening['name'], listening['profile'], listening['owner'], listening['repeats']),
                         ('pulse', 'listening', 'esphome', 0))
        # A turn indicator must never persist ring state via animate (#esphome-led).
        self.assertFalse(any(req['cmd'] == 'animate' for req in self.adapters['led'].calls),
                         'ESPHome turn indicators must not use persistent animate')
        # Ping is a processing fence; the LED transaction above is actual IO.
        self.s.sendall(frame(7))
        self.assertEqual(receive(self.s), (8, b''))
        self.assertFalse(any(req['cmd'] in ('cue', 'play', 'play_sample')
                             for req in self.adapters['audio'].calls),
                         'ESPHome wake must never request an audible cue')
        try:
            emitted = os.read(self.busfd, 65536)
        except BlockingIOError:
            emitted = b''
        self.assertEqual(emitted, b'', 'wake must not emit PCM on the speaker bus')
        self.s.sendall(frame(92, num(1, 0)))
        self.assertEqual(receive(self.s), (90, num(1, 0)))
        self.assertFalse(any(req['cmd'] == 'cue' for req in self.adapters['audio'].calls))
        # The ended turn's indicator must expire on its own: a finite flash or an
        # owner release, never an open-ended breathing animation.
        # Idle releases this owner and the wakeword owner again, in either order;
        # the ended-turn indicator is the first esphome-owned pattern after the turn start.
        self.wait_call('led', 'pattern', 4)
        deadline = time.monotonic() + 2
        while True:
            ended_calls = [req['args'] for req in self.adapters['led'].calls
                           if req['cmd'] == 'pattern'][4:]
            ended = next((args for args in ended_calls if args.get('owner') == 'esphome'), None)
            if ended or time.monotonic() > deadline:
                break
            time.sleep(.01)
        self.assertIsNotNone(ended, 'missing the ended-turn indicator')
        self.assertEqual(ended['owner'], 'esphome')
        self.assertTrue(ended['name'] == 'stop' or (ended['name'] == 'flash' and 0 < ended['repeats'] <= 5), ended)
        self.assertFalse(any(req['cmd'] == 'animate' for req in self.adapters['led'].calls))


def main():
    local = (ROOT / 'src/adapter/voice_pipeline.c').read_text(encoding='utf-8')
    for call in ('le_voice_listening_feedback_set(1)', 'le_voice_listening_feedback_set(0)'):
        if call not in local:
            raise SystemExit('local capture must retain and clear audible wake feedback')
    result = unittest.TextTestRunner(verbosity=2).run(
        unittest.TestSuite([SilentWake('test_esphome_wake_is_visual_only')]))
    if not result.wasSuccessful():
        raise SystemExit(1)
    print('voice listening callers: actual ESPHome wake silent + visual, local chirp retained: ok')


if __name__ == '__main__':
    main()
