"""Do not disturb as Home Assistant entities (src/dnd.h): the mode switch and, in the config
category, its schedule switch, start and end times, ring-while-quiet select and quiet brightness.
dnd.json is the state: HA commands rewrite it and tell ledd, a change made elsewhere reaches HA,
and announcements are declined while the mode is on unless they are allowed.
Real daemon, fake adapter sockets, raw frames."""
import json,os,struct,time,unittest
from test_esphomed import Daemon,frame,num,receive,text
from test_esphomed_led_light import all_fields,float_of,flt,fixed

SWITCH,SCHEDULE,RING,BRIGHTNESS,START,END=81,82,46,47,48,49
DEFAULTS={'version':1,'manual':-1,'manual_until':0,'schedule':False,'start_minute':1320,'end_minute':420,
          'ring':'dim','pulse':False,'quiet_brightness':12,'indicator':True,'announcements':False}

def key_of(f):return struct.unpack('<I',f[2])[0] if 2 in f else None

class Dnd(Daemon):
 def setUp(self):
  import tempfile
  self.dnd_dir=tempfile.TemporaryDirectory(prefix='esphomed-dnd-',dir=os.environ.get('TMPDIR'))
  self.dnd=os.path.join(self.dnd_dir.name,'dnd.json')
  os.environ['LIBREECHO_DND_PATH']=self.dnd
  try:super().setUp()
  finally:del os.environ['LIBREECHO_DND_PATH']
  self.adapters['led'].track=True
 def tearDown(self):
  super().tearDown();self.dnd_dir.cleanup()
 def write(self,**changes):
  d=dict(DEFAULTS);d.update(changes)
  with open(self.dnd+'.tmp','w') as f:f.write(json.dumps(d))
  os.replace(self.dnd+'.tmp',self.dnd)
 def read(self):
  with open(self.dnd) as f:return json.load(f)
 def listed(self):
  self.hello();self.s.sendall(frame(11));msgs=[]
  while not msgs or msgs[-1][0]!=19:msgs.append(receive(self.s))
  return [(t,dict(all_fields(b))) for t,b in msgs]
 def states(self,seconds=3,until=None):
  # Latest DND state per key: switches (26), select (53), number (50), times (104).
  latest={};end=time.monotonic()+seconds
  while time.monotonic()<end:
   self.s.settimeout(max(.05,end-time.monotonic()))
   try:t,b=receive(self.s)
   except (TimeoutError,OSError):break
   if t not in (26,50,53,104):continue
   f={};raw=all_fields(b)
   for k,v in raw:f[k]=v
   k=struct.unpack('<I',f[1])[0]
   if k not in (SWITCH,SCHEDULE,RING,BRIGHTNESS,START,END):continue
   latest[k]=(f.get(2,0)) if t==26 else f[2].decode() if t==53 else float_of(f[2]) if t==50 else (f.get(3,0),f.get(4,0))
   if until and until(latest):break
  self.s.settimeout(3);return latest
 def subscribe(self):
  self.listed();self.s.sendall(frame(20))
 def led_notified(self,seconds=3):
  end=time.monotonic()+seconds
  while time.monotonic()<end:
   if any(r['cmd']=='dnd_changed' for r in self.adapters['led'].calls):return True
   time.sleep(.02)
  return False

