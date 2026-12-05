"""Sound activity and restlessness sensors: a binary sensor that turns on when the room's sound rises well above its
own noise floor (held 60 s) and a per-minute restlessness percentage, from the same stream as the room level. Off
unless esphome_sound_activity_sensor is set; frames marked as the device's own playback never count. The decision
rules are pinned by tests/test_sound_activity.c; this file checks the Home Assistant wiring. Real daemon, fake
adapters, raw frames."""
import struct,time,unittest
from test_esphomed import Daemon,frame,receive
from test_esphomed_buttons import key_of
from test_esphomed_room_level import RoomLevel,fields,BASE

ACTIVITY,RESTLESS=150,151
BINARY_LIST,BINARY_STATE,SENSOR_LIST,SENSOR_STATE=12,21,16,25
PLAYBACK=1

def listing(self):
 # Binary sensor and sensor keys listed up to ListEntitiesDone (19), with the binary sensor's device class.
 self.hello();self.s.sendall(frame(11));binary,sensor,classes=[],[],{}
 while True:
  t,b=receive(self.s)
  if t==BINARY_LIST:p=fields(b);k=key_of(p[2][0]);binary.append(k);classes[k]=p.get(5,[b''])[0].decode()
  if t==SENSOR_LIST and key_of(fields(b)[2][0])!=187:sensor.append(key_of(fields(b)[2][0]))  # 187: sleep timer, always listed
  if t==19:return binary,sensor,classes

def updates(self,seconds=3):
 # (key, value or None when missing) for activity and restlessness states; other traffic is drained.
 got=[];end=time.monotonic()+seconds
 while time.monotonic()<end:
  self.s.settimeout(.05)
  try:t,b=receive(self.s)
  except TimeoutError:continue
  if t==BINARY_STATE:
   p=fields(b);got.append((key_of(p[1][0]),None if p.get(3,[0])[0] else bool(p.get(2,[0])[0])))
  elif t==SENSOR_STATE:
   p=fields(b);k=key_of(p[1][0])
   if k==RESTLESS:got.append((k,None if p.get(3,[0])[0] else struct.unpack('<f',p[2][0])[0]))
 self.s.settimeout(3);return got

class SoundActivityOff(Daemon):
 def test_not_listed_by_default(self):
  binary,sensor,_=listing(self)
  self.assertNotIn(ACTIVITY,binary);self.assertNotIn(RESTLESS,sensor)

class SoundActivityOn(RoomLevel):
 config_fields=dict(BASE,esphome_sound_activity_sensor=True)

 def test_listed_and_unknown_until_audio(self):
  binary,sensor,classes=listing(self)
  self.assertEqual(binary,[ACTIVITY]);self.assertEqual(classes[ACTIVITY],'sound');self.assertEqual(sensor,[RESTLESS])
  self.s.sendall(frame(20))
  self.assertEqual(sorted(updates(self,1),key=lambda x:x[0]),[(ACTIVITY,None),(RESTLESS,None)])

 def test_quiet_reads_off_then_a_noise_reads_on(self):
  listing(self);self.s.sendall(frame(20));updates(self,.5)
  self.feed(10,1.5)  # about -70 dBFS: the floor
  self.assertIn((ACTIVITY,False),updates(self,.5))
  self.feed(300,.5)  # +30 dB: someone moving
  self.assertIn((ACTIVITY,True),updates(self,.5))
  self.feed(10,1.5)  # quiet again, but the hold keeps it on
  self.assertEqual(updates(self,.5),[])

 def test_own_playback_is_not_activity(self):
  listing(self);self.s.sendall(frame(20));updates(self,.5)
  self.feed(10,1.5);self.assertIn((ACTIVITY,False),updates(self,.5))
  self.feed(3000,1.5,flags=PLAYBACK)  # loud echo of the device's own sound
  got=updates(self,3.5)
  self.assertNotIn((ACTIVITY,True),got);self.assertIn((ACTIVITY,None),got)  # unknown once quiet audio is stale


class SoundActivityMuted(RoomLevel):
 config_fields=dict(BASE,esphome_sound_activity_sensor=True)
 def test_muted_reads_unknown_even_during_the_hold(self):
  listing(self);self.s.sendall(frame(20));updates(self,.5)
  self.feed(10,1.5);self.feed(300,.5);self.assertIn((ACTIVITY,True),updates(self,.5))
  self.privacy.write_text('1\n')
  self.feed(300,2)  # the stream keeps flowing, but muted audio is never used
  self.assertIn((ACTIVITY,None),updates(self,1))

if __name__=='__main__':unittest.main()
