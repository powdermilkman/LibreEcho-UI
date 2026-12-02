"""Pinned aioesphomeapi 46.2.0 view of the firmware update entity: listing, state and Check."""
import asyncio,time,unittest
from test_esphomed_aio import APIClient
from test_esphomed_update import Update,RELEASES
from aioesphomeapi.model import EntityCategory,UpdateCommand,UpdateInfo,UpdateState
class PinnedUpdate(Update):
 def test_pinned_client_sees_and_checks_firmware(self):
  self.s.close();time.sleep(.05)
  async def run():
   client=APIClient('127.0.0.1',self.port,provide_time=False)
   try:
    await client.connect(login=True);entities,_=await client.list_entities_services()
    fw=next(e for e in entities if isinstance(e,UpdateInfo))
    self.assertEqual((fw.key,fw.object_id,fw.name,fw.device_class,fw.entity_category),(80,'firmware','Firmware','firmware',EntityCategory.CONFIG))
    states=[];client.subscribe_states(lambda s:states.append(s) if isinstance(s,UpdateState) else None)
    end=time.monotonic()+3
    while not states and time.monotonic()<end:await asyncio.sleep(.02)
    self.assertTrue(states);self.assertEqual((states[0].current_version,states[0].latest_version,states[0].title,states[0].release_url,states[0].in_progress),('0.15.0','0.15.0','LibreEcho',RELEASES,False))
    client.update_command(80,UpdateCommand.CHECK);end=time.monotonic()+6
    while not any(s.latest_version=='0.16.0' for s in states) and time.monotonic()<end:await asyncio.sleep(.05)
    self.assertTrue(any(s.latest_version=='0.16.0' and s.release_url.endswith('/tag/radar-puffin-v0.16.0') for s in states),states)
    self.assertEqual(self.calls(),['check'])
   finally:await client.disconnect(force=True)
  asyncio.run(asyncio.wait_for(run(),15))
if __name__=='__main__':unittest.main(defaultTest='PinnedUpdate.test_pinned_client_sees_and_checks_firmware')
