#!/usr/bin/env python3
"""Sendspin transport lane (host only; never hardware).

One complete player, the real audio engine on the fake PCM plus a host-built
sendspind, is played to by the pinned aiosendspin server. The lane sends the
companion's `transport` control command, as buttond does for the Action
button, and checks that the server receives each controller command, that the
status report follows the group's playback state, and that requests the server
cannot serve are refused. It also checks what is playing: the track
metadata, the colour palette and the album cover file sendspind writes.

Requires SENDSPIN_PLATFORM_DIR, SENDSPIN_ARCHIVE_DIR and
SENDSPIN_SERVER_PYTHON (a Python with aiosendspin's dependencies; the
aiosendspin code itself is the archive-verified pin).
"""
import argparse
import importlib.util
import json
import os
from pathlib import Path
import socket
import subprocess
import sys
import tempfile
import time

UI = Path(__file__).resolve().parents[1]
PORT = 19441


def load(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    sys.modules[name] = module
    spec.loader.exec_module(module)
    return module


def control(path, command, args=None):
    """One request on the companion's control socket; the decoded response."""
    request = {'v': 1, 'id': 1, 'cmd': command, 'args': args or {}}
    with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as link:
        link.settimeout(5)
        link.connect(str(path))
        link.sendall((json.dumps(request, separators=(',', ':')) + '\n').encode())
        data = b''
        while not data.endswith(b'\n'):
            part = link.recv(4096)
            if not part:
                break
            data += part
    return json.loads(data)


def wait_for(what, check, seconds=15):
    end = time.monotonic() + seconds
    last = None
    while time.monotonic() < end:
        last = check()
        if last:
            return last
        time.sleep(0.05)
    raise RuntimeError(f'timed out waiting for {what}')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--server-python', default=os.environ.get('SENDSPIN_SERVER_PYTHON'))
    args = parser.parse_args()
    missing = [k for k in ('SENDSPIN_PLATFORM_DIR', 'SENDSPIN_ARCHIVE_DIR') if not os.environ.get(k)]
    if missing or not args.server_python:
        parser.error('required: SENDSPIN_PLATFORM_DIR, SENDSPIN_ARCHIVE_DIR, SENDSPIN_SERVER_PYTHON')
    platform = Path(os.environ['SENDSPIN_PLATFORM_DIR']).resolve()
    archives = Path(os.environ['SENDSPIN_ARCHIVE_DIR']).resolve()
    host = load('sendspin_sdk_host_lane', UI / 'tests/test_sendspin_sdk_host.py')
    interop = load('sendspin_interop_lane', UI / 'tests/test_sendspin_interop.py')
    parent = Path(os.environ.get('TMPDIR', str(Path.home() / '.cache/libreecho-tests'))).resolve()
    parent.mkdir(parents=True, exist_ok=True)
    work = Path(tempfile.mkdtemp(prefix='sst-', dir=parent))
    print('Sendspin transport evidence directory:', work, flush=True)
    build, stage, lock = host.build_sdk_tree(platform, archives, work, False, targets=['sendspind'])
    engine_work = work / 'engine'
    engine_work.mkdir()
    engine = host.compile_engine(platform, engine_work, False)
    sys.path.insert(0, str(platform / 'tools/mt8163-arm32'))
    import libreecho_platform_targets as targets
    profile = work / 'profile'
    profile.mkdir()
    (profile / 'target').write_bytes(targets.identity_bytes('radar_puffin'))
    (profile / 'audio-profile').write_bytes(targets.audio_profile_bytes('radar_puffin'))

    root = work / 'player'
    root.mkdir()
    (root / 'master.volume').write_text('80\n')
    env = dict(os.environ, LE_AUDIO_ENGINE_SENDSPIN_PROFILE_DIR=str(profile), LE_FAKE_PCM_REALTIME='1')
    procs = []
    server = None
    server_log = work / 'server.log'
    failures = []

    def expect(condition, message):
        print(('ok: ' if condition else 'FAIL: ') + message, flush=True)
        if not condition:
            failures.append(message)

    def events():
        return [line.split()[1] for line in server_log.read_text().splitlines()
                if line.startswith('event ')]

    try:
        engine_out = (work / 'engine.log').open('wb')
        engine_proc = subprocess.Popen([str(engine), str(root)], stdout=engine_out,
                                       stderr=engine_out, env=env)
        procs.append(engine_proc)
        sink = root / 'sendspin.sock'
        wait_for('the engine sink', lambda: sink.exists(), 10)
        # A short path: AF_UNIX names are limited to 107 bytes.
        control_dir = Path(tempfile.mkdtemp(prefix='sst-'))
        control_path = control_dir / 'c.sock'
        artwork_path = work / 'artwork.jpg'
        player_out = (work / 'sendspind.log').open('wb')
        procs.append(subprocess.Popen(
            [str(build / 'sendspind'), '--run', '--dev-allow-unpaired', '--quiet',
             '--socket', str(sink), '--port', str(PORT), '--name', 'transport-lane',
             '--control-socket', str(control_path), '--artwork-file', str(artwork_path)], stdout=player_out, stderr=player_out))
        interop.wait_listening(PORT)

        def status():
            reply = control(control_path, 'status')
            return reply['data'] if reply.get('ok') else {}

        def transport(action):
            return control(control_path, 'transport', {'action': action})

        # No server yet: nothing to control, and the request says why.
        before = status()
        expect(before.get('connected') is False and before.get('playback') is None and
               before.get('controls') == [], 'no server: no playback state and no controls')
        refused = transport('toggle')
        expect(refused.get('ok') is False and 'connected' in str(refused.get('error')),
               'no server: a transport request is refused')

        with server_log.open('wb') as out:
            server = subprocess.Popen(
                [args.server_python, str(UI / 'tests/sendspin_transport_server.py'),
                 f'ws://127.0.0.1:{PORT}/sendspin', '--seconds', '60'],
                env=dict(os.environ, PYTHONPATH=str(stage / lock['identity::server_oracle']['path']),
                         PYTHONUNBUFFERED='1'),
                stdout=out, stderr=subprocess.STDOUT)
        wanted = ['play', 'pause', 'next', 'previous']
        wait_for('the server to offer its commands and play',
                 lambda: status().get('controls') == wanted and status().get('playback') == 'playing', 40)
        expect(True, 'status lists the offered controls in order and reports playing')

        # What is playing: metadata, palette and cover, as Music Assistant sends them.
        now = wait_for('track metadata', lambda: status().get('now_playing'), 20)
        expect(now.get('title') == 'Wonderwall' and now.get('artist') == 'Oasis' and
               now.get('album') == "(What's the Story) Morning Glory?",
               'status carries the title, artist and album')
        expect(now.get('duration_ms') == 258000 and 0 < now.get('progress_ms', 0) <= 258000,
               'status carries the duration and a running position')
        expect(wait_for('the palette', lambda: status().get('color'), 20) ==
               {'primary': [200, 40, 10], 'accent': [20, 90, 220]},
               'status carries the primary and accent colours')
        serial = wait_for('the album cover', lambda: (status().get('now_playing') or {}).get('artwork'), 20)
        cover = artwork_path.read_bytes() if artwork_path.exists() else b''
        expect(serial >= 1 and cover[:2] == b'\xff\xd8' and len(cover) < 96 * 1024,
               'the album cover is written as a JPEG and the status counts it')
        expect(oct(artwork_path.stat().st_mode & 0o777) == '0o644', 'the cover is readable by the Web daemon')

        reply = transport('toggle')
        expect(reply.get('ok') and reply['data'] == {'sent': 'pause'}, 'toggle while playing sends pause')
        wait_for('the pause event', lambda: events() == ['pause'])
        wait_for('playback to stop', lambda: status().get('playback') == 'stopped')
        expect(True, 'the server received pause and the status reports stopped')

        reply = transport('toggle')
        expect(reply.get('ok') and reply['data'] == {'sent': 'play'}, 'toggle while stopped sends play')
        wait_for('the play event', lambda: events() == ['pause', 'play'])
        wait_for('playback to start', lambda: status().get('playback') == 'playing')
        expect(True, 'the server received play and the status reports playing')

        for action in ('next', 'previous', 'pause', 'play'):
            reply = transport(action)
            expect(reply.get('ok') and reply['data'] == {'sent': action}, f'{action} is sent as asked')
        wait_for('all events', lambda: events() == ['pause', 'play', 'next', 'previous', 'pause', 'play'])
        expect(True, 'the server received every command once, in order')

        reply = transport('stop')
        expect(reply.get('ok') is False and 'support' in str(reply.get('error')),
               'stop, which this server does not offer, is refused')
        for bad in ({'action': 'volume'}, {'action': 7}, {}):
            reply = control(control_path, 'transport', bad)
            expect(reply.get('ok') is False and 'action must be' in str(reply.get('error')),
                   f'malformed request {bad} is refused')
        time.sleep(0.5)
        expect(events() == ['pause', 'play', 'next', 'previous', 'pause', 'play'],
               'refused requests sent nothing to the server')

        # The server goes away: controls and playback state go with it.
        server.terminate()
        server.wait(timeout=10)
        wait_for('the disconnect', lambda: status().get('connected') is False, 20)
        gone = status()
        expect(gone.get('controls') == [] and gone.get('playback') is None,
               'after the server leaves there are no controls')
        expect(gone.get('now_playing') is None and gone.get('color') is None,
               'after the server leaves nothing is reported as playing')
        expect(transport('play').get('ok') is False, 'after the server leaves, play is refused')
    except Exception as exc:  # evidence stays in the work directory
        failures.append(str(exc))
        if server_log.exists():
            print(server_log.read_text()[-2000:], file=sys.stderr)
    finally:
        if server is not None and server.poll() is None:
            server.terminate()
        interop.stop(procs)
    if failures:
        print('Sendspin transport FAIL:', '; '.join(failures), file=sys.stderr)
        return 1
    print('Sendspin transport PASS (host only; not ARM, not hardware)', flush=True)
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
