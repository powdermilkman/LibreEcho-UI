"""Run using an ALREADY INSTALLED aioesphomeapi==46.2.0 environment.
No install/download fallback. Missing/wrong dependency is an explicit failure,
not a skipped interoperability claim. Shares private real-daemon fixtures.
"""
import asyncio,base64,importlib.metadata,json,os,time,unittest
from test_esphomed import Fixture
try:
 from aioesphomeapi import APIClient
 from aioesphomeapi.api_pb2 import PingRequest,PingResponse
 from aioesphomeapi.core import APIConnectionError
 from aioesphomeapi.model import BluetoothScannerMode,BluetoothScannerState
except ImportError as exc:
 raise SystemExit('NOT RUN: pinned aioesphomeapi client unavailable; dependency installation requires approval') from exc
if importlib.metadata.version('aioesphomeapi')!='46.2.0':
 raise SystemExit('NOT RUN: expected aioesphomeapi==46.2.0, refusing a different client')
# Household settings (esphomed_household.inc): ha-libreecho syncs these across every Echo.
HOUSEHOLD_KEYS={140,200,*range(202,235),237,238,239,240,241,256,257,258}

class PinnedFixture(Fixture):
 async def wait_for(self,predicate,description):
  end=time.monotonic()+3
  while time.monotonic()<end:
   if predicate():return
   await asyncio.sleep(.01)
  self.fail('pinned client did not observe '+description)
 async def exercise_controls_and_voice(self,client):
  import contextlib,io,struct,wave
  from aioesphomeapi.model import MediaPlayerCommand,MediaPlayerEntityState,SwitchState,VoiceAssistantEventType as VE,VoiceAssistantTimerEventType as VT
  states=[];client.subscribe_states(states.append);await self.wait_for(lambda:any(isinstance(s,MediaPlayerEntityState) for s in states),'media state')
  client.media_player_command(1,media_url='http://example.invalid/fixture.mp3');await self.wait_for(lambda:any(r['cmd']=='play' for r in self.adapters['radio'].calls),'play URL command');self.assertEqual(self.wait_call('radio','play')['args'],{'url':'http://example.invalid/fixture.mp3'})
  for command,verb in [(MediaPlayerCommand.PAUSE,'pause'),(MediaPlayerCommand.PLAY,'resume'),(MediaPlayerCommand.STOP,'stop')]:
   client.media_player_command(1,command=command);await self.wait_for(lambda:any(r['cmd']==verb for r in self.adapters['radio'].calls),verb)
  # #404: the pinned client's Cancel request press is accepted while idle (no turn, connection kept).
  client.button_command(404);await asyncio.sleep(.1)
  client.media_player_command(1,volume=.42);await self.wait_for(lambda:any(r['cmd']=='set_volume' and r['args']=={'volume':42} for r in self.adapters['audio'].calls),'volume command')
  client.media_player_command(1,command=MediaPlayerCommand.MUTE);await self.wait_for(lambda:any(r['cmd']=='set_volume' and r['args']=={'volume':0} for r in self.adapters['audio'].calls),'output mute');await self.wait_for(lambda:any(isinstance(s,MediaPlayerEntityState) and s.muted for s in states),'output muted state')
  mark=len(states);client.media_player_command(1,command=MediaPlayerCommand.UNMUTE);await self.wait_for(lambda:any(isinstance(s,MediaPlayerEntityState) and not s.muted for s in states[mark:]),'output unmuted state')
  client.switch_command(2,True);await self.wait_for(lambda:self.adapters['audio'].muted,'microphone mute');self.privacy.write_text('1\n');await asyncio.sleep(.3);before=sum(r['cmd']=='set_mute' for r in self.adapters['audio'].calls);client.switch_command(2,False);await asyncio.sleep(.1);self.assertEqual(sum(r['cmd']=='set_mute' for r in self.adapters['audio'].calls),before)
  self.privacy.write_text('0\n');await asyncio.sleep(.3);client.switch_command(2,False);await self.wait_for(lambda:not self.adapters['audio'].muted,'microphone unmute');await asyncio.sleep(.1)
  starts=[];stops=[];audio=[];finished=[]
  async def start(conversation,flags,settings,wake):starts.append((conversation,flags,settings,wake));return 0
  async def stop(abort):stops.append(abort)
  async def capture(data,data2):audio.append((data,data2))
  async def done(result):finished.append(result)
  unsubscribe=client.subscribe_voice_assistant(handle_start=start,handle_stop=stop,handle_audio=capture,handle_announcement_finished=done)
  a=self.adapters['wake'];a.wait_streams()
  for i in range(0,6400,320):a.samples(i)
  await asyncio.sleep(.1);a.wake(4000);await self.wait_for(lambda:len(starts)==1 and audio,'wake and indexed API audio');self.assertEqual((starts[0][0],starts[0][1],starts[0][3]),('',1,'Alexa'),'device-side wake: USE_VAD only, never USE_WAKE_WORD');self.assertEqual((starts[0][2].noise_suppression_level,starts[0][2].auto_gain,starts[0][2].volume_multiplier),(0,0,1.0));self.assertEqual(len(audio[0][0]),640);self.assertEqual(audio[0][0][:2],struct.pack('<h',800));self.assertFalse(audio[0][1])
  for kind in VT:
   client.send_voice_assistant_timer_event(kind,'pinned-timer','tea',60,45,True)
   await self.wait_for(lambda:len([r for r in self.adapters['timer'].calls if r['cmd']=='remote_event'])==int(kind)+1,'ordered timer event')
  self.assertEqual([r['args']['event_type'] for r in self.adapters['timer'].calls if r['cmd']=='remote_event'],[0,1,2,3])
  clears=sum(r['cmd']=='remote_clear' for r in self.adapters['timer'].calls)
  self.assertEqual(clears,1,'startup clear must precede owner timer events')
  client.send_voice_assistant_event(VE.VOICE_ASSISTANT_ERROR,{'code':'fixture-error'});await self.wait_for(lambda:True in stops,'error cancellation');self.assertEqual(sum(r['cmd']=='remote_clear' for r in self.adapters['timer'].calls),clears)
  a.wake(4300);await self.wait_for(lambda:len(starts)==2,'second wake');await asyncio.sleep(.05)
  client.send_voice_assistant_event(VE.VOICE_ASSISTANT_INTENT_END,{'conversation_id':'pinned-conversation','continue_conversation':'1'});client.send_voice_assistant_event(VE.VOICE_ASSISTANT_RUN_END,None);await self.wait_for(lambda:len(starts)==3,'no-TTS continuation');self.assertEqual((starts[-1][0],starts[-1][1],starts[-1][3]),('pinned-conversation',1,None));self.assertEqual(starts[-1][2].volume_multiplier,1.0);self.assertIn(False,stops)
  client.send_voice_assistant_event(VE.VOICE_ASSISTANT_ERROR,None);await self.wait_for(lambda:not json.loads((self.p/'status.json').read_text())['in_progress'],'continued turn cleanup')
  await client.set_voice_assistant_configuration([]);cfg=await client.get_voice_assistant_configuration(3);self.assertEqual(cfg.active_wake_words,[]);self.assertEqual(json.loads(self.config.read_text())['esphome_active_wake_word'],'');self.assertEqual(sum(r['cmd']=='remote_clear' for r in self.adapters['timer'].calls),clears)
  wav=io.BytesIO()
  with wave.open(wav,'wb') as w:w.setnchannels(1);w.setsampwidth(2);w.setframerate(48000);w.writeframes(struct.pack('<h',1900)*1000)
  url=self.http_audio(wav.getvalue());before=len(finished);client.media_player_command(1,media_url=url,announcement=True);end=time.monotonic()+3
  while len(finished)==before and time.monotonic()<end:
   with contextlib.suppress(BlockingIOError):self.busbytes+=os.read(self.busfd,65536)
   await asyncio.sleep(.01)
  self.assertEqual(len(finished),before+1);self.assertTrue(finished[-1].success);self.assertEqual(self.sound(),struct.pack('<h',1900)*2000);self.busbytes.clear()
  announce=asyncio.create_task(client.send_voice_assistant_announcement_await_response(url,4,start_conversation=True))
  while not announce.done():
   with contextlib.suppress(BlockingIOError):self.busbytes+=os.read(self.busfd,65536)
   await asyncio.sleep(.01)
  self.assertTrue((await announce).success);self.assertEqual(self.sound(),struct.pack('<h',1900)*2000);await self.wait_for(lambda:len(starts)==4,'remote START_CONVERSATION with wake disabled');self.assertEqual((starts[-1][0],starts[-1][1],starts[-1][3]),('',1,None));self.assertEqual(starts[-1][2].volume_multiplier,1.0)
  unsubscribe();await self.wait_for(lambda:sum(r['cmd']=='remote_clear' for r in self.adapters['timer'].calls)==clears+1,'unsubscribe ownership cleanup');self.assertFalse(json.loads((self.p/'status.json').read_text())['in_progress'])
  await client.set_voice_assistant_configuration(['alexa']);cfg=await client.get_voice_assistant_configuration(3);self.assertEqual(cfg.active_wake_words,['alexa']);self.assertEqual(json.loads(self.config.read_text())['esphome_active_wake_word'],'alexa');self.assertFalse(any(r['cmd']=='set_word' for r in self.adapters['wake'].calls),'selection writes the selection file and restarts, it does not reload set_word')
  client.subscribe_voice_assistant(handle_start=start,handle_stop=stop,handle_audio=capture);await asyncio.sleep(.05);await client.disconnect();await self.wait_for(lambda:sum(r['cmd']=='remote_clear' for r in self.adapters['timer'].calls)==clears+2,'disconnect ownership cleanup');self.assertFalse(json.loads((self.p/'status.json').read_text())['in_progress']);await client.connect(login=True)
 def test_pinned_plain_real_login_entities_ping_disconnect(self):
  self.s.close();time.sleep(.05)
  async def run():
   client=APIClient('127.0.0.1',self.port,client_info='LibreEcho isolated acceptance',provide_time=False)
   try:
    await client.connect(login=True);info=await client.device_info();self.assertEqual(info.name,'fixture-satellite');self.assertEqual(info.mac_address,'02:00:00:00:00:01');self.assertEqual(info.voice_assistant_feature_flags,61);self.assertEqual(info.bluetooth_proxy_feature_flags,0,'BLE proxy is opt-in (esphome_bluetooth_proxy), off by default')
    self.assertEqual((client.api_version.major,client.api_version.minor),(1,14));entities,services=await client.list_entities_services();self.assertEqual({e.key for e in entities},{1,2,50,404,405,10,11,12,13,20,21,22,30,40,41,42,43,44,46,47,48,49,70,180,184,83,84,85,242,81,82,187,188,190,194,250,251,252,255,*HOUSEHOLD_KEYS});from aioesphomeapi.model import SwitchInfo,SelectInfo,TimeInfo,NumberInfo,EntityCategory;dnd={e.key:e for e in entities if e.key in (46,47,48,49,81,82)};self.assertEqual({k:type(e).__name__ for k,e in dnd.items()},{81:'SwitchInfo',82:'SwitchInfo',46:'SelectInfo',47:'NumberInfo',48:'TimeInfo',49:'TimeInfo'});self.assertEqual(dnd[46].options,['Dim','Off','Night light']);self.assertEqual((dnd[47].min_value,dnd[47].max_value,dnd[47].step),(0.0,100.0,1.0));self.assertEqual(dnd[81].entity_category,EntityCategory.NONE);self.assertTrue(all(dnd[k].entity_category==EntityCategory.CONFIG for k in (82,46,47,48,49)));self.assertEqual(sorted(x.name for x in services),['alarm_music','announce','cancel_alarm','clear_ambient','delete_wake_model','install_wake_model','intercom_end','intercom_start','play_sound','room_eq_sweep','room_ident','set_alarm','set_ambient','set_inbox','set_ring','set_room_eq','set_spoken_audio','sleep_timer','sleep_timer_cancel'])
    from aioesphomeapi.model import ButtonInfo
    cancel=next(e for e in entities if isinstance(e,ButtonInfo));self.assertEqual((cancel.key,cancel.object_id,cancel.name),(404,'cancel_request','Cancel request'))
    from aioesphomeapi.model import MediaPlayerEntityFeature,MediaPlayerInfo
    media=next(e for e in entities if isinstance(e,MediaPlayerInfo));self.assertTrue(media.supports_pause);self.assertEqual(media.feature_flags,int(MediaPlayerEntityFeature.PAUSE|MediaPlayerEntityFeature.PLAY|MediaPlayerEntityFeature.STOP|MediaPlayerEntityFeature.VOLUME_SET|MediaPlayerEntityFeature.VOLUME_MUTE|MediaPlayerEntityFeature.PLAY_MEDIA|MediaPlayerEntityFeature.BROWSE_MEDIA|MediaPlayerEntityFeature.MEDIA_ANNOUNCE))
    await self.exercise_controls_and_voice(client)
    await client._get_connection().send_message_await_response(PingRequest(),PingResponse)
    await client.disconnect()
   finally:await client.disconnect(force=True)
  asyncio.run(asyncio.wait_for(run(),12))
 def test_pinned_client_time_zone_reaches_config_when_followed(self):
  """#371: the pinned client answers GetTimeRequest with the zone HA passes as timezone=hass.config.time_zone."""
  self.s.close();time.sleep(.05);cfg=json.loads(self.config.read_text());cfg['timezone']='UTC';cfg['timezone_source']='home_assistant';self.config.write_text(json.dumps(cfg))
  async def run():
   client=APIClient('127.0.0.1',self.port,client_info='LibreEcho isolated acceptance',timezone='America/Chicago')
   try:
    await client.connect(login=True);client.subscribe_states(lambda state:None)
    await self.wait_for(lambda:json.loads(self.config.read_text()).get('timezone')!='UTC','time zone from GetTimeResponse')
    stored=json.loads(self.config.read_text());self.assertEqual(stored['timezone'],'CST6CDT,M3.2.0,M11.1.0');self.assertEqual(stored['timezone_name'],'')
    await client._get_connection().send_message_await_response(PingRequest(),PingResponse)
   finally:await client.disconnect(force=True)
  asyncio.run(asyncio.wait_for(run(),12))
 def test_pinned_noise_provision_reconnect_wrong_key(self):
  self.s.close();time.sleep(.05);key=bytes(range(32));zero=base64.b64encode(b'\0'*32).decode();encoded=base64.b64encode(key).decode()
  async def run():
   client=APIClient('127.0.0.1',self.port,noise_psk=zero,expected_name='fixture-satellite',provide_time=False)
   try:
    await client.connect(login=True);info=await client.device_info();self.assertTrue(info.api_encryption_provisionable);self.assertTrue(await client.noise_encryption_set_key(key))
   finally:await client.disconnect(force=True)
   await asyncio.sleep(.1)
   self.assertEqual(json.loads(self.config.read_text())['esphome_noise_key'],encoded)
   bad=APIClient('127.0.0.1',self.port,noise_psk=zero,provide_time=False)
   try:
    with self.assertRaises(APIConnectionError):await bad.connect(login=True,log_errors=False)
   finally:await bad.disconnect(force=True)
   await asyncio.sleep(.05)
   plain=APIClient('127.0.0.1',self.port,provide_time=False)
   try:
    with self.assertRaises(APIConnectionError):await plain.connect(login=True,log_errors=False)
   finally:await plain.disconnect(force=True)
   await asyncio.sleep(.05)
   good=APIClient('127.0.0.1',self.port,noise_psk=encoded,provide_time=False)
   try:
    await good.connect(login=True);info=await good.device_info();self.assertFalse(info.api_encryption_provisionable);entities,_=await good.list_entities_services();self.assertEqual({e.key for e in entities},{1,2,50,404,405,10,11,12,13,20,21,22,30,40,41,42,43,44,46,47,48,49,70,180,184,83,84,85,242,81,82,187,188,190,194,250,251,252,255,*HOUSEHOLD_KEYS})
    await self.exercise_controls_and_voice(good)
    await good._get_connection().send_message_await_response(PingRequest(),PingResponse);await good.disconnect()
   finally:await good.disconnect(force=True)
  asyncio.run(asyncio.wait_for(run(),20))
 def test_pinned_settings_numbers_have_limits(self):
  # ListEntitiesNumberResponse: min=6 max=7 step=8 entity_category=10 unit=11 mode=12.
  # Wrong field numbers once left HA with min=max=step=0 (unusable sliders).
  self.s.close();time.sleep(.05)
  async def run():
   from aioesphomeapi.model import EntityCategory,NumberInfo,NumberMode
   client=APIClient('127.0.0.1',self.port,provide_time=False)
   try:
    await client.connect(login=True);entities,_=await client.list_entities_services()
    numbers={e.object_id:e for e in entities if isinstance(e,NumberInfo) and e.key not in HOUSEHOLD_KEYS}
    self.assertEqual(set(numbers),{'reply_volume','volume','wake_word_sensitivity','led_brightness','do_not_disturb_brightness'})
    for n in numbers.values():
     self.assertEqual((n.min_value,n.max_value,n.step),(0,100,1),n.object_id)
     self.assertEqual((n.entity_category,n.mode),(EntityCategory.CONFIG,NumberMode.SLIDER),n.object_id)
     self.assertFalse(n.disabled_by_default,n.object_id)
   finally:await client.disconnect(force=True)
  asyncio.run(asyncio.wait_for(run(),20))
 def test_pinned_reply_volume_number(self):
  # Separate reply volume (#409): a config number that follows the master until set.
  self.s.close();time.sleep(.05)
  async def run():
   from aioesphomeapi.model import EntityCategory,NumberInfo,NumberMode,NumberState
   client=APIClient('127.0.0.1',self.port,provide_time=False)
   try:
    await client.connect(login=True);entities,_=await client.list_entities_services()
    number=next(e for e in entities if isinstance(e,NumberInfo))
    self.assertEqual((number.key,number.object_id,number.name),(50,'reply_volume','Reply volume'))
    self.assertEqual((number.min_value,number.max_value,number.step,number.unit_of_measurement),(0,100,1,'%'))
    self.assertEqual(number.entity_category,EntityCategory.CONFIG);self.assertEqual(number.mode,NumberMode.SLIDER)
    states=[];client.subscribe_states(lambda s:states.append(s) if isinstance(s,NumberState) else None)
    await self.wait_for(lambda:any(s.state==66 for s in states),'reply volume following the master (66)')
    client.number_command(50,25)
    await self.wait_for(lambda:any(r['cmd']=='set_reply_volume' for r in self.adapters['audio'].calls),'set_reply_volume')
    self.assertEqual(self.wait_call('audio','set_reply_volume')['args'],{'volume':25})
    await self.wait_for(lambda:states and states[-1].state==25,'reply volume state 25')
   finally:await client.disconnect(force=True)
  asyncio.run(asyncio.wait_for(run(),10))
