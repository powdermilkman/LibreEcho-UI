"""Pinned aioesphomeapi 46.2.0 view of the Room text entity (no install fallback)."""
import asyncio,json,time,unittest
from test_esphomed_aio import APIClient
from test_esphomed_room_text import RoomText
from aioesphomeapi.model import TextInfo,TextState,EntityCategory

class PinnedRoom(RoomText):
 def test_pinned_client_reads_and_sets_room(self):
  self.s.close();time.sleep(.05)
  async def run():
   client=APIClient('127.0.0.1',self.port,provide_time=False)
   try:
    await client.connect(login=True);entities,_=await client.list_entities_services()
    rooms=[e for e in entities if isinstance(e,TextInfo) and e.key==83]
    self.assertEqual([(e.key,e.object_id,e.name,e.entity_category,e.min_length,e.max_length) for e in rooms],[(83,'room','Room',EntityCategory.CONFIG,0,48)])
    states=[];client.subscribe_states(lambda s:states.append(s) if isinstance(s,TextState) and s.key==83 else None)
    end=time.monotonic()+2
    while not states and time.monotonic()<end:await asyncio.sleep(.02)
    self.assertEqual([(s.key,s.state) for s in states],[(83,'Kitchen')])
    client.text_command(83,'Bedroom');end=time.monotonic()+2
    while len(states)<2 and time.monotonic()<end:await asyncio.sleep(.02)
    self.assertEqual(states[-1].state,'Bedroom');self.assertEqual(json.loads(self.config.read_text())['room'],'Bedroom')
   finally:await client.disconnect(force=True)
  asyncio.run(asyncio.wait_for(run(),10))
if __name__=='__main__':unittest.main(defaultTest='PinnedRoom.test_pinned_client_reads_and_sets_room')
