"""soundd (sound events): off unless sound_events is set, and then it reads waked's stream, classifies only
while the room is loud, and reports "sound <event>" datagrams to esphomed's button socket. Real daemon (host
build with the deterministic fake classifier: a constant stream value of (class+1)*64 scores that class),
fake waked, real sockets."""
import json,os,socket,struct,subprocess,tempfile,threading,time,unittest
from pathlib import Path

BIN=os.environ.get('SOUNDD_BIN',str(Path(__file__).resolve().parent.parent/'build'/'libreecho-soundd'))
SMOKE=(393+1)*64  # "Smoke detector, smoke alarm"
DOG=(70+1)*64     # "Bark"
PLAYBACK=1

class FakeWaked:
 def __init__(self,path):
  self.requests=[];self.stream=None;self.stop=False
  self.sock=socket.socket(socket.AF_UNIX);self.sock.bind(path);self.sock.listen();self.sock.settimeout(.1)
  self.thread=threading.Thread(target=self.run,daemon=True);self.thread.start()
 def run(self):
  while not self.stop:
   try:c,_=self.sock.accept()
   except (TimeoutError,OSError):continue
   b=b''
   while b'\n' not in b:
    z=c.recv(1)
    if not z:break
    b+=z
   if not b:c.close();continue
   req=json.loads(b);self.requests.append(req['cmd'])
   c.sendall((json.dumps({'v':1,'id':req['id'],'ok':True,'data':{'streaming':True,'format':'pcm_s16_le','sample_rate':16000,'channels':1,'frame_header_bytes':24,'sample_indexed':True}})+'\n').encode())
   self.stream=c;self.first=0
 def wait_stream(self,seconds=5):
  end=time.monotonic()+seconds
  while self.stream is None and time.monotonic()<end:time.sleep(.02)
  return self.stream is not None
 def feed(self,value,seconds,flags=0,realtime=False):
  # 80 ms frames; faster than real time unless asked, since soundd keys its gate on wall-clock time
  # only for the hold, and windows on samples.
  for _ in range(int(seconds/.08)):
   self.stream.sendall(struct.pack('<IHHQII',0x3153564c,1,flags,self.first,1280,0)+struct.pack('<1280h',*([value]*1280)))
   self.first+=1280
   time.sleep(.08 if realtime else .004)
 def close(self):
  self.stop=True;self.sock.close()
  if self.stream:self.stream.close()

class Soundd(unittest.TestCase):
 config={'sound_events':True}
 model=True
 def setUp(self):
  self.dir=tempfile.TemporaryDirectory();d=Path(self.dir.name)
  self.cfg=d/'web-config.json';self.cfg.write_text(json.dumps(self.config))
  self.privacy=d/'privacy';self.privacy.write_text('0\n')
  self.modelpath=d/'yamnet.onnx'
  if self.model:self.modelpath.write_bytes(b'fake')
  self.waked=FakeWaked(str(d/'wake.sock'))
  self.events=socket.socket(socket.AF_UNIX,socket.SOCK_DGRAM);self.events.bind(str(d/'button.sock'));self.events.settimeout(.1)
  self.log=open(d/'log','w+')
  self.proc=subprocess.Popen([BIN,'--config',str(self.cfg),'--wake-socket',str(d/'wake.sock'),'--button-socket',str(d/'button.sock'),
                              '--model',str(self.modelpath),'--privacy-state',str(self.privacy),'--foreground'],stderr=self.log)
 def tearDown(self):
  self.proc.terminate();self.proc.wait(5);self.waked.close();self.events.close();self.log.close();self.dir.cleanup()
 def received(self,seconds=2):
  got=[];end=time.monotonic()+seconds
  while time.monotonic()<end:
   try:got.append(self.events.recv(64).decode())
   except TimeoutError:pass
  return got
 def logged(self):self.log.flush();return Path(self.log.name).read_text()
 def quiet_then(self,value,seconds=2.5,flags=0):
  self.assertTrue(self.waked.wait_stream(),'soundd did not open the stream');self.waked.feed(1,3);self.waked.feed(value,seconds,flags)

class Off(Soundd):
 config={}
 def test_off_by_default_opens_no_stream_and_loads_no_model(self):
  self.assertFalse(self.waked.wait_stream(2.5),'soundd opened the stream while off')
  self.assertEqual(self.waked.requests,[])

class On(Soundd):
 def test_a_loud_known_sound_is_reported_once(self):
  self.quiet_then(SMOKE)
  self.assertEqual(self.received(),['sound smoke_alarm'])
  self.waked.feed(SMOKE,2)
  self.assertEqual(self.received(1),[],'the cooldown should hold a repeat back')
 def test_the_devices_own_playback_is_never_classified(self):
  self.quiet_then(SMOKE,flags=PLAYBACK)
  self.assertEqual(self.received(),[])
 def test_muted_microphone_is_never_classified(self):
  self.assertTrue(self.waked.wait_stream());self.privacy.write_text('1\n');time.sleep(.7)
  self.waked.feed(1,3);self.waked.feed(DOG,2.5)
  self.assertEqual(self.received(),[])
 def test_turning_it_off_closes_the_stream(self):
  self.assertTrue(self.waked.wait_stream())
  self.cfg.write_text(json.dumps({'sound_events':False}));os.utime(self.cfg,(time.time()+5,time.time()+5))
  self.proc.send_signal(1)  # SIGHUP applies at once; otherwise within 5 s
  end=time.monotonic()+3;closed=False
  while time.monotonic()<end and not closed:
   try:self.waked.stream.settimeout(.2);closed=self.waked.stream.recv(1)==b''
   except TimeoutError:pass
  self.assertTrue(closed,'stream still open after turning sound events off')
  self.assertIn('soundd: off',self.logged())

class Tuned(Soundd):
 config={'sound_events':True,'sound_threshold_dog_bark':95}
 def test_a_raised_threshold_suppresses_the_event(self):
  self.quiet_then(DOG)
  self.assertEqual(self.received(),[])

class NoModel(Soundd):
 model=False
 def test_a_missing_model_is_logged_and_no_stream_is_opened(self):
  self.assertFalse(self.waked.wait_stream(2))
  self.assertIn('cannot load',self.logged())

if __name__=='__main__':unittest.main()
