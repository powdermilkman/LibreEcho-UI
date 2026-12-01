#!/usr/bin/env python3
"""The stop word's hold: waked runs its stop model only while an owner holds it.

esphomed holds it while a reply or announcement plays and timerd while a timer
rings. Either hold keeps it armed; both must let go to disarm it. Requests
from anyone else, or without a boolean, are refused. A build with no stop
model reports it missing but still tracks the holds.

Runs the real daemon against a fake microphone that streams silence.
"""
import json
import os
import socket
import sys
import unittest

sys.dont_write_bytecode = True  # importing the fixture must not leave a cache
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import test_waked_subscriber_slots as slots  # noqa: E402



def call(path, cmd, args=None, timeout=3.0):
    s = socket.socket(socket.AF_UNIX)
    s.settimeout(timeout)
    s.connect(path)
    s.sendall(json.dumps({'v': 1, 'id': 1, 'cmd': cmd,
                          'args': {} if args is None else args}).encode() + b'\n')
    line = b''
    while not line.endswith(b'\n'):
        chunk = s.recv(4096)
        if not chunk:
            break
        line += chunk
    return s, json.loads(line)


class StopHold(slots.SubscriberSlots):
    # Reuse the fixture only, not the slot tests.
    test_closed_event_subscribers_release_their_slots = None
    test_closed_audio_subscribers_release_their_slots = None
    test_live_subscribers_still_hold_the_limit = None

    def command(self, name, args=None):
        s, reply = call(self.sock, name, args)
        s.close()
        return reply

    def hold(self, owner, active):
        return self.command('set_stop', {'owner': owner, 'active': active})

    def armed(self):
        reply = self.command('status')
        self.assertTrue(reply['ok'], reply)
        return reply['data']['stop_armed']

    def test_disarmed_at_start(self):
        status = self.command('status')['data']
        self.assertFalse(status['stop_armed'])
        self.assertIn(status['stop_word'], ('available', 'missing'))
        self.assertEqual(status['stop_count'], 0)

    def test_either_owner_keeps_it_armed(self):
        reply = self.hold('esphome', True)
        self.assertTrue(reply['ok'], reply)
        self.assertEqual(reply['data'], {'armed': True})
        self.assertTrue(self.hold('timer', True)['ok'])
        self.assertTrue(self.hold('esphome', False)['ok'])
        self.assertTrue(self.armed(), 'the timer still holds it')
        reply = self.hold('timer', False)
        self.assertEqual(reply['data'], {'armed': False})
        self.assertFalse(self.armed())

    def test_bad_requests_are_refused_and_change_nothing(self):
        for args in ({'owner': 'radio', 'active': True},
                     {'owner': 'esphome', 'active': 1},
                     {'owner': 'esphome'},
                     {'active': True},
                     {}):
            reply = self.command('set_stop', args)
            self.assertFalse(reply['ok'], args)
        self.assertFalse(self.armed())


if __name__ == '__main__':
    unittest.main()
