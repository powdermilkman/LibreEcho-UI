/* Execute the real Privacy renderer and save handler without a device. */
'use strict';
const assert=require('assert'),fs=require('fs'),vm=require('vm');
const source=fs.readFileSync('web/js/privacy-ui.js','utf8');
const onDevice='no microphone audio leaves this device';
const unknown='Processing destinations could not be determined';
async function page(overrides={},failWrite='',pipelineResult=null) {
  const data={'/privacy':{local_only:false,audio_retention:'none',log_retention_hours:24},'/voice-pipeline':{mode:'off'},'/voice/clips':null,...overrides};
  const elements=new Map(),writes=[],toasts=[],content={innerHTML:''},state={busy:false};
  const $=id=>{if(!elements.has(id))elements.set(id,{value:'',checked:false});return elements.get(id);};
  const context={content,state,$,console,bindDirty(){},setBusy:value=>{state.busy=value;},toast:(message,error)=>toasts.push({message,error}),
    esc:value=>String(value).replace(/[&<>"']/g,c=>({'&':'&amp;','<':'&lt;','>':'&gt;','"':'&quot;',"'":'&#39;'}[c])),
    panel:(title,body)=>title+body,toggle:()=>'',select:()=>'',field:()=>'',saveButton:()=>'',
    api:async(path,options)=>{
      if(options?.method==='PUT') {
        const body=JSON.parse(options.body);writes.push({path,body});
        if(path===failWrite)throw new Error('Disable failed');
        if(path==='/voice-pipeline')data[path]={...data[path],mode:body.mode,...pipelineResult};
        else data[path]={...data[path],...body};
        return data[path];
      }
      assert(Object.hasOwn(data,path),'unexpected API route '+path);
      if(data[path] instanceof Error)throw data[path];
      return data[path];
    }};
  vm.createContext(context);vm.runInContext(source,context,{filename:'privacy-ui.js'});
  await context.privacyPage();assert.equal(writes.length,0,'render must be read-only');
  return {html:content.innerHTML,writes,toasts,async save(){
    $('#audio-retention-mode').value='none';$('#audio-retention-hours').value='24 hours';$('#audio-retention-max-mb').value='64 MiB';
    await $('#save-privacy').onclick();
  }};
}
(async()=>{
  const cases=[
    ['failed pipeline read',{'/voice-pipeline':new Error('Unavailable')},unknown],
    ['unknown pipeline mode',{'/voice-pipeline':{mode:'future'}},unknown],
    ['pending pipeline',{'/voice-pipeline':{mode:'off',restart:{state:'pending'}}},unknown],
    ['failed pipeline',{'/voice-pipeline':{mode:'off',restart:{state:'failed'}}},unknown],
    ['removed local mode',{'/voice-pipeline':{mode:'local'}},unknown],
    ['removed custom mode',{'/voice-pipeline':{mode:'custom',stt:{wyoming_uri:'tcp://whisper.example:10300'}}},unknown],
    ['Home Assistant',{'/voice-pipeline':{mode:'home-assistant',home_assistant:{protocol:'esphome',port:6053,ready:true,connected:true}}},'Microphone audio is sent to the Home Assistant host'],
    ['voice off',{},onDevice]
  ];
  for(const [name,data,notice] of cases) {
    const result=await page(data);assert(result.html.includes(notice),name+': expected disclosure');
    if(name!=='voice off')assert(!result.html.includes(onDevice),name+': must not claim on-device');
    console.log('privacy disclosure: '+name+': ok');
  }
  /* The assistant and GPT-Live are gone: the page neither reads nor writes them. */
  const ha=await page({'/voice-pipeline':{mode:'home-assistant',home_assistant:{port:6053,ready:true,connected:true}}});
  assert(ha.html.includes('<dt>Home Assistant')&&ha.html.includes('6053')&&!ha.html.includes('GPT-Live')&&!ha.html.includes('Language model'));
  assert(!ha.html.includes('Whisper')&&!ha.html.includes('Piper')&&!ha.html.includes('network AI')&&!ha.html.includes('speech recognition'),'removed speech services must not be shown');
  await ha.save();
  assert(!ha.writes.some(x=>x.path==='/live'||x.path==='/assistant'),'removed services must not be written');
  /* Saving privacy never switches the voice mode and never sends local_only:
     Home Assistant is turned on and off on the Integrations page. */
  assert.deepStrictEqual(ha.writes.map(x=>x.path),['/privacy'],'the privacy save writes only /privacy');
  assert(!Object.hasOwn(ha.writes[0].body,'local_only'),'the privacy save must not send local_only');
  assert(ha.toasts.some(x=>!x.error&&x.message==='Privacy settings saved'));
  const unavailableRoutes=await page({'/voice-pipeline':new Error('Unavailable')});
  await unavailableRoutes.save();
  assert.deepStrictEqual(unavailableRoutes.writes.map(x=>x.path),['/privacy'],'unknown routes must not prevent the privacy save');
  const failure=await page({'/voice-pipeline':{mode:'home-assistant'}},'/privacy');await failure.save();
  assert(failure.toasts.some(x=>x.error&&x.message==='Disable failed'));
  const off=await page();
  assert(off.html.includes('<dt>Voice pipeline</dt><dd>Off</dd>')&&!off.html.includes('<dt>Home Assistant'));
  console.log('privacy disclosure: saves and failures: ok');
})().catch(error=>{console.error(error);process.exitCode=1;});
