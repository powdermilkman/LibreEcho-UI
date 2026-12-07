"""Speech-reactive ring: while a reply or announcement plays, esphomed swaps its
thinking pulse for ledd's "speech" pattern (Listening theme, owner esphome) and
sends the loudness of the audio as speech_level, then releases the ring. With
ledd's speech_reactive setting off it sends neither. Real daemon, fake ledd."""
import time,unittest
from test_esphomed import frame,num,text
from test_esphomed_activity import Activity,VOICE,PLAYBACK

class SpeechRing(Activity):
 def wait_for(self,predicate,seconds=3):
  end=time.monotonic()+seconds
  while time.monotonic()<end:
   if predicate():return True
   time.sleep(.02)
  return predicate()
 # The turn also releases waked's wakeword LED owner (at start and on idle); that is not the ring's speech look.
 def led(self):return [r for r in self.adapters['led'].calls if r['cmd'] in ('pattern','speech_level') and r['args'].get('owner')!='wakeword']
 def turn(self,seconds):
  self.subscribe();a=self.adapters['wake'];a.wait_streams()
  for i in range(0,6400,320):a.samples(i)
  time.sleep(.1);a.wake(4000)
  self.assertEqual(self.events(2),[(VOICE,'wake_word'),(VOICE,'listening')])
  self.s.sendall(frame(91));self.s.sendall(frame(92,num(1,12)))
  self.assertEqual(self.events(1),[(VOICE,'thinking')])
  url=self.serve(seconds);self.s.sendall(frame(92,num(1,8)+text(2,text(1,'url')+text(2,url)))+frame(92,num(1,2)))
  self.assertEqual(self.events(4,seconds=seconds+5),[(VOICE,'replying'),(PLAYBACK,'started'),(PLAYBACK,'stopped'),(VOICE,'finished')])

class SpeechRingOn(SpeechRing):
 def test_reply_swaps_the_pulse_for_speech_and_sends_levels(self):
  self.turn(0.8)
  self.assertTrue(self.wait_for(lambda:self.led() and self.led()[-1]['args']=={'name':'stop','owner':'esphome'}),'ring not released after the reply')
  calls=self.led();names=[r['args'].get('name') if r['cmd']=='pattern' else 'level' for r in calls]
  self.assertIn('speech',names);start=names.index('speech')
  self.assertEqual(calls[start]['args'],{'name':'speech','r':72,'g':185,'b':255,'brightness':100,'repeats':0,'profile':'listening','profile_colour':True,'owner':'esphome'})
  self.assertEqual(names.count('speech'),1,'one speech start per reply')
  thinking=[i for i,r in enumerate(calls) if r['cmd']=='pattern' and r['args'].get('profile')=='thinking']
  self.assertTrue(thinking and max(thinking)<start,'the thinking pulse comes first and is not restarted over the reply')
  levels=[r['args'] for r in calls if r['cmd']=='speech_level']
  # 0.8 s of reply at no more than one level per 30 ms; the fixture is a steady tone, so it reads as loud.
  self.assertGreaterEqual(len(levels),8);self.assertLessEqual(len(levels),40)
  self.assertTrue(all(set(l)=={'level','owner'} and l['owner']=='esphome' and 0<=l['level']<=255 for l in levels))
  self.assertGreaterEqual(max(l['level'] for l in levels),200)
  self.assertTrue(all(i>start for i,n in enumerate(names) if n=='level'),'no level before the speech pattern')
  self.assertEqual(names[-1],'stop')

 def test_announcement_also_lights_the_ring(self):
  self.subscribe();url=self.serve(0.5)
  self.s.sendall(frame(119,text(1,url)))
  self.assertEqual(self.events(3),[(PLAYBACK,'started'),(PLAYBACK,'stopped'),(VOICE,'finished')])
  self.assertTrue(self.wait_for(lambda:self.led() and self.led()[-1]['args']=={'name':'stop','owner':'esphome'}))
  self.assertIn('speech',[r['args'].get('name') for r in self.led() if r['cmd']=='pattern'])
  self.assertTrue([r for r in self.led() if r['cmd']=='speech_level'])

class SpeechRingOff(SpeechRing):
 def setUp(self):
  super().setUp();self.adapters['led'].status={'brightness':60,'speech_reactive':False}
 def test_setting_off_keeps_the_pulse_and_sends_no_levels(self):
  # The setting is read back by the status poll (every 2 s).
  self.assertTrue(self.wait_for(lambda:any(r['cmd']=='status' for r in self.adapters['led'].calls),4));time.sleep(2.3)
  self.turn(0.5);time.sleep(.2)
  calls=self.led()
  self.assertNotIn('speech',[r['args'].get('name') for r in calls if r['cmd']=='pattern'])
  self.assertFalse([r for r in calls if r['cmd']=='speech_level'])
  self.assertTrue([r for r in calls if r['cmd']=='pattern' and r['args'].get('profile')=='thinking'])
  self.assertEqual(calls[-1]['args'],{'name':'stop','owner':'esphome'})

if __name__=='__main__':unittest.main()
