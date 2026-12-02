'use strict';
const assert=require('node:assert/strict');
const fs=require('node:fs');
const vm=require('node:vm');
const source=fs.readFileSync('web/js/app.js','utf8');
const page=source.slice(source.indexOf('async function wakePage()'),source.indexOf('function ledRing('));
assert(page.startsWith('async function wakePage()'));
const esc=s=>String(s).replace(/&/g,'&amp;').replace(/</g,'&lt;').replace(/>/g,'&gt;').replace(/"/g,'&quot;');
async function check(word,enabled=true){
 const content={innerHTML:''},test={},calls=[];
 const reported={wake_word:word,enabled,sensitivity:60,model_status:'loaded',cooldown_ms:2000};
 const context={state:{renderGeneration:1,page:'Wake Word'},content,esc,
  api:async path=>{assert.equal(path,'/wake-word');return reported},
  panel:(title,body)=>`<section>${title}${body}</section>`,
  select:()=>{throw Error('No unsupported model selector may be rendered')},
  range:()=>{throw Error('The tuner owns wake sensitivity: no second slider')},saveButton:()=>{throw Error('Nothing to save on the engine panel')},
  action:()=>'<button id="wake-test">Test</button>',
  $:selector=>({'#wake-test':test,'#wake-word':{value:'Custom model'}}[selector]),
  mutate:async(path,data)=>calls.push({path,data}),post:async()=>{}};
 vm.createContext(context);vm.runInContext(page,context);await context.wakePage();
 assert(content.innerHTML.includes(`<dt>Adapter-reported wake word</dt><dd>${esc(word||'Unavailable')}</dd>`));
 assert(!content.innerHTML.includes('<select'));
 assert(!content.innerHTML.includes('<option'));
 assert(content.innerHTML.includes('An owner-staged model reports its own name here; manage staged models in Wake-word models below.'));
 assert(content.innerHTML.includes('<div id="wake-models">'));
 assert(!content.innerHTML.includes('Custom voice mode')&&!content.innerHTML.includes('Local/Custom'));
 assert(content.innerHTML.includes('select or disable the installed wake model in Home Assistant'));
 assert(content.innerHTML.includes(enabled?'Enabled':'Disabled'));
 // One sensitivity control: the engine panel shows the value and points at the tuner.
 assert(content.innerHTML.includes('<dt>Detection sensitivity</dt><dd>60</dd>'));
 assert(content.innerHTML.includes('Threshold tuner below'));
 assert(content.innerHTML.includes('<div id="threshold-tuner">'));
 assert.equal(calls.length,0);
 assert.equal(reported.wake_word,word);assert.equal(reported.enabled,enabled);
}
(async()=>{
 for(const word of ['Alexa','alexa','LibreEcho','Computer','Echo','Custom model','Other <word>',''])await check(word);
 await check('Alexa',false);
 console.log('wake UI: truthful read-only label, no unsupported selection, sensitivity only in the tuner: ok');
})().catch(error=>{console.error(error);process.exitCode=1});
