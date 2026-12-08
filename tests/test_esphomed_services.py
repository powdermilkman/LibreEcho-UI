"""User-defined ESPHome services (#397): announce, play_sound, set_ring, set_ambient and clear_ambient. Real daemon, fake
audiod/ledd sockets, raw frames. Each call reaches the existing daemon command (audiod speak,
audiod sample, ledd pattern); malformed arguments close that client before any change."""
import os,struct,time,unittest
from test_esphomed import Daemon,frame,num,receive,text
from test_esphomed_led_light import all_fields,fixed

ANNOUNCE,PLAY_SOUND,SET_RING,SET_AMBIENT,CLEAR_AMBIENT=60,61,62,66,67
OWNER='esphome-action'

def zigzag(n):return n*2 if n>=0 else -n*2-1
def call(key,*args):
 # ExecuteServiceRequest: fixed32 key, then one ExecuteServiceArgument (field 2) per value.
 body=fixed(1,key)
 for a in args:body+=text(2,a)
 return frame(42,body)
def string_arg(value):return text(4,value)
def int_arg(value):return num(5,zigzag(value))

class Services(Daemon):
 def subscribe(self):
  # As Home Assistant does: list entities (8 services before ListEntitiesDone), then subscribe.
  self.hello();self.s.sendall(frame(11));self.listed=[receive(self.s) for _ in range(102)];self.s.sendall(frame(20))
 def calls(self,kind,cmd):return [r for r in self.adapters[kind].calls if r['cmd']==cmd]
 def ring_calls(self,name=None):
  # Overlay writes owned by the service (the startup stop is one of them).
  return [r['args'] for r in self.calls('led','pattern') if r['args'].get('owner')==OWNER and (name is None or r['args'].get('name')==name)]
 def last_args(self,kind,cmd):
  got=self.calls(kind,cmd);return got[-1]['args'] if got else None
 def wait_for(self,check,seconds=3):
  end=time.monotonic()+seconds
  while time.monotonic()<end:
   value=check()
   if value:return value
   time.sleep(.02)
  self.fail('expected call not seen')
 def assert_closed(self):
  with self.assertRaises(EOFError,msg='malformed call must close the client'):
   for _ in range(100):receive(self.s)
 def fresh_client(self):
  # Each rejected call closes its own client; the daemon keeps serving, so the next case reconnects.
  self.s=self.connect();self.subscribe()

class ServiceList(Services):
 def test_services_are_listed_before_list_entities_done(self):
  self.subscribe()
  self.assertEqual([t for t,_ in self.listed][-81:],[18,97,17,17,103,103,52,49,18,16,107,107,107,49,17,49,49,17,17,17,17,17,49,17,52,49,49,49,49,52,52,52,17,17,52,17,17,17,17,52,52,17,17,17,17,17,17,17,49,49,49,49,17,52,49,52,97,18,107,61,18,41,41,41,41,41,41,41,41,41,41,41,41,41,41,41,41,41,41,41,19])
  # Room EQ (#37) adds its own services between these; pick ours by name, in listing order.
  ours=(b'announce',b'play_sound',b'set_ring',b'set_ambient',b'clear_ambient')
  svc=[f for f in (all_fields(b) for t,b in self.listed if t==41) if dict(f)[1] in ours]
  self.assertEqual([dict(f)[1] for f in svc],[b'announce',b'play_sound',b'set_ring',b'set_ambient',b'clear_ambient'])
  self.assertEqual([struct.unpack('<I',dict(f)[2])[0] for f in svc],[ANNOUNCE,PLAY_SOUND,SET_RING,SET_AMBIENT,CLEAR_AMBIENT])
  announce=[all_fields(v) for k,v in svc[0] if k==3]
  self.assertEqual([dict(a)[1] for a in announce],[b'text'])
  self.assertEqual([dict(a)[2] for a in announce],[3],'text is a STRING argument')
  ring=[all_fields(v) for k,v in svc[2] if k==3]
  self.assertEqual([dict(a)[1] for a in ring],[b'colour',b'effect',b'duration'])
  self.assertEqual([dict(a)[2] for a in ring],[3,3,1],'duration is an INT argument')
  ambient=[all_fields(v) for k,v in svc[3] if k==3]
  self.assertEqual([(dict(a)[1],dict(a)[2]) for a in ambient],[(b'name',3),(b'colour',3),(b'effect',3),(b'brightness',1),(b'minutes',1)])
  clear=[all_fields(v) for k,v in svc[4] if k==3]
  self.assertEqual([(dict(a)[1],dict(a)[2]) for a in clear],[(b'name',3)])

