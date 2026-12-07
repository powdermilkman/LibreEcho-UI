"""Pinned aioesphomeapi 46.2.0 view of the Stop alarms and timers button and the Wi-Fi signal sensor."""
import asyncio,time,unittest
from test_esphomed_aio import APIClient
from test_esphomed_ha_extras import Extras
from aioesphomeapi.model import ButtonInfo,EntityCategory,SensorInfo,SensorState,SensorStateClass
class PinnedExtras(Extras):
 def test_pinned_client_sees_button_and_wifi_signal(self):
  self.s.close();time.sleep(.05)
  async def run():
   client=APIClient('127.0.0.1',self.port,provide_time=False)
   try:
    await client.connect(login=True);entities,_=await client.list_entities_services()
    stop=next(e for e in entities if isinstance(e,ButtonInfo) and e.key==405)
    self.assertEqual((stop.object_id,stop.name,stop.icon),('stop_ringing','Stop alarms and timers','mdi:alarm-off'))
    wifi=next(e for e in entities if isinstance(e,SensorInfo) and e.key==74)
    self.assertEqual((wifi.object_id,wifi.name,wifi.unit_of_measurement,wifi.device_class,wifi.state_class,wifi.entity_category),('wifi_signal','Wi-Fi signal','dBm','signal_strength',SensorStateClass.MEASUREMENT,EntityCategory.DIAGNOSTIC))
    states=[];client.subscribe_states(lambda s:states.append(s) if isinstance(s,SensorState) and s.key==74 else None)
    end=time.monotonic()+2
    while not states and time.monotonic()<end:await asyncio.sleep(.02)
    self.assertTrue(states);self.assertEqual(states[0].state,-56.0)
    client.button_command(405);end=time.monotonic()+2
    while not any(c['cmd']=='dismiss_all' for c in self.adapters['timer'].calls) and time.monotonic()<end:await asyncio.sleep(.02)
    self.assertTrue(any(c['cmd']=='dismiss_all' for c in self.adapters['timer'].calls))
   finally:await client.disconnect(force=True)
  asyncio.run(asyncio.wait_for(run(),10))
if __name__=='__main__':unittest.main(defaultTest='PinnedExtras.test_pinned_client_sees_button_and_wifi_signal')
