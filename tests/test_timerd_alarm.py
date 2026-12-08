#!/usr/bin/env python3
"""Wake-up alarm extras in timerd, over its real socket with a fake audiod:
alarm settings (volume, ramp, snooze) and the 15 minute sunrise default, sound
and tag per alarm and their persistence, the volume ramp and its restore, music
alarms waiting for Home Assistant, the alarms status file and its events, and
a stopped alarm ending a running Do not disturb schedule."""
import json, os, socket, subprocess, sys, tempfile, threading, time, unittest

TIMERD = os.environ.get('TIMERD_BIN', './build/libreecho-timerd')


class FakeAudio(threading.Thread):
    def __init__(self, path):
        super().__init__(daemon=True)
        self.path, self.volume, self.calls, self.lock = path, 30, [], threading.Lock()
        self.srv = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        self.srv.bind(path); self.srv.listen(16); self.srv.settimeout(0.2); self.stop = False

    def run(self):
        while not self.stop:
            try:
                c, _ = self.srv.accept()
            except socket.timeout:
                continue
            c.settimeout(2)
            buf = b''
            try:
                while True:
                    while b'\n' not in buf:
                        part = c.recv(4096)
                        if not part:
                            raise EOFError
                        buf += part
                    line, buf = buf.split(b'\n', 1)
                    req = json.loads(line)
                    cmd, args = req['cmd'], req.get('args') or {}
                    data = {}
                    with self.lock:
                        self.calls.append((time.monotonic(), cmd, args))
                        if cmd == 'status':
                            data = {'volume': self.volume}
                        elif cmd == 'set_volume':
                            self.volume = args['volume']
                        elif cmd == 'event_sound':
                            data = {'custom': False, 'playing': False}
                    c.sendall((json.dumps({'v': 1, 'id': req['id'], 'ok': True, 'data': data}) + '\n').encode())
            except (OSError, ValueError, EOFError):
                pass
            finally:
                c.close()

    def cmds(self, name):
        with self.lock:
            return [a for _, c, a in self.calls if c == name]


