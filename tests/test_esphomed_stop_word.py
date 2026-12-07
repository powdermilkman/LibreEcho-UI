"""Stop word in Home Assistant mode: while a reply or announcement plays the
satellite holds waked's stop word, and a heard "stop" ends the playback
quietly, tells Home Assistant the run is over, and dismisses ringing timers.
A stop is never a wake. Real daemon, fake adapter sockets, raw frames."""
import contextlib,io,json,os,struct,threading,time,unittest,wave
from http.server import BaseHTTPRequestHandler,ThreadingHTTPServer
from test_esphomed import Daemon,frame,num,receive,text

class StopWord(Daemon):
 def setUp(self):
  super().setUp()
  wav=io.BytesIO()
  with wave.open(wav,'wb') as w:w.setnchannels(1);w.setsampwidth(2);w.setframerate(48000);w.writeframes(struct.pack('<h',1500)*48000*4)
  data=wav.getvalue()
  class HTTP(BaseHTTPRequestHandler):
   def do_GET(self):self.send_response(200);self.send_header('Content-Length',str(len(data)));self.end_headers();self.wfile.write(data)
   def log_message(self,*a):pass
  self.server=ThreadingHTTPServer(('127.0.0.1',0),HTTP);self.thread=threading.Thread(target=self.server.serve_forever);self.thread.start()
  self.url=f'http://127.0.0.1:{self.server.server_port}/long.wav'
 def tearDown(self):
  self.server.shutdown();self.thread.join(2);self.server.server_close();super().tearDown()
 def holds(self):return [r['args'] for r in self.adapters['wake'].calls if r['cmd']=='set_stop']
 def dismissals(self):return [r for r in self.adapters['timer'].calls if r['cmd']=='dismiss_all']
 def drain(self,seconds):
  end=time.monotonic()+seconds
  while time.monotonic()<end:
   with contextlib.suppress(BlockingIOError):self.busbytes+=os.read(self.busfd,65536)
   time.sleep(.02)
 def wait_for(self,predicate,seconds=3,message='condition not reached'):
  end=time.monotonic()+seconds
  while time.monotonic()<end:
   if predicate():return
   with contextlib.suppress(BlockingIOError):self.busbytes+=os.read(self.busfd,65536)
   time.sleep(.02)
  self.fail(message)
 def stop(self):self.adapters['wake'].streams['subscribe'].sendall((json.dumps({'v':1,'event':'stop_detected','data':{'detection_sample':500,'score':.9,'cutoff':.5}})+'\n').encode())
 def subscribe(self):
  self.hello();self.s.sendall(frame(89,num(1,1)+num(2,4)));a=self.adapters['wake'];a.wait_streams();a.samples(0)
 def in_progress(self):return json.loads((self.p/'status.json').read_text()).get('in_progress')
 def test_idle_device_does_not_hold_the_stop_word(self):
  self.subscribe();time.sleep(.5)
  self.assertTrue(all(h=={'owner':'esphome','active':False} for h in self.holds()),self.holds())
 def test_stop_ends_an_announcement_and_releases_the_hold(self):
  self.subscribe();self.s.sendall(frame(119,text(1,self.url)))
  self.wait_for(lambda:{'owner':'esphome','active':True} in self.holds(),message='playback did not hold the stop word')
  self.wait_for(lambda:self.in_progress() is True,message='announcement did not start')
  self.stop()
  messages=[];end=time.monotonic()+3;self.s.settimeout(.1)
  while time.monotonic()<end and 120 not in [t for t,_ in messages]:
   with contextlib.suppress(BlockingIOError):self.busbytes+=os.read(self.busfd,65536)
   with contextlib.suppress(TimeoutError):messages.append(receive(self.s))
  self.s.settimeout(3)
  # The announcement reports it did not finish, and nothing starts listening.
  self.assertIn((120,num(1,0)),messages);self.assertNotIn(90,[t for t,b in messages if b!=num(1,0)])
  self.wait_for(lambda:self.in_progress() is False,message='announcement still in progress after stop')
  self.wait_for(lambda:self.holds()[-1]=={'owner':'esphome','active':False},message='stop word still held after playback ended')
  self.wait_for(lambda:len(self.dismissals())==1,message='ringing timers were not dismissed')
  # The tail of "stop" cannot start a turn either.
  self.adapters['wake'].wake(600);time.sleep(.3);self.s.settimeout(.2)
  with contextlib.suppress(TimeoutError):
   t,b=receive(self.s);self.assertFalse(t==90 and num(1,1) in b,'a wake right after stop started a turn')
 def test_stop_while_idle_only_dismisses_timers(self):
  self.subscribe();time.sleep(.2);self.stop()
  self.wait_for(lambda:len(self.dismissals())==1,message='a stop while idle must still silence a ringing timer')
  self.s.settimeout(.3)
  with self.assertRaises(TimeoutError):receive(self.s)
  self.assertFalse(self.in_progress())

if __name__=='__main__':unittest.main()
