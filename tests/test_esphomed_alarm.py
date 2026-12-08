"""Wake-up alarms (keys 250-259): the Next alarm and Alarms text sensors and the Alarm event read from timerd's
alarms.json, the Snooze alarm button, and the set_alarm, cancel_alarm and alarm_music actions reaching timerd. The
alarm behaviour itself is pinned by tests/test_timerd_alarm.py. Real daemon, fake adapters, raw frames."""
import json,os,socket,struct,tempfile,time,unittest
from test_esphomed import frame,receive
from test_esphomed_led_light import all_fields,fixed
from test_esphomed_services import Services,call,int_arg,string_arg
from test_esphomed import num

NEXT,EVENT,SNOOZE,SET,CANCEL,LIST,MUSIC=250,251,252,253,254,255,259
TEXT_STATE,EVENT_STATE=27,108

def key_of(raw):return struct.unpack('<I',raw)[0]
def bool_arg(v):return num(1,1 if v else 0)

class Alarms(Services):
 def setUp(self):
  self.status_dir=tempfile.mkdtemp(prefix='esa-',dir='/tmp');self.status=os.path.join(self.status_dir,'alarms.json')
  os.environ['LIBREECHO_ALARMS_STATUS']=self.status
  self.write({'next':1796716800,'events':[{'n':1,'type':'ringing','id':1,'tag':''}],
              'alarms':[{'id':3,'hour':6,'minute':30,'days':62,'due':1796716800,'state':'pending','snoozed':False,'sound':'music','tag':'ha_1','label':'work'},
                        {'id':4,'hour':9,'minute':5,'days':0,'due':1796720000,'state':'ringing','snoozed':False,'sound':'beep','tag':'','label':''}]})
  super().setUp()
 def tearDown(self):
  super().tearDown();os.environ.pop('LIBREECHO_ALARMS_STATUS',None)
  for f in os.listdir(self.status_dir):os.unlink(os.path.join(self.status_dir,f))
  os.rmdir(self.status_dir)
 def write(self,body):
  tmp=self.status+'.tmp'
  with open(tmp,'w') as f:json.dump(body,f)
  os.replace(tmp,self.status);time.sleep(.01)
 def traffic(self,seconds):
  texts,events=[],[];end=time.monotonic()+seconds
  while time.monotonic()<end:
   self.s.settimeout(.05)
   try:t,b=receive(self.s)
   except (TimeoutError,socket.timeout):continue
   f=dict(all_fields(b))
   if t==TEXT_STATE and key_of(f[1]) in (NEXT,LIST):texts.append((key_of(f[1]),f.get(2,b'').decode()))
   if t==EVENT_STATE and key_of(f[1])==EVENT:events.append(f[2].decode())
  self.s.settimeout(3);return texts,events

 def test_listed(self):
  self.subscribe()
  ents={key_of(dict(all_fields(b))[2]):(t,all_fields(b)) for t,b in self.listed if t in (18,61,107)}
  t,f=ents[NEXT];self.assertEqual((t,dict(f)[1],dict(f)[8]),(18,b'next_alarm',b'timestamp'))
  t,f=ents[EVENT];self.assertEqual(t,107);self.assertEqual([v for k,v in f if k==9],[b'ringing',b'snoozed',b'stopped',b'missed'])
  t,f=ents[SNOOZE];self.assertEqual((t,dict(f)[3]),(61,b'Snooze alarm'))
  t,f=ents[LIST];self.assertEqual((t,dict(f)[1],dict(f)[7]),(18,b'alarms',2))
  svc={dict(f)[1]:f for f in (all_fields(b) for t,b in self.listed if t==41)}
  args=lambda name:[(dict(all_fields(v))[1],dict(all_fields(v))[2]) for k,v in svc[name] if k==3]
  self.assertEqual(args(b'set_alarm'),[(b'epoch',1),(b'hour',1),(b'minute',1),(b'days',1),(b'sound',3),(b'tag',3),(b'label',3)])
  self.assertEqual(args(b'cancel_alarm'),[(b'id',1)]);self.assertEqual(args(b'alarm_music'),[(b'playing',0)])
  numbers={dict(all_fields(b))[1] for t,b in self.listed if t==49}
  self.assertTrue({b'alarm_volume',b'alarm_volume_ramp',b'snooze_length'}<=numbers)

 def test_states_and_new_events_only(self):
  self.subscribe();texts,events=self.traffic(.8)
  self.assertIn((NEXT,'2026-12-08T08:00:00+00:00'),texts)
  self.assertIn((LIST,'3:0630:3e:m:p:ha_1;4:0905:00:b:r:'),texts)
  self.assertEqual(events,[],'events already in the file are not replayed')
  self.write({'next':0,'events':[{'n':1,'type':'ringing','id':1,'tag':''},{'n':2,'type':'stopped','id':4,'tag':''},{'n':3,'type':'missed','id':3,'tag':'ha_1'}],'alarms':[]})
  texts,events=self.traffic(.8)
  self.assertEqual(events,['stopped','missed']);self.assertIn((NEXT,''),texts);self.assertIn((LIST,''),texts)

 def test_long_list_is_cut_at_an_alarm(self):
  many=[{'id':i,'hour':7,'minute':0,'days':127,'due':1796716800,'state':'pending','snoozed':False,'sound':'auto','tag':'t'*23,'label':''} for i in range(1,17)]
  self.write({'next':1796716800,'events':[],'alarms':many})
  self.subscribe();texts,_=self.traffic(.8)
  value=[v for k,v in texts if k==LIST][-1]
  self.assertLessEqual(len(value),255);self.assertTrue(all(len(x.split(':'))==6 for x in value.split(';')))

 def test_actions_reach_timerd(self):
  self.subscribe()
  self.s.sendall(call(SET,int_arg(1796716800),int_arg(0),int_arg(0),int_arg(0),string_arg('music'),string_arg('ha_1'),string_arg('Work "day"')))
  self.assertEqual(self.wait_for(lambda:self.last_args('timer','add_alarm')),{'epoch':1796716800,'sound':'music','tag':'ha_1','label':'Work "day"'})
  self.s.sendall(call(SET,int_arg(0),int_arg(6),int_arg(30),int_arg(62),string_arg('beep'),string_arg(''),string_arg('')))
  self.assertEqual(self.wait_for(lambda:self.last_args('timer','add_repeat')),{'hour':6,'minute':30,'days':62,'sound':'beep','tag':'','label':''})
  self.s.sendall(call(SET,int_arg(0),int_arg(7),int_arg(15),int_arg(0),string_arg(''),string_arg(''),string_arg('')))
  self.wait_for(lambda:len(self.calls('timer','add_alarm'))==2)
  self.assertEqual(self.last_args('timer','add_alarm'),{'hour':7,'minute':15,'sound':'auto','tag':'','label':''})
  self.s.sendall(call(CANCEL,int_arg(3)));self.assertEqual(self.wait_for(lambda:self.last_args('timer','cancel')),{'id':3,'kind':'alarm'})
  self.s.sendall(call(MUSIC,bool_arg(True)));self.assertEqual(self.wait_for(lambda:self.last_args('timer','alarm_music')),{'playing':True})
  self.s.sendall(frame(62,b'\x0d'+struct.pack('<I',SNOOZE)));self.wait_for(lambda:self.calls('timer','snooze'))

 def test_bad_set_alarm_closes_the_client(self):
  for bad in ((int_arg(0),int_arg(24),int_arg(0),int_arg(0),string_arg(''),string_arg(''),string_arg('')),
              (int_arg(0),int_arg(6),int_arg(0),int_arg(0),string_arg('loud'),string_arg(''),string_arg('')),
              (int_arg(0),int_arg(6),int_arg(0),int_arg(0),string_arg(''),string_arg('bad tag'),string_arg('')),
              (int_arg(0),int_arg(6),int_arg(0),int_arg(128),string_arg(''),string_arg(''),string_arg(''))):
   self.fresh_client();self.s.sendall(call(SET,*bad));self.assert_closed()
  self.assertEqual(self.calls('timer','add_alarm')+self.calls('timer','add_repeat'),[])

if __name__=='__main__':unittest.main()