class TimerdAlarm(unittest.TestCase):
    def setUp(self):
        self.dir = tempfile.mkdtemp()
        p = lambda n: os.path.join(self.dir, n)
        self.sock, self.status, self.dnd, self.state = p('timer.sock'), p('alarms.json'), p('dnd.json'), p('timers')
        self.settings = p('timers-alarm')
        self.audio = FakeAudio(p('audio.sock')); self.audio.start()
        self.proc = None

    def tearDown(self):
        self.stop_daemon()
        self.audio.stop = True

    def start_daemon(self):
        env = dict(os.environ, TZ='UTC')
        self.log = open(os.path.join(self.dir, 'timerd.log'), 'a')
        self.proc = subprocess.Popen([TIMERD, '--foreground', '--socket', self.sock, '--state', self.state,
                                      '--audio-socket', self.audio.path, '--sunrise-state', os.path.join(self.dir, 'sunrise'),
                                      '--led-socket', os.path.join(self.dir, 'none-led.sock'),
                                      '--wake-socket', os.path.join(self.dir, 'none-wake.sock'),
                                      '--tts-socket', os.path.join(self.dir, 'none-tts.sock'),
                                      '--alarm-settings', self.settings, '--alarm-status', self.status, '--dnd', self.dnd],
                                     stdout=self.log, stderr=self.log, env=env)
        for _ in range(100):
            if os.path.exists(self.sock):
                return
            time.sleep(0.05)
        self.fail('timerd did not start')

    def stop_daemon(self):
        if self.proc:
            self.proc.terminate(); self.proc.wait(5); self.proc = None
            if os.path.exists(self.sock):
                os.unlink(self.sock)

    def call(self, cmd, args=None):
        s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM); s.settimeout(5); s.connect(self.sock)
        s.sendall((json.dumps({'v': 1, 'id': 1, 'cmd': cmd, 'args': args or {}}) + '\n').encode())
        r = json.loads(s.recv(65536)); s.close(); return r

    def read_status(self):
        try:
            with open(self.status) as f:
                return json.load(f)
        except (OSError, ValueError):
            return None

    def wait(self, pred, timeout=5.0):
        end = time.monotonic() + timeout
        while time.monotonic() < end:
            v = pred()
            if v:
                return v
            time.sleep(0.05)
        return None

    def events(self):
        s = self.read_status()
        return [(e['type'], e['id'], e['tag']) for e in (s or {}).get('events', [])]

    def test_settings_defaults_validation_and_persistence(self):
        self.start_daemon()
        r = self.call('alarm_settings_get')
        self.assertEqual(r['data'], {'lead_minutes': 15, 'volume': 50, 'ramp_seconds': 60, 'snooze_minutes': 9})
        for bad in ({'volume': 101}, {'ramp_seconds': 301}, {'snooze_minutes': 0}, {}):
            self.assertFalse(self.call('alarm_settings_set', bad)['ok'], bad)
        r = self.call('alarm_settings_set', {'volume': 0, 'snooze_minutes': 5})
        self.assertTrue(r['ok']); self.assertEqual(r['data']['ramp_seconds'], 60)
        self.stop_daemon(); self.start_daemon()
        self.assertEqual(self.call('sunrise_get')['data'], {'lead_minutes': 15, 'volume': 0, 'ramp_seconds': 60, 'snooze_minutes': 5})

    def test_extras_validation_status_file_and_persistence(self):
        self.start_daemon()
        due = int(time.time()) + 3600
        self.assertFalse(self.call('add_alarm', {'epoch': due, 'sound': 'loud'})['ok'])
        self.assertFalse(self.call('add_alarm', {'epoch': due, 'tag': 'bad tag'})['ok'])
        self.assertFalse(self.call('add_alarm', {'epoch': due, 'tag': 'x' * 24})['ok'])
        a = self.call('add_alarm', {'epoch': due, 'sound': 'music', 'tag': 'ha-1', 'label': 'wake up'})['data']['id']
        b = self.call('add_repeat', {'hour': 6, 'minute': 30, 'days': 62, 'sound': 'beep'})['data']['id']
        s = self.wait(lambda: (lambda x: x if x and len(x['alarms']) == 2 else None)(self.read_status()))
        self.assertIsNotNone(s)
        byid = {x['id']: x for x in s['alarms']}
        self.assertEqual((byid[a]['sound'], byid[a]['tag'], byid[a]['label'], byid[a]['due']), ('music', 'ha-1', 'wake up', due))
        self.assertEqual((byid[b]['sound'], byid[b]['hour'], byid[b]['minute'], byid[b]['days']), ('beep', 6, 30, 62))
        self.assertEqual(s['next'], min(x['due'] for x in s['alarms']))
        self.stop_daemon(); os.unlink(self.status); self.start_daemon()
        s = self.wait(lambda: (lambda x: x if x and len(x['alarms']) == 2 else None)(self.read_status()))
        byid = {x['id']: x for x in s['alarms']}
        self.assertEqual((byid[a]['sound'], byid[a]['tag']), ('music', 'ha-1'))
        self.assertEqual(byid[b]['sound'], 'beep')

    def test_ramp_restore_events_and_dnd(self):
        now = time.gmtime()
        minute = now.tm_hour * 60 + now.tm_min
        with open(self.dnd, 'w') as f:
            json.dump({'version': 1, 'manual': -1, 'manual_until': 0, 'schedule': True,
                       'start_minute': (minute - 5) % 1440, 'end_minute': (minute + 5) % 1440, 'ring': 'dim',
                       'pulse': False, 'quiet_brightness': 12, 'indicator': True, 'announcements': False}, f)
        with open(self.settings, 'w') as f:
            f.write('volume=60\nramp_seconds=3\nsnooze_minutes=9\n')
        self.start_daemon()
        a = self.call('add_alarm', {'epoch': int(time.time()) + 2, 'sound': 'beep', 'tag': 'k1'})['data']['id']
        self.assertTrue(self.wait(lambda: ('ringing', a, 'k1') in self.events(), 6))
        self.assertTrue(self.wait(lambda: self.audio.volume == 60, 6), self.audio.cmds('set_volume'))
        vols = [x['volume'] for x in self.audio.cmds('set_volume')]
        self.assertEqual(vols[0], 15)  # a quarter of 60
        self.assertEqual(vols, sorted(vols))
        self.assertTrue(self.audio.cmds('cue'))
        self.assertFalse(self.audio.cmds('event_sound'))  # beep: the owner's own sound is skipped
        self.assertEqual(self.call('dismiss_all')['data']['dismissed'], 1)
        self.assertTrue(self.wait(lambda: ('stopped', a, 'k1') in self.events()))
        self.assertTrue(self.wait(lambda: self.audio.volume == 30), self.audio.cmds('set_volume'))
        with open(self.dnd) as f:
            d = json.load(f)
        self.assertEqual(d['manual'], 0)
        self.assertGreater(d['manual_until'], time.time())

    def test_volume_change_during_ring_wins_and_snooze(self):
        with open(self.settings, 'w') as f:
            f.write('volume=80\nramp_seconds=20\nsnooze_minutes=7\n')
        self.start_daemon()
        a = self.call('add_alarm', {'epoch': int(time.time()) + 2})['data']['id']
        self.assertTrue(self.wait(lambda: self.audio.cmds('set_volume'), 6))
        with self.audio.lock:
            self.audio.volume = 44  # someone pressed volume
        time.sleep(2.5)
        self.assertEqual(self.audio.volume, 44)
        before = time.time()
        self.assertEqual(self.call('snooze')['data']['snoozed'], 1)
        self.assertTrue(self.wait(lambda: ('snoozed', a, '') in self.events()))
        time.sleep(1.5)
        self.assertEqual(self.audio.volume, 44)  # not restored over the owner's choice
        s = self.read_status()
        due = [x['due'] for x in s['alarms'] if x['id'] == a][0]
        self.assertTrue(before + 7 * 60 - 2 <= due <= time.time() + 7 * 60 + 2, due - before)

    def test_music_alarm_waits_and_falls_back(self):
        with open(self.settings, 'w') as f:
            f.write('volume=0\nramp_seconds=0\nsnooze_minutes=9\n')
        self.start_daemon()
        a = self.call('add_alarm', {'epoch': int(time.time()) + 2, 'sound': 'music'})['data']['id']
        self.assertTrue(self.wait(lambda: ('ringing', a, '') in self.events(), 6))
        self.assertTrue(self.call('alarm_music', {'playing': True})['data']['ringing'])
        time.sleep(3)
        self.assertFalse(self.audio.cmds('cue'), 'music playing: no ring')
        self.call('alarm_music', {'playing': False})
        self.assertTrue(self.wait(lambda: self.audio.cmds('cue'), 3), 'music failed: the Echo rings')
        self.call('dismiss_all')
        b = self.call('add_alarm', {'epoch': int(time.time()) + 2, 'sound': 'music'})['data']['id']
        self.assertTrue(self.wait(lambda: ('ringing', b, '') in self.events(), 6))
        n = len(self.audio.cmds('cue'))
        time.sleep(6)
        self.assertEqual(len(self.audio.cmds('cue')), n, 'silent while waiting for music')
        self.assertTrue(self.wait(lambda: len(self.audio.cmds('cue')) > n, 7), 'no music: the Echo rings')
        self.assertFalse(self.audio.cmds('set_volume'), 'volume 0 with no ramp leaves the volume alone')
        self.assertFalse(self.call('alarm_music', {})['ok'])


if __name__ == '__main__':
    unittest.main(verbosity=2)