class DndEntities(Dnd):
 def test_entities_listed_with_categories(self):
  msgs=self.listed()
  dnd=[(t,f) for t,f in msgs if 2 in f and isinstance(f[2],bytes) and len(f[2])==4 and struct.unpack('<I',f[2])[0] in (SWITCH,SCHEDULE,RING,BRIGHTNESS,START,END)]
  self.assertEqual([(t,f[1]) for t,f in dnd],[(17,b'do_not_disturb'),(17,b'do_not_disturb_schedule'),(103,b'do_not_disturb_start'),(103,b'do_not_disturb_end'),(52,b'do_not_disturb_ring'),(49,b'do_not_disturb_brightness')])
  self.assertNotIn(8,dnd[0][1],'the mode itself is a main entity, not a config one')
  self.assertEqual(dnd[1][1][8],1);self.assertEqual(dnd[2][1][7],1);self.assertEqual(dnd[4][1][8],1);self.assertEqual(dnd[5][1][10],1)
  self.assertEqual(float_of(dnd[5][1][7]),100.0)

 def test_ring_select_lists_three_options(self):
  self.hello();self.s.sendall(frame(11));msgs=[]
  while not msgs or msgs[-1][0]!=19:msgs.append(receive(self.s))
  select=[b for t,b in msgs if t==52][0]
  self.assertEqual([v for k,v in all_fields(select) if k==6],[b'Dim',b'Off',b'Night light'])

 def test_states_on_subscribe_follow_the_file(self):
  self.write(schedule=True,start_minute=21*60+30,end_minute=6*60+45,ring='night_light',quiet_brightness=7,manual=1)
  self.subscribe()
  want={SWITCH:1,SCHEDULE:1,RING:'Night light',BRIGHTNESS:7.0,START:(21,30),END:(6,45)}
  got=self.states(until=lambda l:l==want)
  self.assertEqual(got[SWITCH],1);self.assertEqual(got[SCHEDULE],1);self.assertEqual(got[RING],'Night light')
  self.assertEqual(got[BRIGHTNESS],7.0);self.assertEqual(got[START],(21,30));self.assertEqual(got[END],(6,45))

 def test_change_made_elsewhere_reaches_home_assistant(self):
  self.write();self.subscribe();self.states(until=lambda l:len(l)==6)
  self.write(manual=1,ring='off')
  got=self.states(seconds=4,until=lambda l:l.get(SWITCH)==1 and l.get(RING)=='Off')
  self.assertEqual(got.get(SWITCH),1);self.assertEqual(got.get(RING),'Off')

class DndCommands(Dnd):
 def test_switch_writes_the_file_and_tells_ledd(self):
  self.write();self.subscribe();self.states(until=lambda l:len(l)==6)
  self.s.sendall(frame(33,fixed(1,SWITCH)+num(2,1)))
  self.assertTrue(self.led_notified(),'ledd was not told')
  d=self.read();self.assertEqual((d['manual'],d['manual_until']),(1,0))
  self.assertEqual(self.states(until=lambda l:l.get(SWITCH)==1).get(SWITCH),1)

 def test_settings_commands(self):
  self.write(manual=1);self.subscribe();self.states(until=lambda l:len(l)==6)
  self.s.sendall(frame(54,fixed(1,RING)+text(2,'Night light')))
  self.s.sendall(frame(51,fixed(1,BRIGHTNESS)+flt(2,5.0)))
  self.s.sendall(frame(105,fixed(1,START)+num(2,23)+num(3,15)))
  end=time.monotonic()+3
  while time.monotonic()<end:
   d=self.read()
   if d['ring']=='night_light' and d['quiet_brightness']==5 and d['start_minute']==23*60+15:break
   time.sleep(.05)
  self.assertEqual((d['ring'],d['quiet_brightness'],d['start_minute']),('night_light',5,23*60+15))
  # A schedule change drops the hand-made change, so the schedule applies at once.
  self.assertEqual(d['manual'],-1)
  self.s.sendall(frame(33,fixed(1,SCHEDULE)+num(2,1)))
  end=time.monotonic()+3
  while time.monotonic()<end and not self.read()['schedule']:time.sleep(.05)
  self.assertTrue(self.read()['schedule'])

 def test_invalid_commands_close_the_client(self):
  for bad in (frame(54,fixed(1,RING)+text(2,'Bright')),frame(51,fixed(1,BRIGHTNESS)+flt(2,101.0)),frame(105,fixed(1,END)+num(2,24)+num(3,0))):
   self.write();self.hello();self.s.sendall(bad);self.assertEqual(self.s.recv(1),b'')
   self.assertEqual(self.read(),DEFAULTS);self.s=self.connect()

class DndAnnouncements(Dnd):
 def test_announcement_declined_while_on(self):
  self.write(manual=1);self.hello();self.s.sendall(frame(89,num(1,1)+num(2,4)));time.sleep(.1)
  # Declined without playing: reported as finished, even for a URL that could not play.
  self.s.sendall(frame(119,text(1,'file:///etc/passwd')));self.assertEqual(receive(self.s),(120,num(1,1)))

 def test_announcement_allowed_plays(self):
  self.write(manual=1,announcements=True);self.hello();self.s.sendall(frame(89,num(1,1)+num(2,4)));time.sleep(.1)
  self.s.sendall(frame(119,text(1,'file:///etc/passwd')));self.assertEqual(receive(self.s),(120,num(1,0)))

if __name__=='__main__':unittest.main()
