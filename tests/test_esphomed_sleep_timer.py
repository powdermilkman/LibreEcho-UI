"""Sleep timer (keys 185-188): the sleep_timer and sleep_timer_cancel actions, the "Sleep timer" minutes-left sensor and
the "Sleep timer ended" event. The timing (fade curve, hold, restore) is pinned by tests/test_sleep_timer.c; this file
checks the Home Assistant wiring and what reaches audiod and ledd. Real daemon, fake adapters, raw frames. A timer as
long as its fade starts fading at once, which keeps these cases short."""
import os,socket,struct,tempfile,time,unittest
from test_esphomed import Daemon,frame,receive
from test_esphomed_led_light import all_fields,fixed
from test_esphomed_services import Services,call,int_arg

SLEEP,CANCEL,SENSOR,EVENT=185,186,187,188
SENSOR_STATE,EVENT_STATE=25,108

def key_of(raw):return struct.unpack('<I',raw)[0]

class SleepBase(Services):
 # Shared fixture: a control socket for Action presses and an audiod volume of 40.
 def setUp(self):
  self.ctl_dir=tempfile.mkdtemp(prefix='ess-',dir='/tmp');self.ctl=os.path.join(self.ctl_dir,'c.sock');self.extra_args=['--control-socket',self.ctl];super().setUp()
  self.adapters['audio'].volume=40
 def tearDown(self):
  super().tearDown();os.rmdir(self.ctl_dir)
 def traffic(self,seconds):
  # (sensor minutes) and (event type) seen over the next few seconds; other traffic is drained.
  minutes,events=[],[];end=time.monotonic()+seconds
  while time.monotonic()<end:
   self.s.settimeout(.05)
   try:t,b=receive(self.s)
   except (TimeoutError,socket.timeout):continue
   f=dict(all_fields(b))
   if t==SENSOR_STATE and key_of(f[1])==SENSOR:minutes.append(struct.unpack('<f',f[2])[0])
   if t==EVENT_STATE and key_of(f[1])==EVENT:events.append(f[2].decode())
  self.s.settimeout(3);return minutes,events
 def volumes(self):return [r['args']['volume'] for r in self.calls('audio','set_volume')]
 def sleep_glows(self):return [r['args'] for r in self.calls('led','ambient') if r['args'].get('id')=='sleep']

class SleepTimer(SleepBase):

 def test_listed_with_their_arguments(self):
  self.subscribe()
  svc={dict(f)[1]:f for f in (all_fields(b) for t,b in self.listed if t==41)}
  self.assertEqual(key_of(dict(svc[b'sleep_timer'])[2]),SLEEP);self.assertEqual(key_of(dict(svc[b'sleep_timer_cancel'])[2]),CANCEL)
  args=[all_fields(v) for k,v in svc[b'sleep_timer'] if k==3]
  self.assertEqual([(dict(a)[1],dict(a)[2]) for a in args],[(b'minutes',1),(b'fade_seconds',1)])
  self.assertEqual([k for k,v in svc[b'sleep_timer_cancel'] if k==3],[])
  sensors=[dict(all_fields(b)) for t,b in self.listed if t==16]
  sleep=[s for s in sensors if key_of(s[2])==SENSOR][0];self.assertEqual((sleep[1],sleep[3],sleep[6]),(b'sleep_timer',b'Sleep timer',b'min'))
  events=[all_fields(b) for t,b in self.listed if t==107];ended=[e for e in events if key_of(dict(e)[2])==EVENT][0]
  self.assertEqual(dict(ended)[1],b'sleep_timer_ended');self.assertEqual([v for k,v in ended if k==9],[b'finished',b'cancelled'])

 def test_off_reads_zero_minutes(self):
  self.subscribe();self.assertEqual(self.traffic(.5)[0][:1],[0.0])

 def test_fade_steps_volume_down_and_cancel_restores(self):
  self.subscribe();self.traffic(.3);time.sleep(.3)  # one audiod status poll so the volume is known
  self.s.sendall(call(SLEEP,int_arg(1),int_arg(60)))
  minutes,_=self.traffic(2.5)
  self.assertIn(1.0,minutes)
  steps=self.volumes();self.assertTrue(steps,'the fade sets the volume');self.assertEqual(steps,sorted(steps,reverse=True),'volume only falls')
  self.assertLessEqual(steps[0],40);self.assertGreaterEqual(steps[-1],30,'two seconds into a 60 s fade is still loud')
  glow=self.sleep_glows();self.assertTrue(glow,'the ring shows the sleep glow');self.assertEqual(glow[0]['action'],'set');self.assertLessEqual(glow[0]['brightness'],30)
  self.assertGreater(glow[0]['seconds'],0,'the glow expires on its own')
  self.s.sendall(call(CANCEL));minutes,events=self.traffic(1)
  self.assertEqual(events,['cancelled']);self.assertIn(0.0,minutes)
  self.assertEqual(self.volumes()[-1],40,'the volume from before the fade comes back')
  self.assertEqual(self.sleep_glows()[-1],{'action':'clear','id':'sleep'})

 def test_action_button_cancels_during_the_fade(self):
  self.subscribe();self.traffic(.3);time.sleep(.3)
  self.s.sendall(call(SLEEP,int_arg(1),int_arg(60)));self.traffic(1)
  c=socket.socket(socket.AF_UNIX,socket.SOCK_DGRAM);c.sendto(b'cancel',self.ctl);c.close()
  _,events=self.traffic(1);self.assertEqual(events,['cancelled']);self.assertEqual(self.volumes()[-1],40)

 def test_countdown_leaves_volume_and_ring_alone(self):
  self.subscribe();self.traffic(.3)
  self.s.sendall(call(SLEEP,int_arg(30),int_arg(120)));minutes,_=self.traffic(1)
  self.assertIn(30.0,minutes);self.assertEqual(self.volumes(),[]);self.assertEqual(self.sleep_glows(),[])
  self.s.sendall(call(CANCEL));minutes,events=self.traffic(1)
  self.assertEqual(events,['cancelled']);self.assertEqual(self.volumes(),[],'nothing to restore before the fade')

 def test_cancel_when_off_is_quiet(self):
  self.subscribe();self.traffic(.3);self.s.sendall(call(CANCEL));self.assertEqual(self.traffic(.5)[1],[])

 def test_out_of_range_closes_client_without_starting(self):
  for args in ((0,60),(721,60),(10,-1),(10,601)):
   self.fresh_client();self.s.sendall(call(SLEEP,*(int_arg(v) for v in args)));self.assert_closed()
  self.fresh_client();self.s.sendall(call(SLEEP,int_arg(10)));self.assert_closed()
  self.fresh_client();self.assertEqual(self.traffic(.5)[0][:1],[0.0])

if __name__=='__main__':unittest.main()
