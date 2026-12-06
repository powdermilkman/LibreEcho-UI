"""Spoken audio (key 191): Home Assistant's set_spoken_audio(active) holds ledd's music visualiser off while an
audiobook or podcast plays (ledd set_visualizer_hold), releases it, and releases it when Home Assistant leaves.
ledd's side is pinned by tests/test_led_daemon_core.c. Real daemon, fake adapters, raw frames."""
import time,unittest
from test_esphomed_led_light import all_fields
from test_esphomed_services import Services,call
from test_esphomed_intercom import bool_arg
from test_esphomed_sleep_timer import key_of

SPOKEN=191

class SpokenAudio(Services):
 def holds(self):return [r['args']['held'] for r in self.calls('led','set_visualizer_hold')]
 def wait_hold(self,value):
  end=time.monotonic()+2
  while time.monotonic()<end:
   h=self.holds()
   if h and h[-1] is value:return
   time.sleep(.02)
  self.fail(f'ledd hold never became {value}: {self.holds()}')

 def test_listed(self):
  self.subscribe()
  svc={dict(f)[1]:f for f in (all_fields(b) for t,b in self.listed if t==41)}
  self.assertEqual(key_of(dict(svc[b'set_spoken_audio'])[2]),SPOKEN)
  self.assertEqual([(dict(a)[1],dict(a)[2]) for a in (all_fields(v) for k,v in svc[b'set_spoken_audio'] if k==3)],[(b'active',0)])

 def test_released_at_start_then_held_and_released(self):
  self.subscribe();self.wait_hold(False)
  self.s.sendall(call(SPOKEN,bool_arg(True)));self.wait_hold(True)
  n=len(self.holds());time.sleep(.3);self.assertEqual(len(self.holds()),n,'no resend until the refresh is due')
  self.s.sendall(call(SPOKEN,bool_arg(False)));self.wait_hold(False)

 def test_released_when_home_assistant_leaves(self):
  self.subscribe();self.s.sendall(call(SPOKEN,bool_arg(True)));self.wait_hold(True)
  self.s.close();self.wait_hold(False)

 def test_wrong_argument_count_closes_client(self):
  self.subscribe();self.s.sendall(call(SPOKEN));self.assert_closed()

if __name__=='__main__':unittest.main()
