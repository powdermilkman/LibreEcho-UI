"""Wake models from a trainer (keys 192-194): install_wake_model(name, manifest, model_url, sha256, select)
downloads the model with curl (a stand-in script here), installs it through the same checks as a control-centre
upload and, when asked, selects it; the Wake model install event reports installed or failed.
delete_wake_model(name) removes a model that is not in use. Real daemon, fake adapters."""
import hashlib,json,os,pathlib,socket,struct,tempfile,time,unittest
from test_esphomed import frame,num,receive,text,tflite_model
from test_esphomed_led_light import all_fields
from test_esphomed_services import Services,call,string_arg

INSTALL,DELETE,EVENT,EVENT_STATE=192,193,194,108
def key_of(raw):return struct.unpack('<I',raw)[0]
def bool_arg(value):return num(1,1 if value else 0)
def manifest(name,word='Hey Word'):
 return json.dumps({'type':'micro','version':2,'wake_word':word,'model':name+'.tflite','micro':{'probability_cutoff':0.97,'sliding_window_size':5,'feature_step_size':10,'tensor_arena_size':26080}})
CURL='#!/bin/sh\nout=\nwhile [ $# -gt 0 ]; do\n if [ "$1" = --output ]; then out=$2; fi\n last=$1\n shift\ndone\necho "$last" >> "$FAKE_CURL_LOG"\n[ -n "$FAKE_CURL_EXIT" ] && exit "$FAKE_CURL_EXIT"\ncp "$FAKE_CURL_SOURCE" "$out"\n'