# Owner option esphome_server_wake: the pinned client must see a run opened with
# USE_VAD|USE_WAKE_WORD (3) and no phrase, receive mic audio with no device wake
# event, and see the run stop on unsubscribe with the status flag cleared.
class PinnedServerWake(PinnedFixture):
 config_fields={'hostname':'fixture-satellite','wifi_mac':'02:00:00:00:00:01','ha_protocol':'esphome','voice_assistant_mode':1,'esphome_noise_key':'','esphome_server_wake':True}
 def test_pinned_server_wake_streams_and_stops(self):
  self.s.close();time.sleep(.05)
  async def run():
   client=APIClient('127.0.0.1',self.port,client_info='LibreEcho server wake acceptance',provide_time=False)
   try:
    await client.connect(login=True)
    starts=[];stops=[];audio=[]
    async def start(conversation,flags,settings,wake):starts.append((conversation,flags,settings,wake));return 0
    async def stop(abort):stops.append(abort)
    async def capture(data,data2):audio.append((data,data2))
    async def done(result):pass
    unsubscribe=client.subscribe_voice_assistant(handle_start=start,handle_stop=stop,handle_audio=capture,handle_announcement_finished=done)
    a=self.adapters['wake'];a.wait_streams()
    for i in range(0,6400,320):a.samples(i)
    await self.wait_for(lambda:len(starts)==1,'server-wake run start without any device wake event')
    self.assertEqual(starts[0][1],3,'USE_VAD|USE_WAKE_WORD');self.assertEqual(starts[0][2].volume_multiplier,1.0);self.assertFalse(starts[0][3],'no wake phrase is sent in server-wake mode')
    await self.wait_for(lambda:len(audio)>0,'continuous mic audio while the server run is open')
    self.assertTrue(json.loads((self.p/'status.json').read_text())['server_wake_streaming'])
    # Mic mute must end the server run (the client delivers the stop while still subscribed), and unmute must reopen it.
    client.switch_command(2,True);await self.wait_for(lambda:stops==[True],'server-wake stop on microphone mute')
    await asyncio.sleep(.1);self.assertFalse(json.loads((self.p/'status.json').read_text())['server_wake_streaming'])
    client.switch_command(2,False);await self.wait_for(lambda:len(starts)==2,'server-wake restart after unmute')
    self.assertEqual(starts[1][1],3);self.assertEqual(starts[1][2].volume_multiplier,1.0);self.assertFalse(starts[1][3])
    unsubscribe();await client.disconnect()
   finally:await client.disconnect(force=True)
  asyncio.run(asyncio.wait_for(run(),12))