class Announce(Services):
 def test_announce_speaks_text_through_audiod(self):
  self.subscribe();self.s.sendall(call(ANNOUNCE,string_arg('Dinner is ready "now"')))
  self.assertEqual(self.wait_for(lambda:self.last_args('audio','speak')),{'text':'Dinner is ready "now"'})
 def test_long_text_is_spoken_whole(self):
  # #542: text over the old 200-byte cap was refused; a ~900 byte announcement, even all quotes, must reach audiod intact.
  self.subscribe()
  for text in ('Dinner is ready. '*52,'"'*900):
   self.s.sendall(call(ANNOUNCE,string_arg(text)));self.assertEqual(self.wait_for(lambda:self.last_args('audio','speak') if (self.last_args('audio','speak') or {}).get('text')==text else None),{'text':text})
   time.sleep(.2)
 def test_malformed_text_closes_client_without_speaking(self):
  for bad in ('','a'*901,'hi\nthere'):
   self.fresh_client();self.s.sendall(call(ANNOUNCE,string_arg(bad)));self.assert_closed()
  time.sleep(.1);self.assertEqual(self.calls('audio','speak'),[])
  # A refused announcement is named in the daemon log (#542), once per refusal.
  os.set_blocking(self.proc.stderr.fileno(),False);log=self.proc.stderr.read() or b''
  self.assertEqual(log.count(b'esphomed: announce refused: text must be 1 to 900 bytes'),3)
 def test_long_announcement_up_to_the_speak_limit_is_spoken(self):
  # 500 bytes, quotes and all, is accepted whole (#542).
  long='"'*250+'a'*250
  self.subscribe();self.s.sendall(call(ANNOUNCE,string_arg(long)))
  self.assertEqual(self.wait_for(lambda:self.last_args('audio','speak')),{'text':long})

class PlaySound(Services):
 def test_play_sound_plays_the_bundled_sample(self):
  self.subscribe();self.s.sendall(call(PLAY_SOUND,string_arg('action-2')))
  self.assertEqual(self.wait_for(lambda:self.last_args('audio','sample')),{'name':'action-2'})
 def test_unsafe_sound_name_closes_client_without_playing(self):
  for bad in ('../action-1','Action-1','action-1.raw','','a'*49):
   self.fresh_client();self.s.sendall(call(PLAY_SOUND,string_arg(bad)));self.assert_closed()
  time.sleep(.1);self.assertEqual(self.calls('audio','sample'),[])

