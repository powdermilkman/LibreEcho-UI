#!/usr/bin/env python3
"""Contracts for PR 141's bounded TLS and authentication fixes."""
from pathlib import Path
import json

http = Path("src/http_server.c").read_text(encoding="utf-8")
api = Path("src/api.c").read_text(encoding="utf-8")
runner = Path("tests/run_tests.sh").read_text(encoding="utf-8")
main = Path("src/main.c").read_text(encoding="utf-8")
openapi = json.loads(Path("web/openapi.json").read_text(encoding="utf-8"))
docs = Path("docs/API.md").read_text(encoding="utf-8")

assert '#include "inherited_fds.h"' in http
assert http.count("le_close_inherited_fds(fd);") >= 5
assert "start_api_worker(c->fd,api,&q)" in http
assert "start_pcm_stream(c->fd,selected_channel)" in http
assert "opendir(\"/proc/self/fd\")" in Path("src/inherited_fds.c").read_text(encoding="utf-8")
assert "inherited != keep_fd" in Path("src/inherited_fds.c").read_text(encoding="utf-8")
assert "relay_ls=socket(AF_INET,SOCK_STREAM,0)" in http
assert "c[i].secure_transport=1" in http
assert "q.https=c->secure_transport;" in http
assert http.index("bind(tls_ls") < http.index("if(o->run_user[0])")
assert http.index("listen(tls_ls,max)") < http.index("if(o->run_user[0])")
assert http.index("if(o->tls_port>0)") < http.index("if(o->run_user[0])")
assert "make build/test-auth-transport" in runner
assert "make build/test-inherited-fds" in runner
assert "make build/test-radiod-json" in runner
assert "connect-src 'self' https://geocoding-api.open-meteo.com" in http
assert "connect-src 'self' https://geocoding-api.open-meteo.com https://api.postcodes.io" in http
assert "json_escape" in Path("src/json.c").read_text(encoding="utf-8")
assert "test_unit.c" in runner

mac_start = main.index("static void apply_saved_mac_overrides")
mac_end = main.index("/* mkdir -p", mac_start)
mac_restore = main[mac_start:mac_end]
assert "address_rc = run_first_program(ip_paths, set);" in mac_restore
assert "up_rc = run_first_program(ip_paths, up);" in mac_restore
assert mac_restore.index("address_rc =") < mac_restore.index("up_rc =")
assert "Saved Wi-Fi MAC address could not be applied at boot" in mac_restore

network_schema = openapi["components"]["requestBodies"]["NetworkUpdate"]["content"][
    "application/json"]["schema"]
assert network_schema["properties"]["wifi_mac"]["pattern"].startswith("^$")
assert network_schema["properties"]["bt_mac"]["pattern"].startswith("^$")

start = api.index("static void auth_login_json")
end = api.index("static void auth_current_json", start)
login = api[start:end]
assert "q->https&&c->sessions_path[0]&&le_auth_save_issued_session" in login
assert "le_auth_save_issued_session" in api
assert "if(c->https_active)" not in login
assert "persist_auth_sessions(c)" in api
assert "The session could not be saved after logout" in api
assert "The initial session could not be saved" in api
assert "||(!strcmp(p,\"/api/v1/integrations/radio/play\")&&strcmp(q->method,\"POST\"))" in api
assert "||(!strcmp(p,\"/api/v1/integrations/radio/stop\")&&strcmp(q->method,\"POST\"))" in api
assert "||(!strcmp(p,\"/api/v1/integrations/radio\")&&strcmp(q->method,\"GET\")&&strcmp(q->method,\"PUT\"))" in api
assert "||(!strcmp(p,\"/api/v1/storage/usb/play\")&&strcmp(q->method,\"POST\"))" in api
assert "p[19]==0||p[19]=='?'" in api
assert "static int tls_directory_for_user" in main
assert "chown(path, user->pw_uid, user->pw_gid)" in main
assert "chmod(o.tls_cert,0600)||chmod(o.tls_key,0600)" in main
assert "if(!tp||tls_directory_for_user(tls_dir,tp)" in main

