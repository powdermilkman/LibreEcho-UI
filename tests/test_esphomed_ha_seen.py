"""esphomed records the last Home Assistant connection on /data (--ha-seen-file
here) so the control centre can say "connected before, not since" after an
update; it is rewritten at most hourly to spare the flash."""
import os,pathlib,tempfile,time,unittest
from test_esphomed import Daemon
class HaSeen(Daemon):
 def test_hello_records_last_connection_once_an_hour(self):
  path=self.p/'ha-last-seen';self.assertFalse(path.exists())
  before=int(time.time());self.hello();end=time.monotonic()+2
  while not path.exists() and time.monotonic()<end:time.sleep(.02)
  first=int(path.read_text());self.assertTrue(before<=first<=int(time.time())+1,first)
  # A reconnect inside the hour does not rewrite it.
  stamp=path.stat().st_mtime_ns;self.s.close();self.s=self.connect();self.hello();time.sleep(.3)
  self.assertEqual(path.stat().st_mtime_ns,stamp);self.assertEqual(int(path.read_text()),first)
class OldRecord(Daemon):
 def setUp(self):
  self.seen_dir=tempfile.TemporaryDirectory(prefix='esphomed-seen-');self.seen=pathlib.Path(self.seen_dir.name)/'ha-last-seen'
  self.seen.write_text('1600000000\n');self.extra_args=['--ha-seen-file',str(self.seen)];super().setUp()
 def tearDown(self):
  super().tearDown();self.seen_dir.cleanup()
 def test_record_from_an_earlier_boot_is_kept_until_ha_returns(self):
  # Loaded, not rewritten, at start; refreshed on the next connection.
  time.sleep(.3);self.assertEqual(self.seen.read_text(),'1600000000\n')
  self.hello();end=time.monotonic()+2
  while int(self.seen.read_text())==1600000000 and time.monotonic()<end:time.sleep(.02)
  self.assertGreater(int(self.seen.read_text()),1600000000)
if __name__=='__main__':unittest.main()