# Owner option esphome_bluetooth_proxy (off by default, see the plain test above): enabling it reports
# PASSIVE_SCAN|ACTIVE_CONNECTIONS|REMOTE_CACHING|CACHE_CLEARING|RAW_ADVERTISEMENTS|STATE_AND_MODE (119) in the
# device info the pinned client parses.
class PinnedBluetoothProxy(PinnedFixture):
 config_fields={'hostname':'fixture-satellite','wifi_mac':'02:00:00:00:00:01','ha_protocol':'esphome','voice_assistant_mode':1,'esphome_noise_key':'','esphome_bluetooth_proxy':True}
 # btd publishes the controller BD_ADDR; the proxy reports it as bluetooth_mac_address so HA keys this Echo's scanner by its radio.
 @property
 def extra_args(self):
  address=self.p/'bluetooth-address';address.write_text('0C:47:C9:12:34:56\n');return ['--bluetooth-address',str(address)]
 def test_pinned_enabled_bluetooth_proxy_reports_flags(self):
  self.s.close();time.sleep(.05)
  async def run():
   client=APIClient('127.0.0.1',self.port,client_info='LibreEcho ble proxy acceptance',provide_time=False)
   try:
    await client.connect(login=True);info=await client.device_info();self.assertEqual(info.bluetooth_proxy_feature_flags,119);self.assertEqual(info.bluetooth_mac_address,'0C:47:C9:12:34:56')
    # FEATURE_STATE_AND_MODE: HA learns the scan mode from scanner state, else it lists "No scanning".
    # The fixture has no btd, so the lease is refused and the state moves from STARTING to FAILED.
    states=[];client.subscribe_bluetooth_scanner_state(states.append);client.subscribe_bluetooth_le_raw_advertisements(lambda advs:None)
    await self.wait_for(lambda:[s.state for s in states][:2]==[BluetoothScannerState.STARTING,BluetoothScannerState.FAILED],'scanner state after subscribe')
    self.assertTrue(all(s.mode==BluetoothScannerMode.PASSIVE for s in states))
    # Without btd an ACTIVE request cannot be honoured: the answer stays FAILED/PASSIVE and the connection stays up.
    n=len(states);client.bluetooth_scanner_set_mode(BluetoothScannerMode.ACTIVE)
    await self.wait_for(lambda:len(states)>n,'scanner state after a mode request')
    self.assertEqual((states[-1].state,states[-1].mode),(BluetoothScannerState.FAILED,BluetoothScannerMode.PASSIVE))
    self.assertEqual((await client.device_info()).name,info.name)
   finally:await client.disconnect(force=True)
  asyncio.run(asyncio.wait_for(run(),12))
