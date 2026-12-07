/* Home Assistant first: the overview reports whether Home Assistant is
   connected and, until it is, explains how to add the device (ESPHome, port
   6053). The setup wizard offers voice with Home Assistant as an opt-out and
   ends with the same next step. */
'use strict';
const assert=require('assert'),fs=require('fs'),vm=require('vm');
const app=fs.readFileSync('web/js/app.js','utf8');
const setupHtml=fs.readFileSync('web/setup.html','utf8'),setupJs=fs.readFileSync('web/js/setup.js','utf8');

const context={esc:v=>String(v).replace(/[&<>"']/g,c=>({'&':'&amp;','<':'&lt;','>':'&gt;','"':'&quot;',"'":'&#39;'}[c]))};
vm.createContext(context);
for(const name of ['haConnected','haLost','haStatusLabel','haAddHint']){
  const fn=app.match(new RegExp('function '+name+'\\([^)]*\\)\\{[^\\n]*\\}'));
  assert(fn,name+' is defined on one line');
  vm.runInContext(fn[0],context);
}
const ha=(connected,ready,mode='home-assistant')=>({mode,home_assistant:{protocol:'esphome',port:6053,ready,connected}});
assert.equal(context.haStatusLabel(ha(true,true)),'Connected');
assert.equal(context.haStatusLabel(ha(false,true)),'Not added yet');
assert.equal(context.haStatusLabel(ha(false,false)),'Starting');
assert.equal(context.haStatusLabel(ha(false,true,'off')),'Voice off');
assert.equal(context.haStatusLabel(null),'Unknown');
// One state with the Voice assistant page's reconnect notice: Lost once HA has stayed away ten minutes.
const lost=(age)=>({mode:'home-assistant',home_assistant:{connected:false,ready:true,last_connected:1800000000-age}});
assert.equal(context.haStatusLabel(lost(3600),1800000000),'Lost');
assert.equal(context.haStatusLabel(lost(120),1800000000),'Not added yet');
assert.equal(context.haStatusLabel({mode:'home-assistant',home_assistant:{connected:false,ready:true,last_connected:0}},1800000000),'Not added yet');
assert.equal(context.haConnected(ha(true,true)),true);
assert.equal(context.haConnected(null),false);

const hint=context.haAddHint(ha(false,true),{hostname:'kitchen'},{ip:'192.0.2.7'});
assert(hint.includes('Add this device to Home Assistant'),'the hint shows while Home Assistant is not connected');
assert(hint.includes('<code>kitchen.local</code>')&&hint.includes('<code>192.0.2.7</code>')&&hint.includes('<code>6053</code>'),'the hint names the host, the address and the ESPHome port');
assert.equal(context.haAddHint(ha(true,true),{hostname:'kitchen'},{ip:'192.0.2.7'}),'','no hint once connected');
assert.equal(context.haAddHint(ha(false,true,'off'),{hostname:'kitchen'},{}),'','no hint while voice is off');
assert(context.haAddHint(ha(false,true),{hostname:'<x>'},{}).includes('&lt;x&gt;.local'),'the hostname is escaped');
assert(/metric\('home','Home Assistant',haStatusLabel\(vp\)/.test(app),'the overview status panel lists Home Assistant');
assert(app.includes('${haAddHint(vp,d,n)}'),'the overview renders the add hint');

assert(setupHtml.includes('<input id="setup-ha-voice" type="checkbox" checked>'),'voice with Home Assistant starts on in setup');
assert(!setupHtml.includes('setup-local'),'the old local-only switch is gone from setup');
assert(setupJs.includes("setup.data.local_only=!$('#setup-ha-voice').checked;"),'turning voice off saves local_only');
assert(setupHtml.includes('id="ha-next"')&&setupHtml.includes('port <b>6053</b>'),'the finished screen says how to add the device to Home Assistant');
assert(setupJs.includes("$('#ha-host')"),'the finished screen fills in the host');
console.log('Home Assistant first UI: ok');
