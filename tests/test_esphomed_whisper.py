"""Whisper replies: a whispered request (unvoiced, noise-like speech) gets its
spoken reply at voice_whisper_volume % of the normal amplitude; a voiced request
and the switch off both keep the reply at full level. Real daemon, fake adapter
sockets, raw frames, a WAV reply over HTTP and the FIFO playback bus."""
import contextlib,io,math,os,random,struct,time,unittest,wave
from http.server import BaseHTTPRequestHandler,ThreadingHTTPServer
import threading
from test_esphomed import Daemon,frame,num,receive,text

BASE={'hostname':'fixture-satellite','wifi_mac':'02:00:00:00:00:01','ha_protocol':'esphome','voice_assistant_mode':1,'esphome_noise_key':''}
LEVEL=1200

def voiced(count,first=0):
 # 120 Hz sawtooth, a stand-in for a pitched (glottal) voice.
 period=16000/120;return [int(((first+i)%period)/period*12000-6000) for i in range(count)]
def whispered(count,seed=7):
 r=random.Random(seed);return [int(r.uniform(-3000,3000)) for _ in range(count)]

class Whisper(Daemon):
 def reply_url(self):
  wav=io.BytesIO()
  with wave.open(wav,'wb') as w:w.setnchannels(1);w.setsampwidth(2);w.setframerate(48000);w.writeframes(struct.pack('<h',LEVEL)*4800)
  data=wav.getvalue()
  class HTTP(BaseHTTPRequestHandler):
   def do_GET(self):self.send_response(200);self.send_header('Content-Length',str(len(data)));self.end_headers();self.wfile.write(data)
   def log_message(self,*a):pass
  server=ThreadingHTTPServer(('127.0.0.1',0),HTTP);thread=threading.Thread(target=server.serve_forever);thread.start()
  self.addCleanup(server.server_close);self.addCleanup(thread.join,2);self.addCleanup(server.shutdown);return f'http://127.0.0.1:{server.server_port}/tts.wav'
 def turn(self,request):
  # Wake at sample 100, then 1.6 s of request audio, sent while the turn captures.
  self.hello();self.s.sendall(frame(89,num(1,1)+num(2,4)));a=self.adapters['wake'];a.wait_streams();a.samples(0);time.sleep(.1);a.wake(100)
  self.assertEqual(receive(self.s)[0],90);self.s.sendall(frame(91))
  first=320
  for i in range(0,len(request),1280):
   a.pcm(first+i,request[i:i+1280]);time.sleep(.02)
  end=time.monotonic()+3;sent=0
  while time.monotonic()<end and sent<len(request)//320-8:
   self.s.settimeout(.2)
   try:t,b=receive(self.s)
   except TimeoutError:continue
   if t==106:sent+=1
  self.s.settimeout(3)
  self.s.sendall(frame(92,num(1,8)+text(2,text(1,'url')+text(2,self.reply_url())))+frame(92,num(1,2)));end=time.monotonic()+4
  while time.monotonic()<end:
   with contextlib.suppress(BlockingIOError):self.busbytes+=os.read(self.busfd,65536)
   self.s.settimeout(.05)
   try:t,b=receive(self.s)
   except TimeoutError:continue
   if t==120:break
  else:self.fail('reply never drained')
  self.s.settimeout(3);time.sleep(.05)
  with contextlib.suppress(BlockingIOError):self.busbytes+=os.read(self.busfd,65536)
  sound=self.sound();self.assertGreater(len(sound),16000);return struct.unpack('<h',sound[:2])[0]

class Defaults(Whisper):
 def test_whispered_request_gets_a_quiet_reply(self):
  self.assertEqual(self.turn(whispered(25600)),LEVEL*25//100)
 def test_voiced_request_keeps_full_level(self):
  self.assertEqual(self.turn(voiced(25600)),LEVEL)

class Volume(Whisper):
 config_fields=dict(BASE,voice_whisper_volume=50)
 def test_whisper_volume_setting(self):
  self.assertEqual(self.turn(whispered(25600)),LEVEL//2)

class Off(Whisper):
 config_fields=dict(BASE,voice_whisper_replies=False)
 def test_switch_off_keeps_full_level(self):
  self.assertEqual(self.turn(whispered(25600)),LEVEL)

if __name__=='__main__':unittest.main()