radio_apply_start = api.index("static int radio_apply")
radio_apply_end = api.index("/* The colour arrives", radio_apply_start)
radio_apply = api[radio_apply_start:radio_apply_end]
assert radio_apply.index("radio_save(c, staged, staged_count)") < radio_apply.index("memcpy(c->radio")
assert "enabled_result = json_get_bool(j, key, &value)" in radio_apply
assert "if (enabled_result < 0)" in radio_apply
assert "name_result = json_get_string(j, key, text, sizeof(text));" in radio_apply
assert "if (name_result < 0)" in radio_apply
assert "if (name_result == 0 || !text[0])" in radio_apply
assert "return LE_INVALID;" in radio_apply
assert "enabled_result = json_get_bool(saved, key, &value)" in api

features_start = api.index('if(!strcmp(p,"/api/v1/system/features"))')
features = api[features_start:api.index('if(!strcmp(p,"/api/v1/integrations/radio/play")', features_start)]
assert "want_host<0||want_https<0||want_sim<0" in features
assert features.index("persist_configuration(c)") < features.index("unlink(c->sessions_path)")

network_start = api.index('if(!strcmp(p,"/api/v1/network"))')
network = api[network_start:api.index('if(!strcmp(p,"/api/v1/network/wifi/scan")', network_start)]
assert "int result=json_get_string(q->body,key,m,sizeof(m))" in network
assert "result<0" in network
assert network.index("int result=json_get_string") < network.index('json_get_string(q->body,"hostname"')

assert "persisted_session_evicted" in Path("src/auth.h").read_text(encoding="utf-8")
assert "!q->https&&persist_auth_sessions(c)&&c->auth.persisted_session_evicted" in api
assert "evicted session could not be removed" in api

assert '#include "inherited_fds.h"' in http
assert http.count("le_close_inherited_fds(fd);") >= 5
assert "opendir(\"/proc/self/fd\")" in Path("src/inherited_fds.c").read_text(encoding="utf-8")
assert "inherited != keep_fd" in Path("src/inherited_fds.c").read_text(encoding="utf-8")
assert "target_end-target_start-1" in http

assert "LE_USB_ESCAPED_MAX" in api
assert "static int usb_relative_path_valid" in api
assert "!usb_relative_path_valid(rel)" in api
assert "if(!ch)return -1;" in api
assert "static int usb_disk_find(char*node,size_t node_size,char*part,size_t part_size)" in api
assert "bytes=fr*(unsigned long long)vfs.f_blocks" in api
assert "if(i+1>=size){overflow=1;continue;}" in api

audiod = Path("src/adapter/audiod.c").read_text(encoding="utf-8")
sample_start = audiod.index("static int start_sample")
assert "sample_fd = sample_open_fd(name);" in audiod[sample_start:]
assert audiod.index("sample_fd = sample_open_fd(name);", sample_start) < audiod.index("pid = fork();", sample_start)
assert "if (sample_fd < 0)" in audiod[sample_start:]

app = Path("web/js/app.js").read_text(encoding="utf-8")
assert "const persisted=new Map(stations.map(st=>[st.word,st]))" in app
assert "const sameStation=(a,b)=>" in app
assert "stored=persisted.get(v.word)" in app
usb_play = openapi["paths"]["/storage/usb/play"]["post"]
usb_body = usb_play["requestBody"]["content"]["application/json"]["schema"]
assert usb_play["requestBody"]["required"] is True
assert usb_body["required"] == ["path"]
assert usb_body["properties"]["path"]["maxLength"] == 255
assert "storage/usb/play" in docs
assert "Ordinary names such as" in docs
assert "501" in usb_play["responses"]
assert openapi["paths"]["/storage/usb"]["get"]["parameters"][0]["schema"]["maxLength"] == 255
assert "consecutive dots" in openapi["paths"]["/storage/usb"]["get"]["description"]
# Pause uses SIGSTOP, so parent death must also kill a stopped worker; SIGTERM
# would stay pending. Keep the parent-race guard and require the real paused
# parent-death regression in the native gate, not just this source assertion.
assert "prctl(PR_SET_PDEATHSIG, SIGKILL)" in Path("src/adapter/radiod.c").read_text(encoding="utf-8")
assert "test_esphome_radio_controls.py" in Path("Makefile").read_text(encoding="utf-8")
assert "getppid() != parent" in Path("src/adapter/radiod.c").read_text(encoding="utf-8")
assert "utf8_prefix" in Path("src/adapter/btd.c").read_text(encoding="utf-8")
assert "bond_name_json" in Path("src/adapter/btd.c").read_text(encoding="utf-8")

