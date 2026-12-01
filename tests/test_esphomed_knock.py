"""Knock commands as a Home Assistant event entity. Real daemon; a "knock <type>" datagram on --button-socket stands
in for buttond. Listed and forwarded only while knock_commands is on. Raw ESPHome frames."""
import unittest
from test_esphomed import frame,receive
from test_esphomed_buttons import ButtonEvents,parse,key_of

KNOCK=24
BASE={'hostname':'fixture-satellite','wifi_mac':'02:00:00:00:00:01','ha_protocol':'esphome','voice_assistant_mode':1,'esphome_noise_key':''}

class KnockOn(ButtonEvents):
 config_fields=dict(BASE,knock_commands=True)
 def listing(self):
  self.hello();self.s.sendall(frame(11));out=[]
  while True:
   t,b=receive(self.s);out.append((t,b))
   if t==19:break
  self.s.sendall(frame(20));self.drain();return out

 def test_listed_with_both_types(self):
  events=[parse(b) for t,b in self.listing() if t==107 and key_of(parse(b)[2][0])==KNOCK]
  self.assertEqual(len(events),1)
  self.assertEqual((events[0][1][0],events[0][3][0]),(b'knock',b'Knock'))
  self.assertEqual(events[0][9],[b'double_knock',b'triple_knock'])

 def test_knocks_reach_home_assistant(self):
  self.listing()
  self.assertEqual(self.events_after('knock double_knock'),[(KNOCK,b'double_knock')])
  self.assertEqual(self.events_after('knock triple_knock'),[(KNOCK,b'triple_knock')])
  for bad in ['knock','knock single_knock','knock double_knock x','knocks double_knock']:
   self.assertEqual(self.events_after(bad),[],bad)
  self.assertEqual(self.events_after('volume_up press'),[(10,b'press')])

class KnockOff(ButtonEvents):
 def test_not_listed_and_not_forwarded(self):
  self.hello();self.s.sendall(frame(11));keys=[]
  while True:
   t,b=receive(self.s)
   if t==107:keys.append(key_of(parse(b)[2][0]))
   if t==19:break
  self.s.sendall(frame(20));self.drain()
  self.assertNotIn(KNOCK,keys)
  self.assertEqual(self.events_after('knock double_knock'),[])

if __name__=='__main__':unittest.main()
