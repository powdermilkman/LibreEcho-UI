"""Home Assistant media player commands: Music Assistant over Sendspin, volume steps, and
commands this speaker ignores. Real daemon, fake audio/radio/Sendspin sockets, raw frames.

Play, pause, stop and toggle go to the radio this speaker plays itself while that is the
active source, and otherwise to the Sendspin companion's `transport` command when a
Music Assistant server is connected. A command with no meaning here must not cost the
whole API connection, and neither must a burst of volume changes."""
import os,pathlib,tempfile,time,unittest
from test_esphomed import Adapter,Daemon,frame,num,receive
from test_esphomed_led_light import all_fields,fixed,flt,float_of

MEDIA=1
PLAY,PAUSE,STOP,MUTE,UNMUTE,TOGGLE,VOLUME_UP,VOLUME_DOWN,ENQUEUE,REPEAT_ONE,REPEAT_OFF,CLEAR,TURN_ON,TURN_OFF=range(14)
def media_command(value):return frame(65,fixed(1,MEDIA)+num(2,1)+num(3,value))
def media_volume(value):return frame(65,fixed(1,MEDIA)+num(4,1)+flt(5,value))

class Commands(Daemon):
 def setUp(self):
  # The socket path must be known before the daemon starts; the base fixture's
  # directory is not, so the companion lives in a directory of its own.
  self.side=tempfile.TemporaryDirectory(prefix='esphomed-ss-',dir=os.environ.get('TMPDIR'))
  self.sendspin_path=pathlib.Path(self.side.name)/'sendspin.sock'
  self.extra_args=['--sendspin-socket',str(self.sendspin_path)]
  self.sendspin=None
  super().setUp()
 def tearDown(self):
  if self.sendspin:self.sendspin.close()
  super().tearDown();self.side.cleanup()
 def serve_sendspin(self,connected=True,playing=True):
  self.sendspin=Adapter(self.sendspin_path,'sendspin');self.set_sendspin(connected,playing)
 def set_sendspin(self,connected,playing):
  self.sendspin.status={'connected':connected,'streaming':playing,
                        'playback':None if not connected else 'playing' if playing else 'stopped',
                        'controls':['play','pause','stop','next','previous'] if connected else []}
 def set_radio(self,playing,paused):
  self.adapters['radio'].status={'playing':playing,'paused':paused,'url':'','title':'','station':''}
 def sent(self,adapter,cmd):return [r for r in adapter.calls if r['cmd']==cmd]
 def wait_sent(self,adapter,cmd,count=1,seconds=3):
  end=time.monotonic()+seconds
  while time.monotonic()<end:
   if len(self.sent(adapter,cmd))>=count:return self.sent(adapter,cmd)[count-1]['args']
   time.sleep(.02)
  self.fail('%s not sent %d time(s): %r'%(cmd,count,adapter.calls[-6:]))
 def settle(self):
  before=len(self.sent(self.sendspin,'status')) if self.sendspin else 0;end=time.monotonic()+5
  while self.sendspin and len(self.sent(self.sendspin,'status'))<before+2 and time.monotonic()<end:time.sleep(.05)
  time.sleep(.6)
 def alive(self):
  self.s.sendall(frame(9));end=time.monotonic()+3
  while time.monotonic()<end:
   if receive(self.s)[0]==10:return True
  return False
 def media_states(self,seconds):
  got=[];end=time.monotonic()+seconds
  while time.monotonic()<end:
   self.s.settimeout(max(.05,end-time.monotonic()))
   try:t,b=receive(self.s)
   except (TimeoutError,OSError):break
   if t==64:
    f=dict(all_fields(b));got.append({'state':f.get(2,0),'volume':round(float_of(f[3])*100) if 3 in f else 0,'muted':bool(f.get(4,0))})
  self.s.settimeout(3);return got

 def test_music_assistant_gets_pause_play_stop_and_toggle(self):
  self.serve_sendspin(True,True);self.hello();self.settle()
  radio=self.adapters['radio']
  self.s.sendall(media_command(PAUSE));self.assertEqual(self.wait_sent(self.sendspin,'transport'),{'action':'pause'})
  self.s.sendall(media_command(STOP));self.assertEqual(self.wait_sent(self.sendspin,'transport',2),{'action':'stop'})
  self.s.sendall(media_command(TOGGLE));self.assertEqual(self.wait_sent(self.sendspin,'transport',3),{'action':'toggle'})
  self.set_sendspin(True,False);self.settle()
  self.s.sendall(media_command(PLAY));self.assertEqual(self.wait_sent(self.sendspin,'transport',4),{'action':'play'})
  self.s.sendall(media_command(TOGGLE));self.assertEqual(self.wait_sent(self.sendspin,'transport',5),{'action':'toggle'})
  time.sleep(.2)
  for cmd in ('pause','resume','stop'):self.assertEqual(self.sent(radio,cmd),[],'the radio was not asked to '+cmd)
  self.assertTrue(self.alive())

 def test_a_stopped_queue_is_not_paused_or_stopped(self):
  # Pause and stop with nothing playing keep their old meaning (the radio), not a Sendspin request.
  self.serve_sendspin(True,False);self.hello();self.settle()
  self.s.sendall(media_command(PAUSE));self.wait_sent(self.adapters['radio'],'pause')
  self.s.sendall(media_command(STOP));self.wait_sent(self.adapters['radio'],'stop')
  self.assertEqual(self.sent(self.sendspin,'transport'),[])

 def test_radio_comes_first_while_it_is_the_active_source(self):
  self.serve_sendspin(True,True);self.set_radio(True,False);self.hello();self.settle()
  radio=self.adapters['radio']
  self.s.sendall(media_command(PAUSE));self.wait_sent(radio,'pause')
  self.s.sendall(media_command(TOGGLE));self.wait_sent(radio,'pause',2)
  self.s.sendall(media_command(STOP));self.wait_sent(radio,'stop')
  # A paused radio is what play resumes, and stop ends; Music Assistant still takes pause.
  self.set_radio(False,True);self.settle()
  self.s.sendall(media_command(PLAY));self.wait_sent(radio,'resume')
  self.s.sendall(media_command(STOP));self.wait_sent(radio,'stop',2)
  self.assertEqual(self.sent(self.sendspin,'transport'),[])
  self.s.sendall(media_command(PAUSE));self.assertEqual(self.wait_sent(self.sendspin,'transport'),{'action':'pause'})

 def test_without_a_server_commands_keep_going_to_the_radio(self):
  radio=self.adapters['radio'];self.hello();time.sleep(.3)
  for value,command in [(PAUSE,'pause'),(PLAY,'resume'),(STOP,'stop'),(TOGGLE,'resume')]:
   before=len(self.sent(radio,command));self.s.sendall(media_command(value));self.wait_sent(radio,command,before+1)
  # A companion that is running with no server connected is the same.
  self.serve_sendspin(False,False);self.settle()
  self.s.sendall(media_command(PAUSE));self.wait_sent(radio,'pause',2)
  self.assertEqual(self.sent(self.sendspin,'transport'),[])
  # A server that connects and then leaves: back to the radio.
  self.set_sendspin(True,True);self.settle()
  self.s.sendall(media_command(PAUSE));self.wait_sent(self.sendspin,'transport')
  self.set_sendspin(False,False);self.settle()
  self.s.sendall(media_command(PAUSE));self.wait_sent(radio,'pause',3)
  self.assertEqual(len(self.sent(self.sendspin,'transport')),1)

 def test_unknown_commands_are_ignored_and_keep_the_connection(self):
  self.hello();time.sleep(.3);audio=self.adapters['audio'];radio=self.adapters['radio']
  for value in (ENQUEUE,REPEAT_ONE,REPEAT_OFF,CLEAR,TURN_ON,TURN_OFF,14,99):
   self.s.sendall(media_command(value));self.assertTrue(self.alive(),'command %d dropped the connection'%value)
  self.assertEqual(self.sent(audio,'set_volume'),[]);self.assertEqual(self.sent(radio,'play'),[])
  for cmd in ('pause','resume','stop'):self.assertEqual(self.sent(radio,cmd),[])
  # The connection still works for a real command.
  self.s.sendall(media_volume(.42));self.assertEqual(self.wait_sent(audio,'set_volume'),{'volume':42})

 def test_volume_up_and_down_step_by_five_and_clamp(self):
  audio=self.adapters['audio'];audio.track=True;audio.volume=66;self.hello();time.sleep(.5)
  self.s.sendall(media_command(VOLUME_UP));self.assertEqual(self.wait_sent(audio,'set_volume'),{'volume':71});time.sleep(.5)
  self.s.sendall(media_command(VOLUME_DOWN));self.assertEqual(self.wait_sent(audio,'set_volume',2),{'volume':66})
  audio.volume=98;time.sleep(.6)
  self.s.sendall(media_command(VOLUME_UP));self.assertEqual(self.wait_sent(audio,'set_volume',3),{'volume':100})
  audio.volume=3;time.sleep(.6)
  self.s.sendall(media_command(VOLUME_DOWN));self.assertEqual(self.wait_sent(audio,'set_volume',4),{'volume':0})
  self.assertTrue(self.alive())

 def test_a_volume_slider_drag_keeps_the_connection_and_lands_on_the_last_value(self):
  # Sixty changes at once are far more than the daemon's job slots.
  audio=self.adapters['audio'];audio.track=True;self.hello();time.sleep(.3)
  self.s.sendall(b''.join(media_volume(i/100) for i in range(20,80)))
  self.assertTrue(self.alive(),'a volume burst dropped the connection')
  end=time.monotonic()+4
  while time.monotonic()<end and getattr(audio,'volume',None)!=79:time.sleep(.05)
  self.assertEqual(audio.volume,79);time.sleep(.5)
  self.assertEqual(self.sent(audio,'set_volume')[-1]['args'],{'volume':79})
  # Out-of-range volumes are still a protocol error.
  self.s.sendall(media_volume(1.5))
  with self.assertRaises((EOFError,OSError)):
   for _ in range(100):receive(self.s)

 def test_mute_clears_when_the_volume_is_raised_elsewhere(self):
  audio=self.adapters['audio'];audio.track=True;audio.volume=40;self.hello();self.s.sendall(frame(20));time.sleep(.5)
  self.s.sendall(media_command(MUTE));self.assertEqual(self.wait_sent(audio,'set_volume'),{'volume':0})
  states=self.media_states(1.5);self.assertTrue(states and states[-1]['muted'] and states[-1]['volume']==0,states)
  # The volume buttons (or Music Assistant) raise the volume: no longer muted.
  audio.volume=25
  states=self.media_states(2.5);self.assertTrue(states and not states[-1]['muted'] and states[-1]['volume']==25,states)
  # Mute again and unmute from Home Assistant: back to the level before the mute.
  self.s.sendall(media_command(MUTE));self.assertEqual(self.wait_sent(audio,'set_volume',2),{'volume':0});self.media_states(.5)
  self.s.sendall(media_command(UNMUTE));self.assertEqual(self.wait_sent(audio,'set_volume',3),{'volume':25})

 def test_music_assistant_playback_shows_as_playing(self):
  # Sendspin audio goes to the engine's framed sink, so the engine's media bus stays idle;
  # Home Assistant must still see the speaker as playing while Music Assistant's queue plays.
  self.serve_sendspin(True,False);self.hello();self.s.sendall(frame(20));self.settle()
  states=self.media_states(1.2);self.assertTrue(states and states[-1]['state']==1,states)
  self.set_sendspin(True,True)
  states=self.media_states(2.5);self.assertTrue(states and states[-1]['state']==2,states)
  self.set_sendspin(True,False)
  states=self.media_states(2.5);self.assertTrue(states and states[-1]['state']==1,states)
  # A server that leaves while playing is not left showing as playing.
  self.set_sendspin(True,True);self.media_states(2.5);self.set_sendspin(False,False)
  states=self.media_states(2.5);self.assertTrue(states and states[-1]['state']==1,states)

if __name__=='__main__':unittest.main()