buttons_start = api.index('if(!strcmp(p,"/api/v1/buttons")')
buttons_end = api.index('if(!strcmp(p,"/api/v1/privacy")', buttons_start)
buttons = api[buttons_start:buttons_end]
assert buttons.index("rc=persist_configuration(c)") < buttons.index("buttons_json(c,r)")
assert "short_field=json_get_string" in buttons
assert "long_field=json_get_string" in buttons
assert "short_field<0||long_field<0" in buttons
assert "Button settings could not be saved" in buttons
assert "persist_auth_sessions(c)&&le_auth_save_persisted_sessions" in api
assert "User was removed, but sessions could not be saved" in api
assert "old_short[sizeof(c->button_short)]" in api
assert "memcpy(c->button_short,old_short,sizeof(old_short))" in api
assert "memcpy(c->button_action_sounds,old_sounds,sizeof(old_sounds))" in api
assert "button_action_sounds" in Path("tests/test_config.sh").read_text(encoding="utf-8")

# Follow-up closure: the update workers close inherited descriptors like the
# assistant, PCM and kernel-log workers, and every present feature field is
# validated before the USB role side effect.
assert "le_close_inherited_fds(fd);(void)stream_update_upload(" in http
assert "le_close_inherited_fds(fd);(void)run_update_fetch(" in http
for key, variable in (("usb_host", "host"), ("https", "hv"), ("simulation", "sim"), ("acoustic_events", "av")):
    assert f'json_get_top_level_bool(q->body,q->body_len,"{key}",&{variable})' in features
assert features.index("want_host<0||want_https<0||want_sim<0||want_aed<0") < features.index("usb_role_write")
assert features.index("want_host<1&&want_https<1&&want_sim<1&&want_aed<1") < features.index("usb_role_write")
assert "simulation, https or acoustic_events must be boolean" in features

# The config importer consumes every exported feature and MAC setting.
assert 'feature_https_field=json_get_bool(j,"feature_https",&feature_https)' in api
assert 'feature_simulation_field=json_get_bool(j,"feature_simulation",&feature_simulation)' in api
assert 'mac_wifi_field=json_get_string(j,"mac_wifi",mac_wifi,sizeof(mac_wifi))' in api
assert 'mac_bt_field=json_get_string(j,"mac_bt",mac_bt,sizeof(mac_bt))' in api
assert 'c->feature_https=feature_https;' in api
assert 'snprintf(c->mac_wifi,sizeof(c->mac_wifi),"%s",canon)' in api

# The light sensor retries a miss instead of caching it.
light_src = Path("src/backend_linux.c").read_text(encoding="utf-8")
light_start = light_src.index("static const char *light_sensor_dir(void)")
light_end = light_src.index("static int light_attr(", light_start)
light_fn = light_src[light_start:light_end]
assert "static int searched" not in light_fn
assert "if (found)" in light_fn

# radiod accumulates partial frames instead of discarding them.
radiod_src = Path("src/adapter/radiod.c").read_text(encoding="utf-8")
assert "static int mp3_take_frame(" in radiod_src
assert "Incomplete frame at the head: keep it and ask for more input." in radiod_src
assert "mp3_take_frame(&decoder, in, &filled, sizeof(in), pcm," in radiod_src
assert "make build/test-radiod-mp3-frames" in runner
assert "./build/test-radiod-mp3-frames" in runner

# HTTPS is documented alongside the other system features.
assert 'https' in openapi["paths"]["/system/features"]["put"]["requestBody"]["content"]["application/json"]["schema"]["properties"]
assert "`https` enables or disables the HTTPS listener" in docs
assert '"https_active": false' in docs

print("PR 141 transport/auth/USB/radio source contract: ok")
