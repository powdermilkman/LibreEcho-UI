"""Household settings as Home Assistant entities (keys 200-237 and 238-241, esphomed_household.inc).
ha-libreecho syncs these across every Echo, so each one must be listed in the config
category, read back from where the device keeps it (web config, audiod, ledd, waked,
timerd, dnd.json), written through the same command or file the web API uses, and
published when it changes on the device. Real daemon, fake adapter sockets, raw frames."""
import json,os,struct,tempfile,time,unittest
from test_esphomed import Daemon,frame,num,receive,text
from test_esphomed_led_light import all_fields,float_of,flt,fixed

KEYS=[140,200]+list(range(202,235))+[237,238,239,240,241]
STOP,NOISE,WHISPER_VOL,FOLLOWUP,LISTEN_TONE,END_TONE=200,202,203,204,205,207
DUCK,LEVELING,EQ,EQ_BASS,BOOST=210,211,212,213,217
IDLE,IDLE_OFF,VISUALIZER,STYLE,RING_AIM=218,219,220,222,223
DND_INDICATOR,DND_ANNOUNCE,ACTION,ACTION_LONG,KNOCK=224,225,226,227,228
SOUND_EVENTS,SUNRISE,MUSIC_STYLE=229,237,241
AUTO_BRIGHTNESS=140
BASE={'hostname':'fixture-satellite','wifi_mac':'02:00:00:00:00:01','ha_protocol':'esphome','voice_assistant_mode':1,'esphome_noise_key':''}

def switch_command(key,on):return frame(33,fixed(1,key)+num(2,int(on)))
def number_command(key,value):return frame(51,fixed(1,key)+flt(2,value))
def select_command(key,label):return frame(54,fixed(1,key)+text(2,label))
def key_of(f):return struct.unpack('<I',f[1])[0]

class Household(Daemon):
 config_fields=BASE
 def setUp(self):
  self.dnd_dir=tempfile.TemporaryDirectory(prefix='esphomed-hs-',dir=os.environ.get('TMPDIR'))
  self.dnd=os.path.join(self.dnd_dir.name,'dnd.json');os.environ['LIBREECHO_DND_PATH']=self.dnd
  try:super().setUp()
  finally:del os.environ['LIBREECHO_DND_PATH']
  self.adapters['led'].status={'brightness':50,'visualizer_enabled':False,'speech_reactive':True,'speech_style':'bloom','music_style':'tide','ring_aim':True,'idle_mode':'always','idle_auto_off':{'minutes':30,'asleep':False}}
  self.adapters['wake'].status={'sensitivity':50,'stop_sensitivity':70}
  self.adapters['timer'].sunrise={'lead_minutes':10}
 def tearDown(self):
  super().tearDown();self.dnd_dir.cleanup()
 def calls(self,kind,cmd):return [r['args'] for r in self.adapters[kind].calls if r['cmd']==cmd]
 def wait_call(self,kind,cmd,seconds=3):
  end=time.monotonic()+seconds
  while time.monotonic()<end:
   got=self.calls(kind,cmd)
   if got:return got[-1]
   time.sleep(.02)
  self.fail('%s %s not sent'%(kind,cmd))
 def subscribe(self):
  self.hello();self.s.sendall(frame(11));msgs=[]
  while not msgs or msgs[-1][0]!=19:msgs.append(receive(self.s))
  self.s.sendall(frame(20));self.raw_listing=[(t,dict(all_fields(b)),all_fields(b)) for t,b in msgs];return [(t,dict(all_fields(b))) for t,b in msgs]
 def states(self,want=None,seconds=4):
  # Latest household state per key: switch (26) 0/1, number (50) float or None, select (53) label or None.
  latest={};end=time.monotonic()+seconds
  while time.monotonic()<end:
   self.s.settimeout(max(.05,end-time.monotonic()))
   try:t,b=receive(self.s)
   except (TimeoutError,OSError):break
   if t not in (26,50,53):continue
   f=dict(all_fields(b));k=key_of(f)
   if k not in KEYS:continue
   if t==26:latest[k]=f.get(2,0)
   elif t==50:latest[k]=None if f.get(3) else float_of(f[2])
   else:latest[k]=None if f.get(3) else f.get(2,b'').decode()
   if want and all(latest.get(x)==v for x,v in want.items()):break
  self.s.settimeout(3);return latest
 def saved(self):return json.loads(self.config.read_text())

