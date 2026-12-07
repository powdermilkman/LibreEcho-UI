"""Echo intercom in esphomed: Home Assistant's intercom_start/intercom_end actions, the "intercom" call
state text sensor, call tones and ring, speech out to the peer and the peer's audio onto the playback bus,
and the ways a call ends (Home Assistant, the stop word, the peer). The peer Echo is a UDP socket here
speaking the intercom.h packet format. Real daemon, fake adapter sockets, raw frames, the FIFO bus."""
import contextlib,json,os,socket,struct,time,unittest
from test_esphomed import Daemon,frame,num,receive,text
from test_esphomed_buttons import parse,key_of
from test_esphomed_services import call,string_arg

START,END,STATE=182,183,184
TOKEN='00112233445566778899aabbccddeeff'
OWNER='intercom'

def bool_arg(value):return num(1,1) if value else b''
def packet(kind,seq,token=TOKEN,samples=()):
 return b'LEIC'+bytes([1,kind])+struct.pack('<H',seq)+bytes.fromhex(token)+struct.pack('<'+'h'*len(samples),*samples)
def free_udp():
 s=socket.socket(socket.AF_INET,socket.SOCK_DGRAM);s.bind(('127.0.0.1',0));p=s.getsockname()[1];s.close();return p

class Intercom(Daemon):
 def setUp(self):
  self.peer=socket.socket(socket.AF_INET,socket.SOCK_DGRAM);self.peer.bind(('127.0.0.1',0));self.peer.setblocking(False)
  self.local=free_udp();self.extra_args=['--intercom-port',str(self.local),'--intercom-peer-port',str(self.peer.getsockname()[1])]
  self.got=[];self.states=[];super().setUp()
 def tearDown(self):
  super().tearDown();self.peer.close()
 def subscribe(self):
  self.hello();self.s.sendall(frame(11));self.listed=[]
  while True:
   t,b=receive(self.s);self.listed.append((t,b))
   if t==19:break
  self.s.sendall(frame(20));self.adapters['wake'].wait_streams()
 def pump(self,seconds,until=None):
  # Drain the bus, the peer socket and the client; stop early once until() holds.
  end=time.monotonic()+seconds
  while time.monotonic()<end:
   with contextlib.suppress(BlockingIOError):self.busbytes+=os.read(self.busfd,1<<20)
   with contextlib.suppress(BlockingIOError):
    while True:self.got.append(self.peer.recv(2048))
   self.s.settimeout(.01)
   try:
    t,b=receive(self.s)
    if t==27:
     p=parse(b)
     if key_of(p[1][0])==STATE:self.states.append(p[2][0].decode())
   except TimeoutError:pass
   self.s.settimeout(3)
   if until and until():return True
  return False
 def wait(self,check,seconds=3,message='condition not reached'):
  if not self.pump(seconds,check):self.fail(message)
 def start(self,caller=False,peer='127.0.0.1',token=TOKEN,room='Kitchen'):
  self.s.sendall(call(START,string_arg(peer),string_arg(token),bool_arg(caller),string_arg(room)))
 def send_peer(self,kind,seq,**kw):self.peer.sendto(packet(kind,seq,**kw),('127.0.0.1',self.local))
 def ring(self):return [r['args'] for r in self.adapters['led'].calls if r['cmd']=='pattern' and r['args'].get('owner')==OWNER]
 def audio_out(self):return [g for g in self.got if len(g)==664 and g[4:6]==b'\1\1']
 def byes(self):return [g for g in self.got if len(g)==24 and g[4:6]==b'\1\2']
 def nonzero(self):
  b=bytes(self.busbytes[:len(self.busbytes)//2*2]);return [v for v in struct.unpack('<'+'h'*(len(b)//2),b) if v]
 def open_call(self):
  self.subscribe();self.wait(lambda:self.states[-1:]==['idle'],message='idle state on subscribe')
  self.start();self.wait(lambda:'calling' in self.states,message='calling state')

class Listing(Intercom):
 def test_state_sensor_and_actions_are_listed(self):
  self.subscribe()
  sensors=[parse(b) for t,b in self.listed if t==18]
  ours=[p for p in sensors if key_of(p[2][0])==STATE]
  self.assertEqual(len(ours),1);self.assertEqual(ours[0][1][0],b'intercom')
  services={}
  for t,b in self.listed:
   if t==41:
    p=parse(b);services[p[1][0]]=(key_of(p[2][0]),[(parse(a)[1][0].decode(),parse(a).get(2,[0])[0]) for a in p.get(3,[])])
  self.assertEqual(services[b'intercom_start'],(START,[('peer',3),('token',3),('caller',0),('peer_room',3)]))
  self.assertEqual(services[b'intercom_end'],(END,[]))

class Call(Intercom):
 def test_call_both_ways_then_home_assistant_hangs_up(self):
  self.open_call()
  # Ring on and the start tone on the bus, at once: a drop-in call is never silent.
  self.wait(lambda:any(r['name']=='solid' for r in self.ring()),message='call ring')
  self.wait(lambda:len(self.nonzero())>1000,message='start tone on the bus')
  # Local speech goes to the peer, frame for frame, with the session token.
  a=self.adapters['wake'];speech=[(i*37)%4000-2000 for i in range(3200)]
  # The room is not heard until its own tone has finished: silence goes out until then.
  def spoken():
   for i in range(0,3200,320):a.pcm(10000+i,speech[i:i+320]);time.sleep(.01)
   return tuple(speech[320:640]) in [struct.unpack('<320h',g[24:]) for g in self.audio_out()]
  end=time.monotonic()+6;heard=False
  while not heard and time.monotonic()<end:heard=spoken() or self.pump(.2,lambda:False)
  self.assertTrue(heard,'speech sent to the peer once the tone has finished')
  frames=[struct.unpack('<320h',g[24:]) for g in self.audio_out()]
  self.assertTrue(all(g[8:24]==bytes.fromhex(TOKEN) for g in self.audio_out()))
  self.assertEqual(frames[0],(0,)*320,'nothing of the room is sent while the tone plays')
  # The peer's audio plays on the bus once heard: the state turns connected.
  self.busbytes.clear()
  for seq in range(40):self.send_peer(1,seq,samples=[3000]*320);time.sleep(.005)
  self.wait(lambda:'connected' in self.states,message='connected state')
  self.wait(lambda:self.nonzero().count(3000)>2000,message='peer audio on the bus')
  self.assertTrue(any(h.get('active') for h in [r['args'] for r in self.adapters['wake'].calls if r['cmd']=='set_stop']),'stop word held during the call')
  # Home Assistant's intercom_end: the peer is told, the state returns to idle, the ring stops, the end tone plays.
  self.busbytes.clear();self.s.sendall(call(END))
  self.wait(lambda:self.byes() and self.states[-1]=='idle',message='bye and idle')
  self.wait(lambda:any(r['name']=='stop' for r in self.ring()),message='ring stopped')
  self.wait(lambda:len(self.nonzero())>1000,message='end tone on the bus')

 def test_stop_word_hangs_up(self):
  self.open_call();self.pump(.3)
  self.adapters['wake'].streams['subscribe'].sendall((json.dumps({'v':1,'event':'stop_detected','data':{'detection_sample':500,'score':.9,'cutoff':.5}})+'\n').encode())
  self.wait(lambda:self.byes() and self.states[-1]=='idle',message='stop word ends the call')

 def test_peer_hang_up_ends_the_call(self):
  self.open_call()
  for seq in range(5):self.send_peer(1,seq,samples=[1000]*320)
  self.wait(lambda:'connected' in self.states)
  self.got.clear();self.send_peer(2,5)
  self.wait(lambda:self.states[-1]=='idle',message='peer bye ends the call')
  self.pump(.2);self.assertEqual(self.byes(),[],'no bye back to a peer that hung up')

 def test_wrong_token_and_second_call_are_ignored(self):
  self.open_call()
  for seq in range(5):self.send_peer(1,seq,token='ff'*16,samples=[1000]*320)
  self.start(token='ab'*16,room='Office');self.pump(.5)
  self.assertNotIn('connected',self.states);self.assertEqual(self.states[-1],'calling')
  for seq in range(5):self.send_peer(1,seq,samples=[1000]*320)
  self.wait(lambda:'connected' in self.states,message='the first call still connects')

class OwnReplyFirst(Intercom):
 def test_call_waits_for_this_echos_turn(self):
  # The caller's own turn ("Calling the kitchen") is still running: the call stays set up but closed.
  self.subscribe();self.pump(.2);self.s.sendall(frame(89,num(1,1)+num(2,4)));a=self.adapters['wake'];a.samples(0);time.sleep(.1);a.wake(100)
  end=time.monotonic()+3
  while receive(self.s)[0]!=90:self.assertLess(time.monotonic(),end,'voice turn not started')
  self.s.sendall(frame(91))
  self.start(caller=True);self.wait(lambda:'calling' in self.states)
  self.pump(.5);self.assertEqual(self.ring(),[]);self.assertEqual(self.audio_out(),[])
  # Turn over: the call opens.
  self.s.sendall(frame(62,b'\x0d'+struct.pack('<I',404)))
  self.wait(lambda:any(r['name']=='solid' for r in self.ring()),message='call opens after the turn')

class Malformed(Intercom):
 def closed(self):
  with self.assertRaises(EOFError):
   for _ in range(100):receive(self.s)
 def test_bad_address(self):
  self.subscribe();self.start(peer='kitchen.local');self.closed()
 def test_bad_token(self):
  self.subscribe();self.start(token='1234');self.closed()

if __name__=='__main__':unittest.main()
