"""Ring aimed at the talker: esphomed reads micd's beam snapshot and, while the
device listens, tells ledd which way the talker is (ring_direction, owner
esphome). Only directional readings count, the bearing is held through the
reply (the device's own speaker is the loudest sound then), and nothing is sent
with ledd's ring_aim setting off. Real daemon, fake micd and ledd."""
import time,unittest
from test_esphomed import frame,num,text
from test_esphomed_activity import Activity,VOICE,PLAYBACK

def beams(doa,contrast,age=3):return {'running':True,'age_ms':age,'doa_deg':doa,'contrast_db':contrast,'selected_deg':int(doa)//30*30,'beams':[]}

class RingAim(Activity):
 def wait_for(self,predicate,seconds=3):
  end=time.monotonic()+seconds
  while time.monotonic()<end:
   if predicate():return True
   time.sleep(.02)
  return predicate()
 def aims(self):return [r['args'] for r in self.adapters['led'].calls if r['cmd']=='ring_direction']
 def listen(self):
  self.subscribe();a=self.adapters['wake'];a.wait_streams()
  for i in range(0,6400,320):a.samples(i)
  time.sleep(.4);a.wake(4000)
  self.assertEqual(self.events(2),[(VOICE,'wake_word'),(VOICE,'listening')])
  return a
 def reply(self,seconds=0.4):
  self.s.sendall(frame(91));self.s.sendall(frame(92,num(1,12)))
  self.assertEqual(self.events(1),[(VOICE,'thinking')])
  url=self.serve(seconds);self.s.sendall(frame(92,num(1,8)+text(2,text(1,'url')+text(2,url)))+frame(92,num(1,2)))
  self.assertEqual(self.events(4,seconds=seconds+5),[(VOICE,'replying'),(PLAYBACK,'started'),(PLAYBACK,'stopped'),(VOICE,'finished')])

class RingAimOn(RingAim):
 def test_wake_aims_the_ring_at_the_talker_and_holds_it_through_the_reply(self):
  self.adapters['mic'].beams=beams(92.4,9.0)
  self.listen()
  self.assertTrue(self.wait_for(lambda:self.aims()),'no direction sent while listening')
  self.assertEqual(self.aims()[0],{'deg':92,'owner':'esphome'})
  # The talker moves: the bearing follows, smoothed, in steps of at least 8 degrees.
  self.adapters['mic'].beams=beams(150.0,9.0)
  self.assertTrue(self.wait_for(lambda:self.aims()[-1]['deg']>=140),self.aims())
  degs=[a['deg'] for a in self.aims()]
  self.assertEqual(degs,sorted(degs),'the bearing glides towards the new side')
  self.assertTrue(all(b-a>=8 for a,b in zip(degs,degs[1:])),degs)
  self.assertTrue(all(0<=d<360 for d in degs))
  # Once the device stops listening the aim is held: its own reply must not move it.
  self.adapters['mic'].beams=beams(300.0,12.0);sent=len(self.aims())
  self.reply()
  self.assertEqual(len(self.aims()),sent,'the reply moved the aim')
  led=lambda:[r['args'] for r in self.adapters['led'].calls if r['cmd']=='pattern' and r['args'].get('owner')!='wakeword']
  # The release can land just after the voice-finished event, so wait for it.
  self.wait_for(lambda:led()[-1]=={'name':'stop','owner':'esphome'})
  self.assertEqual(led()[-1],{'name':'stop','owner':'esphome'},'the turn releases the ring (and with it the aim)')

 def test_diffuse_sound_does_not_aim_the_ring(self):
  self.adapters['mic'].beams=beams(45.0,1.5)
  self.listen();time.sleep(.6)
  self.assertEqual(self.aims(),[],'a reading without contrast must not aim the ring')
  self.adapters['mic'].beams=beams(45.0,9.0,age=900)
  time.sleep(.5);self.assertEqual(self.aims(),[],'a stale snapshot must not aim the ring')

 def test_bearing_across_the_front_averages_the_short_way(self):
  self.adapters['mic'].beams=beams(350.0,9.0)
  self.listen()
  self.assertTrue(self.wait_for(lambda:self.aims()))
  self.adapters['mic'].beams=beams(20.0,9.0)
  self.assertTrue(self.wait_for(lambda:self.aims()[-1]['deg']<=25),self.aims())
  self.assertTrue(all(d>=340 or d<=25 for d in [a['deg'] for a in self.aims()]),'the bearing swung round the back')

class RingAimOff(RingAim):
 def setUp(self):
  super().setUp();self.adapters['led'].status={'brightness':60,'ring_aim':False}
 def test_setting_off_sends_no_direction_and_stops_polling(self):
  self.adapters['mic'].beams=beams(92.0,9.0)
  self.assertTrue(self.wait_for(lambda:any(r['cmd']=='status' for r in self.adapters['led'].calls),4));time.sleep(2.3)
  polls=len([r for r in self.adapters['mic'].calls if r['cmd']=='beams'])
  self.listen();time.sleep(.6)
  self.assertEqual(self.aims(),[])
  self.assertEqual(len([r for r in self.adapters['mic'].calls if r['cmd']=='beams']),polls,'micd polled with the setting off')

if __name__=='__main__':unittest.main()
