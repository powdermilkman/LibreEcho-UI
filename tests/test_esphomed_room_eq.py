"""Room EQ for Home Assistant (room_eq.h): a "Room EQ" switch, a diagnostic "Room EQ filters" text
sensor fed from audiod's status, and the set_room_eq and room_eq_sweep actions the ha-libreecho
calibration page calls. Real daemon, fake audiod socket, raw frames."""
import time,unittest
from test_esphomed import frame,num,receive
from test_esphomed_buttons import parse,key_of
from test_esphomed_led_light import all_fields,fixed
from test_esphomed_services import Services,call,string_arg,int_arg

SWITCH,TEXT,SET_ROOM_EQ,SWEEP,IDENT=45,74,63,64,65
FILTERS='63.0,4.50,-6.5;118.5,2.00,-3.0'

class RoomEq(Services):
 def setUp(self):
  super().setUp()
  self.adapters['audio'].status={'muted':False,'volume':40,'output_available':True,'room_eq_enabled':True,'room_eq':FILTERS,'room_sweep_playing':False}
 def states(self,want,seconds=3):
  # SwitchStateResponse (26) and TextSensorStateResponse (27) for the room EQ keys only.
  got=[];end=time.monotonic()+seconds
  while len(got)<want and time.monotonic()<end:
   self.s.settimeout(.05)
   try:t,b=receive(self.s)
   except TimeoutError:continue
   if t in (26,27):
    p=parse(b);k=key_of(p[1][0])
    if k==SWITCH:got.append(('switch',bool(p.get(2,[0])[0])))
    if k==TEXT:got.append(('filters',p[2][0].decode() if 2 in p else ''))
  self.s.settimeout(3);return got

 def test_entities_and_actions_are_listed(self):
  self.subscribe();listed=self.listed
  switch=[dict(all_fields(b)) for t,b in listed if t==17 and key_of(dict(all_fields(b))[2])==SWITCH]
  self.assertEqual([(s[1],s[3],s[8]) for s in switch],[(b'room_eq',b'Room EQ',1)])
  text=[dict(all_fields(b)) for t,b in listed if t==18 and key_of(dict(all_fields(b))[2])==TEXT]
  self.assertEqual([(s[1],s[3],s[7]) for s in text],[(b'room_eq_filters',b'Room EQ filters',2)])
  svc={dict(all_fields(b))[1]:all_fields(b) for t,b in listed if t==41}
  args=lambda name:[(dict(all_fields(v))[1],dict(all_fields(v))[2]) for k,v in svc[name] if k==3]
  self.assertEqual(args(b'set_room_eq'),[(b'filters',3),(b'enabled',1)])
  self.assertEqual(args(b'room_eq_sweep'),[(b'repeats',1)])
  self.assertEqual(args(b'room_ident'),[(b'slot',1),(b'slots',1)])

 def test_audiod_state_is_published_and_follows_changes(self):
  self.subscribe();self.assertEqual(sorted(self.states(2)),[('filters',FILTERS),('switch',True)])
  self.adapters['audio'].status=dict(self.adapters['audio'].status,room_eq_enabled=False)
  self.assertEqual(self.states(2,seconds=1.5),[('switch',False),('filters',FILTERS)])

 def test_set_room_eq_reaches_audiod(self):
  self.subscribe();self.s.sendall(call(SET_ROOM_EQ,string_arg(FILTERS),int_arg(1)))
  self.assertEqual(self.wait_for(lambda:self.last_args('audio','set_room_eq')),{'enabled':True,'filters':FILTERS})
  self.s.sendall(call(SET_ROOM_EQ,string_arg(''),int_arg(0)))
  self.wait_for(lambda:self.last_args('audio','set_room_eq')=={'enabled':False,'filters':''})

 def test_malformed_room_eq_closes_client_without_change(self):
  for bad in ((string_arg('63,4.5'),int_arg(1)),(string_arg('10.0,4.50,-6.5'),int_arg(1)),(string_arg(FILTERS),int_arg(2)),(string_arg(';'.join([FILTERS]*5)),int_arg(1)),(string_arg(FILTERS),)):
   self.fresh_client();self.s.sendall(call(SET_ROOM_EQ,*bad));self.assert_closed()
  time.sleep(.1);self.assertEqual(self.calls('audio','set_room_eq'),[])

 def test_switch_keeps_the_measured_filters(self):
  self.subscribe();self.states(2)
  self.s.sendall(frame(33,fixed(1,SWITCH)+num(2,0)))
  self.assertEqual(self.wait_for(lambda:self.last_args('audio','set_room_eq')),{'enabled':False,'filters':FILTERS})

 def test_sweep_plays_and_stops(self):
  self.subscribe();self.s.sendall(call(SWEEP,int_arg(10)))
  self.assertEqual(self.wait_for(lambda:self.last_args('audio','room_sweep')),{'repeats':10})
  self.s.sendall(call(SWEEP,int_arg(0)));self.wait_for(lambda:self.calls('audio','room_sweep_stop'))
  for bad in (-1,17):
   self.fresh_client();self.s.sendall(call(SWEEP,int_arg(bad)));self.assert_closed()
  self.assertEqual(len(self.calls('audio','room_sweep')),1)


 def test_room_ident_plays_its_slot(self):
  self.subscribe();self.s.sendall(call(IDENT,int_arg(2),int_arg(3)))
  self.assertEqual(self.wait_for(lambda:self.last_args('audio','room_ident')),{'slot':2,'slots':3})
  for bad in ((3,3),(-1,3),(0,0),(0,9)):
   self.fresh_client();self.s.sendall(call(IDENT,int_arg(bad[0]),int_arg(bad[1])));self.assert_closed()
  self.assertEqual(len(self.calls('audio','room_ident')),1)

if __name__=='__main__':unittest.main()