class Listing(Household):
 def test_every_setting_is_listed_once_in_the_config_category(self):
  msgs=self.subscribe();found={}
  for t,f,raw in self.raw_listing:
   if 2 in f and isinstance(f[2],bytes) and len(f[2])==4 and key_of({1:f[2]}) in KEYS:found[key_of({1:f[2]})]=(t,f,[v for k,v in raw if k==6])
  self.assertEqual(sorted(found),KEYS)
  for key,(t,f,_) in found.items():
   self.assertIn(t,(17,49,52),key)
   self.assertEqual(f.get(8 if t in (17,52) else 10),1,'key %d is not in the config category'%key)
  self.assertEqual(found[ACTION][1][1],b'action_button_press')
  t,f,_=found[EQ_BASS];self.assertEqual((float_of(f[6]),float_of(f[7]),float_of(f[8])),(-6.0,6.0,.5))
  self.assertEqual(found[STYLE][2],[b'Glow',b'Bloom',b'Drift'])
  self.assertEqual(found[MUSIC_STYLE][2],[b'Lively',b'Tide',b'Breathe',b'Drift',b'Bands'])
  # The new entities come after the existing ones and before the services and ListEntitiesDone.
  types=[t for t,_ in msgs];self.assertEqual(types[-1],19);self.assertLess(max(i for i,(t,f) in enumerate(msgs) if t in (17,49,52)),types.index(41))

class ReadBack(Household):
 config_fields=dict(BASE,voice_sound_listen=False,voice_whisper_volume=40,voice_followup_seconds=9,button_action='playpause',knock_commands=False,sound_events=True)
 def test_values_come_from_where_the_device_keeps_them(self):
  self.subscribe()
  latest=self.states(want={LISTEN_TONE:0,WHISPER_VOL:40.0,FOLLOWUP:9.0,ACTION:'Play or pause',ACTION_LONG:'Same as a press',SOUND_EVENTS:1,
                           STOP:70.0,VISUALIZER:0,STYLE:'Bloom',IDLE:'Always on',IDLE_OFF:'30 minutes',DUCK:25.0,EQ:'Flat',BOOST:'Off',DND_INDICATOR:1,DND_ANNOUNCE:0,SUNRISE:10.0,MUSIC_STYLE:'Tide'},seconds=6)
  self.assertEqual(latest[LISTEN_TONE],0);self.assertEqual(latest[END_TONE],0,'end tone defaults off');self.assertEqual(latest[NOISE],0)
  self.assertEqual(latest[WHISPER_VOL],40.0);self.assertEqual(latest[FOLLOWUP],9.0)
  self.assertEqual(latest[ACTION],'Play or pause');self.assertEqual(latest[ACTION_LONG],'Same as a press');self.assertEqual(latest[SOUND_EVENTS],1)
  self.assertEqual(latest[STOP],70.0);self.assertEqual(latest[VISUALIZER],0);self.assertEqual(latest[STYLE],'Bloom');self.assertEqual(latest[RING_AIM],1);self.assertEqual(latest[MUSIC_STYLE],'Tide')
  self.assertEqual(latest[IDLE],'Always on');self.assertEqual(latest[IDLE_OFF],'30 minutes')
  self.assertEqual(latest[DUCK],25.0);self.assertEqual(latest[LEVELING],0);self.assertEqual(latest[EQ],'Flat');self.assertEqual(latest[EQ_BASS],0.0);self.assertEqual(latest[BOOST],'Off')
  self.assertEqual(latest[DND_INDICATOR],1);self.assertEqual(latest[DND_ANNOUNCE],0);self.assertEqual(latest[SUNRISE],10.0)
  self.assertEqual(latest[AUTO_BRIGHTNESS],0,'auto ring brightness defaults off (absent from ledd status)')
 def test_a_change_on_the_device_reaches_home_assistant(self):
  self.subscribe();self.states(want={STYLE:'Bloom'})
  self.adapters['led'].status['speech_style']='drift'
  self.adapters['audio'].status={'muted':False,'volume':40,'duck_percent':60,'duck_percent_custom':True,'volume_leveling':True,'eq':{'preset':'bass_boost','bass':5.0,'low_mid':1.0,'high_mid':0.0,'treble':0.0},'boost_db':3}
  conf=self.saved();conf['voice_whisper_volume']=55;self.config.write_text(json.dumps(conf))
  latest=self.states(want={STYLE:'Drift',DUCK:60.0,LEVELING:1,EQ:'Bass boost',EQ_BASS:5.0,BOOST:'+3 dB',WHISPER_VOL:55.0},seconds=6)
  self.assertEqual((latest.get(STYLE),latest.get(DUCK),latest.get(LEVELING),latest.get(EQ),latest.get(EQ_BASS),latest.get(BOOST),latest.get(WHISPER_VOL)),('Drift',60.0,1,'Bass boost',5.0,'+3 dB',55.0))
 def test_unchanged_values_are_not_repeated(self):
  self.subscribe();self.states(seconds=3)
  self.assertEqual(self.states(seconds=4.5),{},'unchanged household states were re-sent on the status polls')

