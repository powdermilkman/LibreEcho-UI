"""Home Assistant firmware update entity. esphomed reads the signed A/B
updater's records (installed, check-status, state) and runs
libreecho-update-fetch check/install for HA's Check and Install. A fake helper
stands in for the updater here (--update-helper, --update-root)."""
import os,pathlib,socket,struct,tempfile,time,unittest
from test_esphomed import Daemon,frame,receive
from test_esphomed_light import fields
LIST=[63,17,61,49,17,17,17,49,49,49,107,107,107,107,107,107,107,15,18,61,116,17,18,97,17,17,103,103,52,49,18,16,107,107,107,49,17,49,49,17,17,17,17,17,49,17,52,49,49,49,49,52,52,52,17,17,52,17,17,17,17,52,52,17,17,17,17,17,17,17,49,49,49,49,17,52,49,52,97,18,107,61,18,41,41,41,41,41,41,41,41,41,41,41,41,41,41,41,41,41,41,41,19]
RELEASES='https://github.com/powdermilkman/LibreEcho/releases'
HELPER='''#!/bin/sh
root=%s
echo "$1" >> "$root/calls"
case "$1" in
check) printf 'schema=1\\nstatus=update-available\\nlatest_version=0.16.0\\nresolved_release_tag=radar-puffin-v0.16.0\\n' > "$root/check-status.tmp"; mv "$root/check-status.tmp" "$root/check-status" ;;
install) printf 'state=writing\\nprogress=30\\n' > "$root/state"; sleep 3; printf 'state=reboot-pending\\nprogress=100\\n' > "$root/state"
 printf 'status=reboot-pending\\nlatest_version=0.16.0\\n' > "$root/check-status" ;;
esac
'''
def key_of(b):return struct.unpack('<I',fields(b)[2])[0]
def pack_key(k):return b'\x0d'+struct.pack('<I',k)
def update_cmd(cmd):return pack_key(80)+bytes([0x10,cmd])
def decode(b):
 f=fields(b);out={k:(f[k].decode() if isinstance(f.get(k),bytes) else f.get(k)) for k in (6,7,8,9,10)}
 out['in_progress']=f.get(3,0);out['progress']=struct.unpack('<f',f[5])[0] if 5 in f else None;out['key']=struct.unpack('<I',f[1])[0];return out
class Update(Daemon):
 def setUp(self):
  self.udir=tempfile.TemporaryDirectory(prefix='esphomed-update-');self.root=pathlib.Path(self.udir.name)
  (self.root/'installed').write_text('version=0.15.0\nslot=a\n');helper=self.root/'helper';helper.write_text(HELPER%self.root);helper.chmod(0o755)
  self.extra_args=['--update-root',str(self.root),'--update-helper',str(helper)];super().setUp()
 def tearDown(self):
  super().tearDown();self.udir.cleanup()
 def calls(self):
  c=self.root/'calls';return c.read_text().split() if c.exists() else []
 def subscribed(self):
  self.hello();self.s.sendall(frame(11));msgs=[receive(self.s) for _ in range(len(LIST))];self.s.sendall(frame(20));return msgs
 def updates(self,seconds,until=None):
  got=[];end=time.monotonic()+seconds
  while time.monotonic()<end:
   self.s.settimeout(max(.01,end-time.monotonic()))
   try:t,b=receive(self.s)
   except (TimeoutError,socket.timeout):break
   if t==117:
    got.append(decode(b))
    if until and until(got[-1]):break
  self.s.settimeout(3);return got
 def test_lists_firmware_update_entity(self):
  msgs=self.subscribed();self.assertEqual([t for t,_ in msgs],LIST)
  f=fields(msgs[LIST.index(116)][1]);self.assertEqual((f[1],key_of(msgs[LIST.index(116)][1]),f[3],f.get(7),f[8]),(b'firmware',80,b'Firmware',1,b'firmware'))
 def test_state_reports_installed_version_until_a_check_finds_one(self):
  self.subscribed();first=self.updates(2,until=lambda u:True)[0]
  self.assertEqual((first['key'],first[6],first[7],first[8],first[10],first['in_progress']),(80,'0.15.0','0.15.0','LibreEcho',RELEASES,0))
  self.s.sendall(frame(118,update_cmd(2)))
  found=self.updates(6,until=lambda u:u[7]=='0.16.0')
  self.assertTrue(found and found[-1][7]=='0.16.0',found);self.assertEqual(found[-1][10],RELEASES+'/tag/radar-puffin-v0.16.0');self.assertEqual(self.calls(),['check'])
 def test_install_refused_without_a_checked_update(self):
  self.subscribed();self.updates(2,until=lambda u:True);self.s.sendall(frame(118,update_cmd(1)))
  time.sleep(1);self.assertEqual(self.calls(),[]);self.s.sendall(frame(7))
  # The connection stays up: a ping is still answered.
  while receive(self.s)[0]!=8:pass
 def test_install_reports_progress_and_restart(self):
  (self.root/'check-status').write_text('status=update-available\nlatest_version=0.16.0\nresolved_release_tag=radar-puffin-v0.16.0\n')
  self.subscribed();first=self.updates(2,until=lambda u:True)[0];self.assertEqual(first[7],'0.16.0')
  self.s.sendall(frame(118,update_cmd(1)))
  seen=self.updates(10,until=lambda u:u[9] and 'Restart' in u[9])
  self.assertEqual(self.calls(),['install'])
  self.assertTrue(any(u['in_progress'] and u['progress']==30.0 for u in seen),seen)
  last=seen[-1];self.assertEqual((last['in_progress'],last[6],last[7]),(0,'0.15.0','0.15.0'));self.assertIn('Restart the device',last[9])
 def test_one_helper_at_a_time(self):
  (self.root/'check-status').write_text('status=update-available\nlatest_version=0.16.0\n')
  self.subscribed();self.updates(2,until=lambda u:True)
  self.s.sendall(frame(118,update_cmd(1)));self.s.sendall(frame(118,update_cmd(2)))
  time.sleep(1.5);self.assertEqual(self.calls(),['install'])
 def test_wrong_key_is_rejected(self):
  # Like every other unknown entity key, this closes the connection and runs nothing.
  self.subscribed();self.s.sendall(frame(118,pack_key(199)+bytes([0x10,2])))
  with self.assertRaises(EOFError):
   for _ in range(128):receive(self.s)
  time.sleep(.5);self.assertEqual(self.calls(),[])
class NoUpdater(Daemon):
 def test_no_helper_no_entity(self):
  # The shared fixture points --update-helper at a missing file, as on builds without the A/B updater.
  self.hello();self.s.sendall(frame(11));types=[]
  while not types or types[-1]!=19:types.append(receive(self.s)[0])
  self.assertNotIn(116,types);self.assertEqual(types[-1],19)
if __name__=='__main__':unittest.main()