# Active connections: the pinned client connects through esphomed to a fake peripheral (tests/fake_gatt.py)
# standing in for the radio, discovers its services and reads, writes and subscribes by handle.
class PinnedBluetoothConnections(PinnedFixture):
 config_fields=PinnedBluetoothProxy.config_fields
 ADDRESS=0xC0FFEE123456
 @property
 def extra_args(self):
  from fake_gatt import Peripheral
  path=str(self.p/'gatt.sock');self.peripheral=Peripheral(path);self.addCleanup(self.peripheral.close);return ['--ble-gatt-socket',path]
 def test_pinned_connection_discovers_reads_writes_and_notifies(self):
  self.s.close();time.sleep(.05)
  async def run():
   from aioesphomeapi.core import BluetoothGATTAPIError
   client=APIClient('127.0.0.1',self.port,client_info='LibreEcho ble connections acceptance',provide_time=False)
   try:
    await client.connect(login=True);info=await client.device_info();flags=info.bluetooth_proxy_feature_flags
    free=[];client.subscribe_bluetooth_connections_free(lambda f,l,a:free.append((f,l,list(a))))
    await self.wait_for(lambda:free and free[-1]==(3,3,[]),'three free connection slots')
    states=[];await client.bluetooth_device_connect(self.ADDRESS,lambda c,m,e:states.append((c,m,e)),timeout=5,feature_flags=flags,address_type=1)
    self.assertEqual(states[0],(True,100,0),'connected with the lower of both ATT MTUs')
    self.assertEqual(self.peripheral.hellos[0],bytes.fromhex('563412eeffc0')+b'\x01','address in ATT order, random')
    self.assertEqual(self.peripheral.client_mtu,247)
    await self.wait_for(lambda:free[-1]==(2,3,[self.ADDRESS]),'one slot taken')
    services=(await client.bluetooth_gatt_get_services(self.ADDRESS)).services
    self.assertEqual([(s.uuid,s.handle) for s in services],[('00001800-0000-1000-8000-00805f9b34fb',1),('0000180f-0000-1000-8000-00805f9b34fb',6),('12345678-1234-5678-1234-56789abcdef0',10)])
    name,=services[0].characteristics;self.assertEqual((name.uuid,name.handle,name.properties,name.descriptors),('00002a00-0000-1000-8000-00805f9b34fb',3,0x02,[]))
    level,=services[1].characteristics;self.assertEqual((level.handle,level.properties),(8,0x12));self.assertEqual([(d.uuid,d.handle) for d in level.descriptors],[('00002902-0000-1000-8000-00805f9b34fb',9)])
    long,=services[2].characteristics;self.assertEqual((long.uuid,long.handle,[d.handle for d in long.descriptors]),('12345678-1234-5678-1234-56789abcdef1',12,[13]))
    self.assertEqual(bytes(await client.bluetooth_gatt_read(self.ADDRESS,3)),b'Fixture')
    self.assertEqual(bytes(await client.bluetooth_gatt_read(self.ADDRESS,12)),bytes(range(256))+bytes(range(44)),'a long read continues with Read Blob')
    self.assertEqual(bytes(await client.bluetooth_gatt_read_descriptor(self.ADDRESS,13)),b'Long')
    value=bytes(reversed(range(200)));await client.bluetooth_gatt_write(self.ADDRESS,12,value,True)
    self.assertEqual(self.peripheral.db.a[12][1],value,'a long write goes as prepared writes');self.assertEqual(self.peripheral.writes[-1][0],'execute')
    await client.bluetooth_gatt_write(self.ADDRESS,12,b'quick',False);await self.wait_for(lambda:self.peripheral.commands==[(12,b'quick')],'write without response')
    notes=[];await client.bluetooth_gatt_start_notify(self.ADDRESS,8,lambda h,d:notes.append((h,bytes(d))))
    await client.bluetooth_gatt_write_descriptor(self.ADDRESS,9,b'\x01\x00');await self.wait_for(lambda:notes==[(8,b'*')],'notification')
    await client.bluetooth_gatt_write_descriptor(self.ADDRESS,9,b'\x02\x00');await self.wait_for(lambda:notes[-1:]==[(8,b'+')],'indication')
    await self.wait_for(lambda:any(p==b'\x1e' for p in self.peripheral.pdus),'indication confirmed')
    with self.assertRaises(BluetoothGATTAPIError):await client.bluetooth_gatt_read(self.ADDRESS,99)
    await client.bluetooth_device_disconnect(self.ADDRESS);await self.wait_for(lambda:free[-1]==(3,3,[]),'slot back after disconnect')
    # The device drops the link: Home Assistant hears connected=false and the slot frees.
    states.clear();await client.bluetooth_device_connect(self.ADDRESS,lambda c,m,e:states.append((c,m,e)),timeout=5,feature_flags=flags,address_type=0)
    self.peripheral.disconnect();await self.wait_for(lambda:states and not states[-1][0],'remote disconnect reported')
    await self.wait_for(lambda:free[-1]==(3,3,[]),'slot back after the device dropped')
    # A client that goes away takes its connections with it.
    await client.bluetooth_device_connect(self.ADDRESS,lambda c,m,e:None,timeout=5,feature_flags=flags,address_type=0)
   finally:await client.disconnect(force=True)
   other=APIClient('127.0.0.1',self.port,client_info='LibreEcho ble connections second client',provide_time=False)
   try:
    await other.connect(login=True);free2=[];other.subscribe_bluetooth_connections_free(lambda f,l,a:free2.append((f,l,list(a))))
    await self.wait_for(lambda:free2 and free2[-1]==(3,3,[]),'slots freed when the first client left')
   finally:await other.disconnect(force=True)
  asyncio.run(asyncio.wait_for(run(),20))