class Writes(Household):
 def test_web_config_settings_are_saved(self):
  self.subscribe();self.states(want={LISTEN_TONE:1})
  self.s.sendall(switch_command(LISTEN_TONE,False)+number_command(WHISPER_VOL,60)+select_command(ACTION,'Start listening')+switch_command(NOISE,True))
  latest=self.states(want={LISTEN_TONE:0,WHISPER_VOL:60.0,ACTION:'Start listening',NOISE:1})
  self.assertEqual((latest.get(LISTEN_TONE),latest.get(WHISPER_VOL),latest.get(ACTION),latest.get(NOISE)),(0,60.0,'Start listening',1))
  conf=self.saved();self.assertIs(conf['voice_sound_listen'],False);self.assertEqual(conf['voice_whisper_volume'],60);self.assertEqual(conf['button_action'],'listen');self.assertIs(conf['voice_noise_suppression'],True)
  self.assertEqual(conf['hostname'],'fixture-satellite','other settings are kept')
 def test_daemon_settings_use_the_web_api_commands(self):
  self.subscribe();self.states(want={STYLE:'Bloom',IDLE_OFF:'30 minutes'})
  self.s.sendall(number_command(DUCK,40));self.assertEqual(self.wait_call('audio','set_duck_percent'),{'percent':40})
  self.s.sendall(switch_command(LEVELING,True));self.assertEqual(self.wait_call('audio','set_volume_leveling'),{'enabled':True})
  self.s.sendall(select_command(BOOST,'+6 dB'));self.assertEqual(self.wait_call('audio','set_boost'),{'boost_db':6})
  self.s.sendall(select_command(STYLE,'Drift'));self.assertEqual(self.wait_call('led','set_speech_style'),{'style':'drift'})
  self.s.sendall(select_command(MUSIC_STYLE,'Breathe'));self.assertEqual(self.wait_call('led','set_music_style'),{'style':'breathe'})
  before=len(self.calls('led','set_music_style'))
  self.s.sendall(select_command(MUSIC_STYLE,'Bands'));end=time.monotonic()+3
  while len(self.calls('led','set_music_style'))<=before and time.monotonic()<end:time.sleep(.02)
  self.assertEqual(self.calls('led','set_music_style')[-1],{'style':'bands'},'second music style write reaches ledd')
  self.s.sendall(switch_command(VISUALIZER,True));self.assertEqual(self.wait_call('led','set_visualizer_enabled'),{'enabled':True})
  self.s.sendall(switch_command(AUTO_BRIGHTNESS,True));self.assertEqual(self.wait_call('led','set_auto_brightness'),{'enabled':True})
  self.s.sendall(select_command(IDLE_OFF,'Never'));self.assertEqual(self.wait_call('led','set_idle_mode'),{'mode':'always','auto_off_minutes':0})
  self.s.sendall(number_command(STOP,35));self.assertEqual(self.wait_call('wake','set_stop_sensitivity'),{'sensitivity':35})
  self.s.sendall(number_command(SUNRISE,15));self.assertEqual(self.wait_call('timer','sunrise_set'),{'lead_minutes':15})
  # The daemons' own status is the truth: once ledd reports the new style it is what Home Assistant shows.
  self.adapters['led'].status['speech_style']='drift';self.assertEqual(self.states(want={STYLE:'Drift'}).get(STYLE),'Drift')
 def test_equalizer_band_and_preset(self):
  self.subscribe();self.states(want={EQ:'Flat'})
  self.s.sendall(number_command(EQ_BASS,2.5));self.assertEqual(self.wait_call('audio','set_tone'),{'preset':'custom','bass':2.5,'low_mid':0,'high_mid':0,'treble':0})
  self.adapters['audio'].calls.clear()
  self.s.sendall(select_command(EQ,'Vocal'));args=self.wait_call('audio','set_tone');self.assertEqual(args['preset'],'vocal');self.assertEqual((args['bass'],args['high_mid']),(-2,4))
 def test_do_not_disturb_settings_rewrite_dnd_json(self):
  self.subscribe();self.states(want={DND_ANNOUNCE:0})
  self.s.sendall(switch_command(DND_ANNOUNCE,True));self.assertEqual(self.states(want={DND_ANNOUNCE:1}).get(DND_ANNOUNCE),1)
  with open(self.dnd) as f:self.assertIs(json.load(f)['announcements'],True)
  self.assertTrue(self.calls('led','dnd_changed'),'ledd is told at once')
 def test_refused_values_snap_back_without_dropping_home_assistant(self):
  self.subscribe();self.states(want={SUNRISE:10.0,WHISPER_VOL:25.0},seconds=6)
  self.s.sendall(number_command(SUNRISE,3)+number_command(WHISPER_VOL,5)+select_command(STYLE,'Sparkle'))
  latest=self.states(want={SUNRISE:10.0,WHISPER_VOL:25.0,STYLE:'Bloom'})
  self.assertEqual((latest.get(SUNRISE),latest.get(WHISPER_VOL),latest.get(STYLE)),(10.0,25.0,'Bloom'),'the current value is re-sent')
  self.assertEqual(self.calls('timer','sunrise_set'),[]);self.assertEqual(self.calls('led','set_speech_style'),[])
  self.s.sendall(frame(7));self.assertEqual(receive(self.s),(8,b''),'the connection stays up')
 def test_a_failed_daemon_write_puts_the_old_value_back(self):
  self.subscribe();self.states(want={STOP:70.0})
  self.adapters['wake'].fail=True;self.s.sendall(number_command(STOP,20));self.wait_call('wake','set_stop_sensitivity')
  self.assertEqual(self.states(want={STOP:70.0}).get(STOP),70.0)
 def test_entity_list_options_reload_the_connection(self):
  # Sound events (and the other HA extras) change which entities exist, so Home Assistant reconnects and lists again.
  self.subscribe();self.states(want={SOUND_EVENTS:0})
  self.s.sendall(switch_command(SOUND_EVENTS,True))
  with self.assertRaises((EOFError,ConnectionResetError)):
   for _ in range(200):receive(self.s)
  self.assertIs(self.saved()['sound_events'],True)
  end=time.monotonic()+3
  while True:
   try:self.s=self.connect();break
   except ConnectionRefusedError:
    if time.monotonic()>end:raise
    time.sleep(.05)
  msgs=self.subscribe();self.assertIn(b'sound',[f.get(1) for t,f in msgs if t==107])

if __name__=='__main__':unittest.main()
