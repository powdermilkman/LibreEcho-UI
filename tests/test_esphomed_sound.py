"""Sound events as a Home Assistant event entity. Real daemon; a "sound <type>" datagram on --button-socket stands
in for soundd. Listed and forwarded only while sound_events is on. Raw ESPHome frames."""
import unittest
from test_esphomed import frame,receive
from test_esphomed_buttons import ButtonEvents,parse,key_of

SOUND=120
TYPES=[b'smoke_alarm',b'doorbell',b'dog_bark',b'baby_crying',b'glass_breaking',b'siren']
BASE={'hostname':'fixture-satellite','wifi_mac':'02:00:00:00:00:01','ha_protocol':'esphome','voice_assistant_mode':1,'esphome_noise_key':''}

class SoundOn(ButtonEvents):
 config_fields=dict(BASE,sound_events=True)
 def listing(self):
  self.hello();self.s.sendall(frame(11));out=[]
  while True:
   t,b=receive(self.s);out.append((t,b))
   if t==19:break
  self.s.sendall(frame(20));self.drain();return out

 def test_listed_with_every_type(self):
  events=[parse(b) for t,b in self.listing() if t==107 and key_of(parse(b)[2][0])==SOUND]
  self.assertEqual(len(events),1)
  self.assertEqual((events[0][1][0],events[0][3][0],events[0][5][0]),(b'sound',b'Sound',b'mdi:waveform'))
  self.assertEqual(events[0][9],TYPES)

 def test_sounds_reach_home_assistant(self):
  self.listing()
  for t in TYPES:self.assertEqual(self.events_after('sound '+t.decode()),[(SOUND,t)])
  for bad in ['sound','sound cat','sound doorbell x','sounds doorbell','sound Doorbell']:
   self.assertEqual(self.events_after(bad),[],bad)
  self.assertEqual(self.events_after('volume_up press'),[(10,b'press')])

class SoundOff(ButtonEvents):
 def test_not_listed_and_not_forwarded(self):
  self.hello();self.s.sendall(frame(11));keys=[]
  while True:
   t,b=receive(self.s)
   if t==107:keys.append(key_of(parse(b)[2][0]))
   if t==19:break
  self.s.sendall(frame(20));self.drain()
  self.assertNotIn(SOUND,keys)
  self.assertEqual(self.events_after('sound doorbell'),[])

if __name__=='__main__':unittest.main()