# Owner option esphome_sound_activity_sensor: the pinned client parses the binary sensor (device class sound) and the
# restlessness sensor (%, measurement) esphomed lists, and reads both as missing before any audio.
class PinnedSoundActivity(PinnedFixture):
 config_fields={'hostname':'fixture-satellite','wifi_mac':'02:00:00:00:00:01','ha_protocol':'esphome','voice_assistant_mode':1,'esphome_noise_key':'','esphome_sound_activity_sensor':True}
 def test_pinned_sound_activity_entities(self):
  self.s.close();time.sleep(.05)
  async def run():
   client=APIClient('127.0.0.1',self.port,client_info='LibreEcho sound activity acceptance',provide_time=False)
   try:
    await client.connect(login=True);entities,_=await client.list_entities_services();by={e.key:e for e in entities}
    self.assertEqual(type(by[150]).__name__,'BinarySensorInfo');self.assertEqual((by[150].object_id,by[150].name,by[150].device_class),('sound_activity','Sound activity','sound'))
    self.assertEqual(type(by[151]).__name__,'SensorInfo');self.assertEqual((by[151].object_id,by[151].unit_of_measurement,by[151].accuracy_decimals),('restlessness','%',0))
    states={};client.subscribe_states(lambda st:states.__setitem__(st.key,st))
    await self.wait_for(lambda:150 in states and 151 in states,'sound activity states')
    self.assertTrue(states[150].missing_state);self.assertTrue(states[151].missing_state)
   finally:await client.disconnect(force=True)
  asyncio.run(asyncio.wait_for(run(),12))
