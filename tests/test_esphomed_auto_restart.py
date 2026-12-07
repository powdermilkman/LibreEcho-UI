"""Restart to finish an installed update (keys 238-240, esphomed_auto_restart.inc).
Real daemon, fake adapter sockets, a short test minute. The restart is the "reboot"
request file; it must come only once the Echo has been idle long enough, never while
something plays or a timer runs, never twice for the same update, and the settings
are household entities Home Assistant can change."""
import json,os,pathlib,tempfile,time,unittest
from test_esphomed import Daemon
from test_esphomed_household import BASE,Household,select_command,switch_command

MINUTE_MS=600  # idle time 5 "minutes" = 3 s
IDLE_ENOUGH=3.0

class AutoRestart(Household):
 config_fields=dict(BASE,auto_restart_window='idle',auto_restart_idle_minutes=5)
 def setUp(self):
  self.work=tempfile.TemporaryDirectory(prefix='esphomed-ar-',dir=os.environ.get('TMPDIR'));w=pathlib.Path(self.work.name)
  self.update=w/'update';self.update.mkdir();self.request=w/'reboot.request';self.marker=w/'auto-restart-update';self.uptime=w/'uptime';self.audio_status=w/'audio-status.json'
  self.uptime.write_text('7200.00 100.00\n');self.set_audio('idle')
  self.extra_args=['--update-root',str(self.update),'--media-status',str(self.audio_status)]
  env={'LIBREECHO_AUTO_RESTART_MINUTE_MS':str(MINUTE_MS),'LIBREECHO_UPTIME_PATH':str(self.uptime),'LIBREECHO_REBOOT_REQUEST':str(self.request),'LIBREECHO_AUTO_RESTART_MARKER':str(self.marker)}
  os.environ.update(env)
  try:super().setUp()
  finally:
   for k in env:del os.environ[k]
  self.adapters['timer'].replies={'next':{'count':0,'id':0,'seconds_remaining':0,'label':'','countdowns':0,'remote':0}}
 def tearDown(self):
  super().tearDown();self.work.cleanup()
 def set_audio(self,state):self.audio_status.write_text(json.dumps({'state':state,'active':'media' if state=='playing' else '','buses':{'media':state=='playing'}}))
 def install(self,txn='txn-1'):
  (self.update/'state').write_text('state=reboot-pending\n');(self.update/'pending').write_text('schema=3\nslot=b\ntransaction_id=%s\n'%txn)
 def requested(self):return self.request.exists() and self.request.read_text()=='reboot\n'

class Restart(AutoRestart):
 def test_restarts_once_idle_and_remembers_the_update(self):
  time.sleep(IDLE_ENOUGH);self.assertFalse(self.request.exists(),'no update waiting: no restart')
  self.install();time.sleep(IDLE_ENOUGH+1.5)
  self.assertTrue(self.requested(),'an idle Echo restarts to finish the update')
  self.assertEqual(self.marker.read_text(),'txn-1\n')
  self.assertTrue(any(c['cmd']=='next' for c in self.adapters['timer'].calls),'timerd was asked about timers')
 def test_same_update_is_not_restarted_twice(self):
  self.marker.write_text('txn-1\n');self.install();time.sleep(IDLE_ENOUGH+1.5)
  self.assertFalse(self.request.exists())
 def test_music_and_timers_hold_it_back(self):
  self.set_audio('playing');self.install();time.sleep(IDLE_ENOUGH+1)
  self.assertFalse(self.request.exists(),'never while music plays')
  self.adapters['timer'].replies['next']=dict(self.adapters['timer'].replies['next'],countdowns=1)
  self.set_audio('idle');time.sleep(IDLE_ENOUGH+1)
  self.assertFalse(self.request.exists(),'never while a countdown runs')
 def test_not_during_the_first_minutes_after_boot(self):
  self.uptime.write_text('120.00 10.00\n');self.install();time.sleep(IDLE_ENOUGH+1)
  self.assertFalse(self.request.exists())

class Window(AutoRestart):
 config_fields=dict(BASE,auto_restart_window='dnd',auto_restart_idle_minutes=5)
 def test_dnd_window_waits_for_do_not_disturb(self):
  self.install();time.sleep(IDLE_ENOUGH+1)
  self.assertFalse(self.request.exists(),'outside Do not disturb: wait')
  pathlib.Path(self.dnd).write_text(json.dumps({'version':1,'manual':1,'manual_until':0,'schedule':False,'start_minute':1320,'end_minute':420,'ring':'dim','pulse':False,'quiet_brightness':12,'indicator':True,'announcements':False}))
  time.sleep(IDLE_ENOUGH+1.5)
  self.assertTrue(self.requested(),'restarts once Do not disturb is on')

class Settings(AutoRestart):
 config_fields=dict(BASE)
 def test_defaults_and_home_assistant_changes(self):
  self.subscribe()
  latest=self.states(want={238:1,239:'During Do not disturb',240:30.0})
  self.assertEqual((latest.get(238),latest.get(239),latest.get(240)),(1,'During Do not disturb',30.0))
  self.s.sendall(select_command(239,'When idle'));self.s.sendall(switch_command(238,False))
  self.states(want={238:0,239:'When idle'})
  conf=self.saved();self.assertEqual((conf['auto_restart_window'],conf['auto_restart_updates']),('idle',False))
 def test_off_never_restarts(self):
  conf=self.saved();conf.update(auto_restart_updates=False,auto_restart_window='idle',auto_restart_idle_minutes=5);self.config.write_text(json.dumps(conf))
  self.install();time.sleep(IDLE_ENOUGH+1.5)
  self.assertFalse(self.request.exists())

if __name__=='__main__':unittest.main()
