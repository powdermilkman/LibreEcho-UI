"""Media player state from the audio engine's media bus: music from Sendspin (Music Assistant), Bluetooth
or any other sender shows as playing in Home Assistant. Real daemon, private fixture files only; --media-status
points at a temp file standing in for /run/libreecho-audio/status.json. The radio's own paused state and
the satellite's own playback keep priority; a missing or malformed file reads as idle."""
import json,os,pathlib,tempfile,time,unittest
from test_esphomed import Daemon,frame,receive
from test_esphomed_light import fields
IDLE,PLAYING,PAUSED=1,2,3
class MediaSources(Daemon):
 def setUp(self):
  self.media_dir=tempfile.TemporaryDirectory(prefix='esphomed-media-');self.media=pathlib.Path(self.media_dir.name)/'status.json'
  self.extra_args=['--media-status',str(self.media)];super().setUp()
 def tearDown(self):
  super().tearDown();self.media_dir.cleanup()
 def engine(self,text):
  # Atomic, as the audio engine publishes it: never let the daemon see a half-written file.
  tmp=self.media.with_suffix('.tmp');tmp.write_text(text);os.replace(tmp,self.media)
 def state(self,want,seconds=3):
  # The newest MediaPlayerStateResponse (64) within the window; returns once it equals want.
  seen=None;end=time.monotonic()+seconds
  while time.monotonic()<end:
   self.s.settimeout(max(.01,end-time.monotonic()))
   try:t,b=receive(self.s)
   except OSError:break
   if t==64:
    seen=fields(b).get(2,0)
    if seen==want:return seen
  return seen
 def test_media_bus_shows_playing_and_returns_to_idle(self):
  self.hello();self.s.sendall(frame(20));self.assertEqual(self.state(IDLE),IDLE,'no status file reads as idle')
  for source in ('sendspin','bluetooth'):
   self.engine(json.dumps({'state':'playing','active':'media','source':source,'buses':{'media':True,'system':False,'announcement':False,'alarm':False}}))
   self.assertEqual(self.state(PLAYING),PLAYING,source+' on the media bus is playing')
   self.engine(json.dumps({'state':'idle','active':None,'buses':{'media':False,'system':False,'announcement':False,'alarm':False}}));self.assertEqual(self.state(IDLE),IDLE,source+' stopped')
 def test_only_the_media_bus_counts(self):
  self.hello();self.s.sendall(frame(20));self.assertEqual(self.state(IDLE),IDLE)
  # Alarms, system sounds and announcements are not media; nor is a value that is not a real true.
  # The engine publishes {"state","active","buses":{"media","system","announcement","alarm"}}; "media" as
  # the value of "active" or at the top level is not the media bus flag.
  for document in ('{"state":"alarm","active":"alarm","buses":{"media":false,"alarm":true}}',
                   '{"state":"announcing","active":"announcement","buses":{"media":false,"announcement":true}}',
                   '{"state":"playing","active":"media","buses":{"media":"true"}}','{"state":"playing","buses":{"media":1}}',
                   '{"buses":{"media":true}','not json','','{"media":true}','{"nested":{"media":true}}'):
   self.engine(document);time.sleep(.6);self.assertEqual(self.state(IDLE,seconds=.6),IDLE,document)
  self.engine('{"state":"playing","active":"media","buses":{"media":true}}');self.assertEqual(self.state(PLAYING),PLAYING)
  self.media.unlink();self.assertEqual(self.state(IDLE),IDLE,'a removed status file reads as idle')
 def test_paused_radio_keeps_its_state_over_the_media_bus(self):
  self.hello();self.s.sendall(frame(20));self.assertEqual(self.state(IDLE),IDLE)
  self.adapters['radio'].status={'playing':False,'paused':True};self.assertEqual(self.state(PAUSED),PAUSED)
  self.engine('{"state":"playing","active":"media","buses":{"media":true}}');time.sleep(.6);self.assertEqual(self.state(PAUSED,seconds=.6),PAUSED)
if __name__=='__main__':unittest.main()
