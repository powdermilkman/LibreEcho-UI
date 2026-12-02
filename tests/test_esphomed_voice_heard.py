"""Voice heard binary sensor (localized announcements): on when this device hears sustained voice activity
(waked's VOICE frame flag on frames captured while the device was quiet) or wins a wake word, off after the hold
time. When another Echo wins the wake arbitration (waked's wake_yielded) it follows that winner: off at once, and
speech is ignored for the rest of the turn. Off unless esphome_voice_heard_sensor is set. Real daemon, fake adapters, raw frames."""
import time,unittest
from test_esphomed import Daemon,frame,receive
from test_esphomed_buttons import key_of
from test_esphomed_room_level import BASE,RoomLevel,fields

VOICE=90
BINARY_LIST,BINARY_STATE=12,21
PLAYBACK,VOICE_FLAG=1,2

class Heard(RoomLevel):
 config_fields=dict(BASE,esphome_voice_heard_sensor=True,esphome_voice_heard_hold_seconds=10)

 def binary_listing(self):
  self.hello();self.s.sendall(frame(11));got=[]
  while True:
   t,b=receive(self.s)
   if t==BINARY_LIST:got.append(fields(b))
   if t==19:return got

 def binary_states(self,count,seconds=3):
  got=[];end=time.monotonic()+seconds
  while len(got)<count and time.monotonic()<end:
   self.s.settimeout(.05)
   try:t,b=receive(self.s)
   except TimeoutError:continue
   if t==BINARY_STATE:p=fields(b);got.append((key_of(p[1][0]),bool(p.get(2,[0])[0])))
  self.s.settimeout(3);return got

 def start(self):
  listed=self.binary_listing();self.s.sendall(frame(20))
  self.assertEqual(self.binary_states(1),[(VOICE,False)]);return listed

class HeardOff(Daemon):
 def test_not_listed_by_default(self):
  self.hello();self.s.sendall(frame(11));keys=[]
  while True:
   t,b=receive(self.s)
   if t==BINARY_LIST:keys.append(key_of(fields(b)[2][0]))
   if t==19:break
  self.assertNotIn(VOICE,keys)

class HeardOn(Heard):
 def test_listed_as_a_sound_sensor(self):
  listed=self.start()
  self.assertEqual(len(listed),1);p=listed[0]
  self.assertEqual((key_of(p[2][0]),p[1][0],p[3][0],p[5][0]),(VOICE,b'voice_heard',b'Voice heard',b'sound'))

 def test_sustained_voice_turns_on_then_off_after_the_hold(self):
  self.start()
  self.feed(500,1.2,flags=VOICE_FLAG)
  self.assertEqual(self.binary_states(1,seconds=1),[(VOICE,True)])
  # Hold is 10 s from the last voice; quiet frames do not extend it.
  self.feed(10,3);self.assertEqual(self.binary_states(1,seconds=4),[])
  self.assertEqual(self.binary_states(1,seconds=6),[(VOICE,False)])

 def test_short_blips_and_own_playback_do_not_count(self):
  self.start()
  # One voice frame (80 ms) a second never reaches the 400 ms minimum within a window.
  a=self.adapters['wake'];a.wait_streams()
  for _ in range(3):
   self.feed(500,.08,flags=VOICE_FLAG);self.feed(10,.9)
  # Voice-flagged audio captured while the device plays is its own reply, not a person.
  self.feed(500,2,flags=VOICE_FLAG|PLAYBACK)
  self.assertEqual(self.binary_states(1,seconds=1),[])

 def test_muted_microphone_hears_nothing(self):
  self.start();self.privacy.write_text('1\n')
  self.feed(500,2,flags=VOICE_FLAG)
  self.assertEqual(self.binary_states(1,seconds=1),[])

 def test_a_wake_word_this_device_won_turns_it_on(self):
  self.start();a=self.adapters['wake'];a.wait_streams()
  self.feed(10,.3);a.wake(self.first-160)
  self.assertEqual(self.binary_states(1,seconds=2),[(VOICE,True)])

 def test_another_echo_winning_the_wake_turns_it_off(self):
  self.start();a=self.adapters['wake'];a.wait_streams()
  self.feed(500,1.2,flags=VOICE_FLAG)
  self.assertEqual(self.binary_states(1,seconds=1),[(VOICE,True)])
  a.yielded(self.first)
  self.assertEqual(self.binary_states(1,seconds=2),[(VOICE,False)])
  # The talker keeps speaking to the winner: this Echo stays off.
  self.feed(500,1.5,flags=VOICE_FLAG)
  self.assertEqual(self.binary_states(1,seconds=1),[])

if __name__=='__main__':unittest.main()
