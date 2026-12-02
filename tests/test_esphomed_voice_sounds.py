"""Voice sounds and follow-up turns: the satellite asks audiod for the listen,
followup, end and error earcons at the right moments, honours the voice_sounds
settings, ends an unanswered follow-up quietly, and shows a follow-up on the
ring differently from a wake. Real daemon, fake adapter sockets, raw frames."""
import json,time,unittest
from test_esphomed import Daemon,frame,num,receive,text

BASE={'hostname':'fixture-satellite','wifi_mac':'02:00:00:00:00:01','ha_protocol':'esphome','voice_assistant_mode':1,'esphome_noise_key':''}

def event(kind,**data):
 body=num(1,kind)
 for k,v in data.items():body+=text(2,text(1,k)+text(2,v))
 return frame(92,body)

class VoiceSounds(Daemon):
 def earcons(self):return [r['args']['name'] for r in self.adapters['audio'].calls if r['cmd']=='earcon']
 def patterns(self):return [r['args'] for r in self.adapters['led'].calls if r['cmd']=='pattern']
 def wait_for(self,predicate,seconds=3,message='condition not reached'):
  end=time.monotonic()+seconds
  while time.monotonic()<end:
   if predicate():return
   time.sleep(.02)
  self.fail(message)
 def start_turn(self):
  self.hello();self.s.sendall(frame(89,num(1,1)+num(2,4)));a=self.adapters['wake'];a.wait_streams();a.samples(0);time.sleep(.1);a.wake(100)
  self.assertEqual(receive(self.s)[0],90);self.s.sendall(frame(91))
 def follow_up(self):
  # A reply without TTS that asks a question: the device reopens the mic with the same conversation.
  self.start_turn()
  self.s.sendall(event(6,conversation_id='fixture-conversation',continue_conversation='1')+event(2))
  for _ in range(10):
   t,b=receive(self.s)
   if t==90:break
  self.assertEqual(t,90);self.assertIn(text(2,'fixture-conversation'),b);self.s.sendall(frame(91))
 def stop_sent(self,seconds=3):
  # VoiceAssistantRequest start=false: the daemon told Home Assistant to stop the run.
  end=time.monotonic()+seconds
  while time.monotonic()<end:
   self.s.settimeout(max(.05,end-time.monotonic()))
   try:t,b=receive(self.s)
   except (TimeoutError,OSError):break
   if t==90 and num(1,1) not in b:self.s.settimeout(3);return True
  self.s.settimeout(3);return False

class Defaults(VoiceSounds):
 def test_wake_plays_listen_and_failure_plays_error(self):
  self.start_turn()
  self.wait_for(lambda:self.earcons()==['listen'],message='listen earcon not requested')
  self.s.sendall(event(12));time.sleep(.2)
  self.assertEqual(self.earcons(),['listen'],'end earcon is opt-in')
  self.s.sendall(event(0,code='intent-failed',message='fixture'))
  self.wait_for(lambda:self.earcons()==['listen','error'],message='error earcon not requested')
  self.wait_for(lambda:any(p.get('name')=='flash' and p.get('profile')=='error' for p in self.patterns()),message='error flash missing')
 def test_unanswered_wake_turn_still_reports_an_error(self):
  self.start_turn();self.s.sendall(event(0,code='stt-no-text-recognized',message='fixture'))
  self.wait_for(lambda:'error' in self.earcons(),message='a wake turn with no speech is still a failure')
 def test_follow_up_has_its_own_sound_and_steady_ring(self):
  self.follow_up()
  self.wait_for(lambda:self.earcons()==['listen','followup'],message='followup earcon not requested')
  self.wait_for(lambda:any(p.get('name')=='solid' and p.get('profile')=='listening' for p in self.patterns()),message='follow-up ring not steady')
 def test_unanswered_follow_up_ends_quietly(self):
  self.follow_up();self.s.sendall(event(0,code='stt-no-text-recognized',message='fixture'))
  self.wait_for(lambda:any(p.get('name')=='stop' and p.get('owner')=='esphome' for p in self.patterns()[-2:]),message='ring not returned to idle')
  time.sleep(.2);self.assertNotIn('error',self.earcons());self.assertFalse(any(p.get('profile')=='error' for p in self.patterns()))
  self.assertEqual(json.loads((self.p/'status.json').read_text()).get('in_progress'),False)
 def test_user_cancel_is_silent(self):
  self.start_turn();self.s.sendall(frame(62,b'\x0d'+(404).to_bytes(4,'little')));time.sleep(.3)
  self.assertNotIn('error',self.earcons())

class FollowUpWindow(VoiceSounds):
 config_fields=dict(BASE,voice_followup_seconds=2)
 def test_follow_up_gives_up_without_speech(self):
  self.follow_up();started=time.monotonic()
  self.assertTrue(self.stop_sent(4),'follow-up never gave up');self.assertGreater(time.monotonic()-started,1.5)
  time.sleep(.2);self.assertNotIn('error',self.earcons())
 def test_follow_up_keeps_listening_once_speech_starts(self):
  self.follow_up();self.s.sendall(event(11))
  self.assertFalse(self.stop_sent(3),'follow-up stopped although speech started')

class EndSound(VoiceSounds):
 config_fields=dict(BASE,voice_sound_end=True,voice_sound_error=False)
 def test_end_plays_when_capture_ends_and_error_can_be_off(self):
  self.start_turn();self.s.sendall(event(12))
  self.wait_for(lambda:self.earcons()==['listen','end'],message='end earcon not requested')
  self.s.sendall(event(0,code='intent-failed',message='fixture'));time.sleep(.3)
  self.assertEqual(self.earcons(),['listen','end'])

class WebChange(VoiceSounds):
 def test_web_change_applies_without_a_restart(self):
  # The web API writes the config file; the daemon re-reads voice sounds on its settings poll.
  saved=json.loads(self.config.read_text());saved['voice_sounds']=False;self.config.write_text(json.dumps(saved));time.sleep(2.5)
  self.start_turn();time.sleep(.3);self.assertEqual(self.earcons(),[])

class SoundsOff(VoiceSounds):
 config_fields=dict(BASE,voice_sounds=False)
 def test_master_switch_silences_everything(self):
  self.follow_up();self.s.sendall(event(0,code='intent-failed',message='fixture'));time.sleep(.3)
  self.assertEqual(self.earcons(),[])

if __name__=='__main__':unittest.main()