class WakeInstall(Services):
 def setUp(self):
  self.work=tempfile.TemporaryDirectory(prefix='wake-install-',dir=os.environ.get('TMPDIR'));w=pathlib.Path(self.work.name)
  self.model=tflite_model();(w/'model.tflite').write_bytes(self.model);self.sha=hashlib.sha256(self.model).hexdigest()
  curl=w/'curl';curl.write_text(CURL);curl.chmod(0o700);self.log=w/'curl.log'
  self.saved={k:os.environ.get(k) for k in ('LIBREECHO_WAKE_FETCH_CURL','FAKE_CURL_SOURCE','FAKE_CURL_LOG','FAKE_CURL_EXIT')}
  os.environ.update(LIBREECHO_WAKE_FETCH_CURL=str(curl),FAKE_CURL_SOURCE=str(w/'model.tflite'),FAKE_CURL_LOG=str(self.log))
  os.environ.pop('FAKE_CURL_EXIT',None)
  if getattr(self,'curl_exit',None):os.environ['FAKE_CURL_EXIT']=self.curl_exit
  super().setUp()
 def tearDown(self):
  super().tearDown()
  for k,v in self.saved.items():
   if v is None:os.environ.pop(k,None)
   else:os.environ[k]=v
  self.work.cleanup()
 def install(self,name,url='http://192.168.1.127:8789/api/trained_wake_words/hey_word.tflite',sha=None,select=True,body=None):
  self.s.sendall(call(INSTALL,string_arg(name),string_arg(body or manifest(name)),string_arg(url),string_arg(sha or self.sha),bool_arg(select)))
 def events(self,seconds=5):
  got=[];end=time.monotonic()+seconds
  while time.monotonic()<end and not got:
   self.s.settimeout(.05)
   try:t,b=receive(self.s)
   except (TimeoutError,socket.timeout):continue
   f=dict(all_fields(b))
   if t==EVENT_STATE and key_of(f[1])==EVENT:got.append(f[2].decode())
  self.s.settimeout(3);return got
 def configured(self):
  self.s.sendall(frame(121))
  while True:
   t,b=receive(self.s)
   if t==122:return b

 def test_listed(self):
  self.subscribe()
  svc={dict(f)[1]:f for f in (all_fields(b) for t,b in self.listed if t==41)}
  self.assertEqual(key_of(dict(svc[b'install_wake_model'])[2]),INSTALL)
  self.assertEqual([(dict(a)[1],dict(a)[2]) for a in (all_fields(v) for k,v in svc[b'install_wake_model'] if k==3)],
   [(b'name',3),(b'manifest',3),(b'model_url',3),(b'sha256',3),(b'select',0)])
  self.assertEqual([(dict(a)[1],dict(a)[2]) for a in (all_fields(v) for k,v in svc[b'delete_wake_model'] if k==3)],[(b'name',3)])
  events=[dict(all_fields(b)) for t,b in self.listed if t==107];ours=[e for e in events if key_of(e[2])==EVENT][0]
  self.assertEqual((ours[1],ours[3]),(b'wake_model_install',b'Wake model install'))

 def test_install_selects_and_reports(self):
  self.subscribe();self.install('hey_word_v2')
  self.assertEqual(self.events(),['installed'])
  self.assertTrue((self.p/'wakeword-models'/'hey_word_v2'/'hey_word_v2.tflite').exists())
  self.assertEqual((self.p/'wake-model').read_text().strip(),'hey_word_v2')
  self.assertEqual(json.loads(self.config.read_text())['esphome_active_wake_word'],'hey_word_v2')
  b=self.configured();self.assertIn(text(1,'hey_word_v2'),b);self.assertIn(text(2,'Hey Word'),b)
  self.assertEqual(self.log.read_text().split(),['http://192.168.1.127:8789/api/trained_wake_words/hey_word.tflite'])
  # The same name again: already there, still reported installed, nothing downloaded.
  self.install('hey_word_v2');self.assertEqual(self.events(),['installed']);self.assertEqual(len(self.log.read_text().split()),1)

 def test_install_without_select_keeps_the_current_word(self):
  self.subscribe();self.install('hey_word_v3',select=False)
  self.assertEqual(self.events(),['installed'])
  self.assertTrue((self.p/'wakeword-models'/'hey_word_v3').is_dir());self.assertFalse((self.p/'wake-model').exists())

 def test_wrong_checksum_reports_failed(self):
  self.subscribe();self.install('hey_word_v2',sha='0'*64)
  self.assertEqual(self.events(),['failed']);self.assertFalse((self.p/'wakeword-models'/'hey_word_v2').exists())

 def test_bad_manifest_reports_failed(self):
  self.subscribe();self.install('hey_word_v2',body=manifest('other'))
  self.assertEqual(self.events(),['failed']);self.assertFalse((self.p/'wakeword-models'/'hey_word_v2').exists())

 def test_delete_removes_unused_and_keeps_the_selected(self):
  self.subscribe();self.install('old_word');self.assertEqual(self.events(),['installed'])
  self.install('new_word');self.assertEqual(self.events(),['installed'])
  self.s.sendall(call(DELETE,string_arg('new_word')));self.s.sendall(call(DELETE,string_arg('old_word')))
  end=time.monotonic()+3
  while (self.p/'wakeword-models'/'old_word').exists() and time.monotonic()<end:time.sleep(.02)
  self.assertFalse((self.p/'wakeword-models'/'old_word').exists())
  self.assertTrue((self.p/'wakeword-models'/'new_word').exists(),'the word in use is never deleted')
  b=self.configured();self.assertNotIn(text(1,'old_word'),b);self.assertIn(text(1,'new_word'),b)

 def test_malformed_calls_close_the_client(self):
  for bad in (dict(name='../x'),dict(url='file:///etc/passwd'),dict(sha='abc'),dict(name='')):
   self.fresh_client();args=dict(name='hey_word_v2');args.update(bad)
   self.install(args['name'],**{k:v for k,v in bad.items() if k!='name'});self.assert_closed()
  self.assertFalse(self.log.exists(),'nothing was downloaded')

class DownloadFails(WakeInstall):
 curl_exit='7'
 def test_download_failure_reports_failed(self):
  self.subscribe();self.install('hey_word_v2');self.assertEqual(self.events(),['failed'])
  self.assertFalse((self.p/'wakeword-models'/'hey_word_v2').exists())
 # The inherited cases assume a working download.
 test_install_selects_and_reports=test_install_without_select_keeps_the_current_word=None
 test_delete_removes_unused_and_keeps_the_selected=None

if __name__=='__main__':unittest.main()
