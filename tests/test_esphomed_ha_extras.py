"""Home Assistant extras: a "Stop alarms and timers" button that dismisses
whatever timerd is ringing (the stand-in for a spoken "stop" now that voice
runs in Home Assistant), and a diagnostic Wi-Fi signal sensor read from
/proc/net/wireless (--wireless points at a fixture file here)."""
import os,pathlib,socket,struct,tempfile,time,unittest
from test_esphomed import Daemon,frame,receive
from test_esphomed_light import fields
WIRELESS='Inter-| sta-|   Quality        |   Discarded packets               | Missed | WE\n face | tus | link level noise |  nwid  crypt   frag  retry   misc | beacon | 22\n  wlan0: 0000   54.  %s.  -256        0      0      0      0      0        0\n'
LIST=[63,17,61,49,17,17,17,49,49,49,107,107,107,107,107,107,107,15,18,61,16,17,18,97,17,17,103,103,52,49,18,16,107,107,107,49,17,49,49,17,17,17,17,17,49,17,52,49,49,49,49,52,52,52,17,17,52,17,17,17,17,52,52,17,17,17,17,17,17,17,49,49,49,49,17,52,49,52,97,18,107,61,18,41,41,41,41,41,41,41,41,41,41,41,41,41,41,41,41,41,41,41,19]
def key_of(b):return struct.unpack('<I',fields(b)[2])[0]
def state_key(b):return struct.unpack('<I',fields(b)[1])[0]
class Extras(Daemon):
 def setUp(self):
  self.wdir=tempfile.TemporaryDirectory(prefix='esphomed-wifi-');self.wireless=pathlib.Path(self.wdir.name)/'wireless';self.set_level('-56')
  self.extra_args=['--wireless',str(self.wireless)];super().setUp()
 def tearDown(self):
  super().tearDown();self.wdir.cleanup()
 def set_level(self,level):
  tmp=self.wireless.with_suffix('.tmp');tmp.write_text(WIRELESS%level if level is not None else WIRELESS.split('  wlan0')[0]);os.replace(tmp,self.wireless)
 def listed(self):
  # Read the whole listing (up to ListEntitiesDone), so later entities never leak into the next read.
  self.hello();self.s.sendall(frame(11));got=[]
  while not got or got[-1][0]!=19:got.append(receive(self.s))
  return got
 def wifi_states(self,seconds,stop_after=None):
  got=[];end=time.monotonic()+seconds
  while time.monotonic()<end and (stop_after is None or len(got)<stop_after):
   self.s.settimeout(max(.01,end-time.monotonic()))
   try:t,b=receive(self.s)
   except (TimeoutError,socket.timeout):break
   if t==25 and state_key(b)==74:
    f=fields(b);got.append(None if f.get(3) else struct.unpack('<f',f[2])[0])
  self.s.settimeout(3);return got
 def test_lists_stop_button_and_wifi_signal(self):
  msgs=self.listed();self.assertEqual([t for t,_ in msgs],LIST)
  stop=[b for t,b in msgs if t==61 and key_of(b)==405];self.assertEqual(len(stop),1)
  button=fields(stop[0]);self.assertEqual((button[1],button[3],button[5]),(b'stop_ringing',b'Stop alarms and timers',b'mdi:alarm-off'))
  sensors=[b for t,b in msgs if t==16 and key_of(b)==74];self.assertEqual(len(sensors),1);wifi=fields(sensors[0])
  self.assertEqual((wifi[1],wifi[3],wifi[6],wifi[9],wifi[10],wifi[13]),(b'wifi_signal',b'Wi-Fi signal',b'dBm',b'signal_strength',1,2),'measurement, diagnostic')
 def test_stop_button_dismisses_everything_ringing(self):
  self.listed();self.s.sendall(frame(62,b'\x0d'+struct.pack('<I',405)))
  end=time.monotonic()+2
  while time.monotonic()<end and not any(c['cmd']=='dismiss_all' for c in self.adapters['timer'].calls):time.sleep(.02)
  self.assertTrue(any(c['cmd']=='dismiss_all' for c in self.adapters['timer'].calls),self.adapters['timer'].calls)
  # The connection stays up and the cancel button still means "cancel the voice turn".
  self.s.sendall(frame(7));self.assertEqual(receive(self.s)[0],8)
 def test_signal_on_subscribe_and_on_change(self):
  self.listed();self.s.sendall(frame(20));self.assertEqual(self.wifi_states(1.5,stop_after=1),[-56.0])
  # The poll runs every 10 s; a 1 dB wobble is not sent, a 6 dB change is.
  self.set_level('-57');self.assertEqual(self.wifi_states(11),[])
  self.set_level('-63');self.assertEqual(self.wifi_states(11,stop_after=1),[-63.0])
 def test_unsigned_level_and_lost_interface(self):
  self.set_level('200');self.listed();self.s.sendall(frame(20));self.assertEqual(self.wifi_states(1.5,stop_after=1),[-56.0])
  self.set_level(None);self.assertEqual(self.wifi_states(11,stop_after=1),[None])
class NoWireless(Daemon):
 def test_no_interface_no_sensor(self):
  # The shared fixture points --wireless at a missing file, as with Wi-Fi down.
  self.hello();self.s.sendall(frame(11));types=[]
  while not types or types[-1]!=19:types.append(receive(self.s)[0])
  self.assertEqual(types,[t for i,t in enumerate(LIST) if t!=16 or i==len(LIST)-72])  # Wi-Fi gone; the sleep timer sensor stays
if __name__=='__main__':unittest.main()
