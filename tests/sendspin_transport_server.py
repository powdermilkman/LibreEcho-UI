#!/usr/bin/env python3
"""Sendspin server for the transport lane (tests/test_sendspin_transport_interop.py).

Connects to one player, trusts it unpaired, offers play, pause, next and
previous, and streams quiet audio. It also sends what is playing, as Music
Assistant does: track metadata, a colour palette and an album cover. It acts on the controller commands the
player sends, as Music Assistant does: pause stops the stream, play starts it
again. Every command is printed as "event <name>" so the lane can check what
the player asked for. Runs with the pinned aiosendspin until --seconds pass.
"""
import argparse
import asyncio
import time

from PIL import Image

from aiosendspin.models.types import MediaCommand
from aiosendspin.noise.keys import Identity
from aiosendspin.noise.trust_store import InMemoryServerPairingStore
from aiosendspin.server import ClientAddedEvent, SendspinServer
from aiosendspin.server.audio import AudioFormat
from aiosendspin.server.roles.color.state import Color
from aiosendspin.server.roles.metadata.state import Metadata
from aiosendspin.server.roles.controller.events import (
    ControllerNextEvent, ControllerPauseEvent, ControllerPlayEvent,
    ControllerPreviousEvent, ControllerStopEvent)

RATE = 48000
CHUNK = 960  # 20 ms
NAMES = {ControllerPlayEvent: 'play', ControllerPauseEvent: 'pause',
         ControllerStopEvent: 'stop', ControllerNextEvent: 'next',
         ControllerPreviousEvent: 'previous'}


async def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('url')
    parser.add_argument('--seconds', type=float, default=60)
    args = parser.parse_args()
    loop = asyncio.get_running_loop()
    server = SendspinServer(loop, Identity.generate(), 'LibreEcho transport lane',
                            pairing_store=InMemoryServerPairingStore())
    added = asyncio.Queue()
    server.add_event_listener(
        lambda _server, event: added.put_nowait(event.client_id)
        if isinstance(event, ClientAddedEvent) else None)
    server.connect_to_client(args.url, retry_initial_connection=True)
    client_id = await asyncio.wait_for(added.get(), 20)
    await server.trust_unpaired(client_id)
    await asyncio.sleep(2)  # role activation + clock sync
    group = server.get_client(client_id).group
    state = {'playing': True, 'stream': None, 'stop': False}

    def on_group_event(_group, event):
        name = NAMES.get(type(event))
        if name is None:
            return
        print('event', name, flush=True)
        if name in ('pause', 'stop'):
            state['playing'] = False
            state['stop'] = True
        elif name == 'play':
            state['playing'] = True

    group.add_event_listener(on_group_event)
    group.group_role('controller').set_supported_commands(
        [MediaCommand.PLAY, MediaCommand.PAUSE, MediaCommand.NEXT, MediaCommand.PREVIOUS])
    group.group_role('metadata').set_metadata(Metadata(
        title='Wonderwall', artist='Oasis', album="(What's the Story) Morning Glory?",
        track_progress=1000, track_duration=258000, playback_speed=1000))
    group.group_role('color').set_color(Color(primary=(200, 40, 10), accent=(20, 90, 220)))
    await group.group_role('artwork').set_album_artwork(Image.new('RGB', (640, 640), (200, 40, 10)))
    print('ready', flush=True)
    fmt = AudioFormat(sample_rate=RATE, bit_depth=16, channels=2)
    silence = bytes(CHUNK * 4)
    end = time.monotonic() + args.seconds
    while time.monotonic() < end:
        if state['stop']:
            state['stop'] = False
            state['stream'] = None
            await group.stop()
        if not state['playing']:
            await asyncio.sleep(0.02)
            continue
        if state['stream'] is None:
            state['stream'] = group.start_stream()
        state['stream'].prepare_audio(silence, fmt)
        play_at = await state['stream'].commit_audio()
        ahead = (play_at - server.clock.now_us()) / 1e6
        if ahead > 0.5:
            await asyncio.sleep(ahead - 0.5)
    await group.stop()
    print('done', flush=True)


if __name__ == '__main__':
    asyncio.run(main())
