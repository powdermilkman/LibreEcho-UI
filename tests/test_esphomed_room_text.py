"""Room text entity: the device's room (#64) as a writable ESPHome text entity, so Home Assistant and
the ha-libreecho companion integration can read and change it. Real daemon, fake adapters, raw frames."""
import json,time,unittest
from test_esphomed import Daemon,frame,receive,text
from test_esphomed_buttons import parse,key_of

ROOM=73
BASE={'hostname':'fixture-satellite','wifi_mac':'02:00:00:00:00:01','ha_protocol':'esphome','voice_assistant_mode':1,'esphome_noise_key':''}

class RoomText(Daemon):
 config_fields=dict(BASE,room='Kitchen')
 def listing(self):
  # ListEntitiesTextResponse (type 97) fields, up to ListEntitiesDone (19).
  self.hello();self.s.sendall(frame(11));found=[]
  while True:
   t,b=receive(self.s)
   if t==97:found.append(parse(b))
   if t==19:return found
 def rooms(self,count,seconds=5):
  # TextStateResponse (type 98) as (key, value); other traffic is drained.
  got=[];end=time.monotonic()+seconds
  while len(got)<count and time.monotonic()<end:
   self.s.settimeout(.05)
   try:t,b=receive(self.s)
   except TimeoutError:continue
   if t==98:p=parse(b);got.append((key_of(p[1][0]),p[2][0].decode() if 2 in p else ''))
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

if __name__=='__main__':unittest.main()
