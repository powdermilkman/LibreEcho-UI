"""Room text entity: the device's room (#64) as a writable ESPHome text entity, so Home Assistant and
the ha-libreecho companion integration can read and change it. Real daemon, fake adapters, raw frames."""
import json,time,unittest
from test_esphomed import Daemon,frame,receive,text
from test_esphomed_buttons import parse,key_of

ROOM=83
BASE={'hostname':'fixture-satellite','wifi_mac':'02:00:00:00:00:01','ha_protocol':'esphome','voice_assistant_mode':1,'esphome_noise_key':''}

class RoomText(Daemon):
 config_fields=dict(BASE,room='Kitchen')
 def listing(self):
  # ListEntitiesTextResponse (type 97) fields, up to ListEntitiesDone (19).
  self.hello();self.s.sendall(frame(11));found=[]
  while True:
   t,b=receive(self.s)
   if t==97 and key_of(parse(b)[2][0])==ROOM:found.append(parse(b))
   if t==19:return found
 def rooms(self,count,seconds=5):
  # TextStateResponse (type 98) as (key, value); other traffic is drained.
  got=[];end=time.monotonic()+seconds
  while len(got)<count and time.monotonic()<end:
   self.s.settimeout(.05)
   try:t,b=receive(self.s)
   except TimeoutError:continue
   if t==98:
    p=parse(b)
    if key_of(p[1][0])==getattr(self,'watch_key',ROOM):got.append((key_of(p[1][0]),p[2][0].decode() if 2 in p else ''))
  self.s.settimeout(3);return got
 def saved(self):return json.loads(self.config.read_text()).get('room')

 def test_room_is_listed_as_config_text_and_published(self):
  listed=self.listing();self.assertEqual(len(listed),1);p=listed[0]
  self.assertEqual((key_of(p[2][0]),p[1][0],p[3][0],p[7][0],p[9][0]),(ROOM,b'room',b'Room',1,48))
  self.s.sendall(frame(20));self.assertEqual(self.rooms(1),[(ROOM,'Kitchen')])

 def test_home_assistant_sets_the_room(self):
  self.listing();self.s.sendall(frame(20));self.rooms(1)
  self.s.sendall(frame(99,b'\x0d'+ROOM.to_bytes(4,'little')+text(2,'Living Room')))
  self.assertEqual(self.rooms(1),[(ROOM,'Living Room')]);self.assertEqual(self.saved(),'Living Room')
  self.s.sendall(frame(99,b'\x0d'+ROOM.to_bytes(4,'little')))  # empty string: proto3 omits it
  self.assertEqual(self.rooms(1),[(ROOM,'')]);self.assertEqual(self.saved(),'')

 def test_invalid_room_is_refused_and_current_value_resent(self):
  self.listing();self.s.sendall(frame(20));self.rooms(1)
  for bad in ('a"b','x'*49,'two\nlines'):
   self.s.sendall(frame(99,b'\x0d'+ROOM.to_bytes(4,'little')+text(2,bad)))
   self.assertEqual(self.rooms(1),[(ROOM,'Kitchen')]);self.assertEqual(self.saved(),'Kitchen')
  self.s.sendall(frame(7));self.assertEqual(receive(self.s)[0],8,'a refused room does not drop the client')

 def test_web_ui_change_reaches_home_assistant(self):
  self.listing();self.s.sendall(frame(20));self.rooms(1)
  cfg=json.loads(self.config.read_text());cfg['room']='Office';self.config.write_text(json.dumps(cfg))
  self.assertEqual(self.rooms(1,seconds=5),[(ROOM,'Office')])


NAME=250
class DeviceName(RoomText):
 """The name given to the Echo in Home Assistant becomes its hostname and ESPHome name (key 250)."""
 watch_key=NAME
 def setUp(self):
  import tempfile,pathlib
  self.hostfile=tempfile.NamedTemporaryFile(prefix='hostname-',delete=False);self.hostfile.close()
  self.extra_args=['--hostname-file',self.hostfile.name];super().setUp()
 def tearDown(self):
  import os
  super().tearDown();os.unlink(self.hostfile.name)
 def name_listing(self):
  self.hello();self.s.sendall(frame(11));found=[]
  while True:
   t,b=receive(self.s)
   if t==97 and key_of(parse(b)[2][0])==NAME:found.append(parse(b))
   if t==19:return found
 def test_room_is_listed_as_config_text_and_published(self):pass
 def test_home_assistant_sets_the_room(self):pass
 def test_invalid_room_is_refused_and_current_value_resent(self):pass
 def test_web_ui_change_reaches_home_assistant(self):pass
 def test_name_is_listed_and_published(self):
  listed=self.name_listing();self.assertEqual(len(listed),1);p=listed[0]
  self.assertEqual((p[1][0],p[3][0],p[7][0],p[9][0]),(b'device_name',b'Device name',1,63))
  self.s.sendall(frame(20));self.assertEqual(self.rooms(1),[(NAME,'fixture-satellite')])
 def test_home_assistant_name_becomes_hostname(self):
  self.name_listing();self.s.sendall(frame(20));self.rooms(1)
  self.s.sendall(frame(99,b'\x0d'+NAME.to_bytes(4,'little')+text(2,'Enrie\u2019s Office  Echo!')))
  self.assertEqual(self.rooms(1),[(NAME,'enries-office-echo')])
  cfg=json.loads(self.config.read_text());self.assertEqual(cfg['hostname'],'enries-office-echo')
  with open(self.hostfile.name) as f:self.assertEqual(f.read(),'enries-office-echo')
  self.s.sendall(frame(9));t,b=receive(self.s)
  while t!=10:t,b=receive(self.s)
  self.assertIn(text(2,'enries-office-echo'),b)
 def test_name_with_nothing_usable_is_refused(self):
  self.name_listing();self.s.sendall(frame(20));self.rooms(1)
  self.s.sendall(frame(99,b'\x0d'+NAME.to_bytes(4,'little')+text(2,'!!!')))
  self.assertEqual(self.rooms(1),[(NAME,'fixture-satellite')]);self.assertEqual(json.loads(self.config.read_text())['hostname'],'fixture-satellite')
if __name__=='__main__':unittest.main()
