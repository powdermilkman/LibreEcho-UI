"""Inbox (keys 189-190): Home Assistant's set_inbox(count) shows in status.json as "inbox" (buttond reads it), an "inbox"
datagram on the control socket fires the Inbox event "read" only while something waits, and the count is forgotten when
Home Assistant disconnects. buttond's side is pinned by tests/test_buttond_events.c. Real daemon, fake adapters."""
import json,os,socket,struct,tempfile,time,unittest
from test_esphomed import receive
from test_esphomed_led_light import all_fields
from test_esphomed_services import call,int_arg
from test_esphomed_sleep_timer import SleepBase,key_of

SET_INBOX,INBOX_EVENT,EVENT_STATE=189,190,108

class Inbox(SleepBase):
 def status(self):return json.loads((self.p/'status.json').read_text())
 def press(self):
  c=socket.socket(socket.AF_UNIX,socket.SOCK_DGRAM);c.sendto(b'inbox',self.ctl);c.close()
 def reads(self,seconds=.6):
  got=[];end=time.monotonic()+seconds
  while time.monotonic()<end:
   self.s.settimeout(.05)
   try:t,b=receive(self.s)
   except (TimeoutError,socket.timeout):continue
   f=dict(all_fields(b))
   if t==EVENT_STATE and key_of(f[1])==INBOX_EVENT:got.append(f[2].decode())
  self.s.settimeout(3);return got
 def wait_inbox(self,value):
  end=time.monotonic()+2
  while time.monotonic()<end:
   if self.status().get('inbox')==value:return
   time.sleep(.02)
  self.fail(f'status inbox never became {value}')

 def test_listed(self):
  self.subscribe()
  svc={dict(f)[1]:f for f in (all_fields(b) for t,b in self.listed if t==41)}
  self.assertEqual(key_of(dict(svc[b'set_inbox'])[2]),SET_INBOX)
  self.assertEqual([(dict(a)[1],dict(a)[2]) for a in (all_fields(v) for k,v in svc[b'set_inbox'] if k==3)],[(b'count',1)])
  events=[dict(all_fields(b)) for t,b in self.listed if t==107];inbox=[e for e in events if key_of(e[2])==INBOX_EVENT][0]
  self.assertEqual((inbox[1],inbox[3]),(b'inbox',b'Inbox'))

 def test_count_reaches_status_and_a_press_reads(self):
  self.subscribe();self.assertEqual(self.status()['inbox'],0)
  self.press();self.assertEqual(self.reads(),[],'nothing waiting: no event')
  self.s.sendall(call(SET_INBOX,int_arg(3)));self.wait_inbox(3)
  self.press();self.assertEqual(self.reads(),['read'])
  self.s.sendall(call(SET_INBOX,int_arg(0)));self.wait_inbox(0)
  self.press();self.assertEqual(self.reads(),[])

 def test_forgotten_when_home_assistant_leaves(self):
  self.subscribe();self.s.sendall(call(SET_INBOX,int_arg(2)));self.wait_inbox(2)
  self.s.close();self.wait_inbox(0)

 def test_out_of_range_closes_client(self):
  for bad in (-1,100):
   self.fresh_client();self.s.sendall(call(SET_INBOX,int_arg(bad)));self.assert_closed()
  self.assertEqual(self.status()['inbox'],0)

if __name__=='__main__':unittest.main()