class PinnedHousehold(PinnedFixture):
 def test_pinned_household_settings_round_trip(self):
  """The pinned client sees every household setting as a config entity and its commands land where the web API writes."""
  self.s.close();time.sleep(.05)
  async def run():
   from aioesphomeapi.model import EntityCategory,NumberInfo,SelectInfo,SwitchInfo,SwitchState,NumberState,SelectState
   client=APIClient('127.0.0.1',self.port,client_info='LibreEcho household acceptance',provide_time=False)
   try:
    await client.connect(login=True);entities,_=await client.list_entities_services();by={e.key:e for e in entities if e.key in HOUSEHOLD_KEYS}
    self.assertEqual(set(by),HOUSEHOLD_KEYS);self.assertTrue(all(e.entity_category==EntityCategory.CONFIG and not e.disabled_by_default for e in by.values()))
    self.assertIsInstance(by[205],SwitchInfo);self.assertIsInstance(by[203],NumberInfo);self.assertIsInstance(by[226],SelectInfo)
    self.assertEqual((by[213].min_value,by[213].max_value,by[213].step,by[213].unit_of_measurement),(-6.0,6.0,.5,'dB'))
    self.assertEqual(by[226].options,['Play a sound','Start listening','Play or pause','Next track','Previous track','Do nothing'])
    self.assertEqual(by[227].options[-1],'Same as a press')
    states={};client.subscribe_states(lambda st:states.__setitem__(st.key,st) if st.key in HOUSEHOLD_KEYS else None)
    await self.wait_for(lambda:all(k in states for k in (205,203,226)),'household states')
    self.assertIsInstance(states[205],SwitchState);self.assertTrue(states[205].state);self.assertEqual(states[203].state,25.0);self.assertEqual(states[226].state,'Play a sound')
    client.switch_command(205,False);client.number_command(203,45.0);client.select_command(226,'Next track')
    await self.wait_for(lambda:not states[205].state and states[203].state==45.0 and states[226].state=='Next track','household writes reported')
    saved=json.loads(self.config.read_text());self.assertIs(saved['voice_sound_listen'],False);self.assertEqual(saved['voice_whisper_volume'],45);self.assertEqual(saved['button_action'],'next')
    client.number_command(210,35.0);await self.wait_for(lambda:any(r['cmd']=='set_duck_percent' and r['args']=={'percent':35} for r in self.adapters['audio'].calls),'ducking level sent to audiod')
   finally:await client.disconnect(force=True)
  asyncio.run(asyncio.wait_for(run(),15))
if __name__=='__main__':unittest.main(defaultTest='PinnedFixture')