class SetRing(Services):
 def test_set_ring_sets_the_overlay_then_stops_its_own_owner(self):
  self.subscribe();before=len(self.ring_calls('stop'))
  self.s.sendall(call(SET_RING,string_arg('#ff8000'),string_arg('Pulse'),int_arg(1)))
  self.assertEqual(self.wait_for(lambda:(self.ring_calls('pulse') or [None])[-1]),
                   {'name':'pulse','r':255,'g':128,'b':0,'brightness':100,'repeats':0,'owner':OWNER})
  # The stop must be a new one sent after the duration, not the startup stop.
  self.assertEqual(self.wait_for(lambda:len(self.ring_calls('stop'))>before,seconds=4),True,'the ring must end after its duration')
  self.assertEqual(self.ring_calls('stop')[-1],{'name':'stop','owner':OWNER})
 def test_set_ring_clears_any_leftover_overlay_on_startup(self):
  self.subscribe()
  self.assertIn({'name':'stop','owner':OWNER},self.ring_calls('stop'),'a leftover overlay from before a restart must be stopped')
 def test_invalid_ring_arguments_close_client_without_any_led_write(self):
  cases=[
   (string_arg('red'),string_arg('Solid'),int_arg(1)),
   (string_arg('#ff800'),string_arg('Solid'),int_arg(1)),
   (string_arg('#gg0000'),string_arg('Solid'),int_arg(1)),
   (string_arg('#ff8000'),string_arg('Wobble'),int_arg(1)),
   (string_arg('#ff8000'),string_arg('Solid'),int_arg(0)),
   (string_arg('#ff8000'),string_arg('Solid'),int_arg(301)),
   (string_arg('#ff8000'),string_arg('Solid')),
  ]
  for args in cases:
   self.fresh_client();self.s.sendall(call(SET_RING,*args));self.assert_closed()
  time.sleep(.1);self.assertEqual([a for a in self.ring_calls() if a['name']!='stop'],[],'a malformed ring call must not reach ledd')
 def test_unknown_service_key_closes_client(self):
  self.subscribe();self.s.sendall(call(99,string_arg('x')));self.assert_closed()

class Ambient(Services):
 def test_set_and_clear_reach_ledd(self):
  self.subscribe()
  self.s.sendall(call(SET_AMBIENT,string_arg('rain'),string_arg('#0040ff'),string_arg('Breathe'),int_arg(30),int_arg(90)))
  self.assertEqual(self.wait_for(lambda:self.last_args('led','ambient')),
                   {'action':'set','id':'rain','r':0,'g':64,'b':255,'brightness':30,'effect':'breathe','seconds':5400})
  self.s.sendall(call(SET_AMBIENT,string_arg('door'),string_arg('#ff0000'),string_arg('Solid'),int_arg(100),int_arg(0)))
  self.assertEqual(self.wait_for(lambda:(lambda a:a if a and a.get('id')=='door' else None)(self.last_args('led','ambient'))),
                   {'action':'set','id':'door','r':255,'g':0,'b':0,'brightness':100,'effect':'solid','seconds':0})
  self.s.sendall(call(CLEAR_AMBIENT,string_arg('rain')))
  self.assertEqual(self.wait_for(lambda:(lambda a:a if a and a.get('action')=='clear' else None)(self.last_args('led','ambient'))),{'action':'clear','id':'rain'})
  self.s.sendall(call(CLEAR_AMBIENT,string_arg('all')))
  self.assertEqual(self.wait_for(lambda:(lambda a:a if a and a.get('action')=='clear_all' else None)(self.last_args('led','ambient'))),{'action':'clear_all'})
 def test_invalid_ambient_arguments_close_client_without_any_led_write(self):
  ok=(string_arg('rain'),string_arg('#0040ff'),string_arg('Solid'),int_arg(30),int_arg(0))
  cases=[
   (string_arg('Rain'),)+ok[1:],(string_arg('all'),)+ok[1:],(string_arg('a'*16),)+ok[1:],
   ok[:1]+(string_arg('blue'),)+ok[2:],ok[:2]+(string_arg('Pulse'),)+ok[3:],
   ok[:3]+(int_arg(0),)+ok[4:],ok[:3]+(int_arg(101),)+ok[4:],ok[:4]+(int_arg(-1),),ok[:4]+(int_arg(1441),),ok[:4],
  ]
  for args in cases:
   self.fresh_client();self.s.sendall(call(SET_AMBIENT,*args));self.assert_closed()
  for bad in ('','Rain','../x'):
   self.fresh_client();self.s.sendall(call(CLEAR_AMBIENT,string_arg(bad)));self.assert_closed()
  time.sleep(.1);self.assertEqual(self.calls('led','ambient'),[])

if __name__=='__main__':unittest.main()
