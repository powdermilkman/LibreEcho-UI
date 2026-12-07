'use strict';

function homeAssistantVoiceStatus(enabled,pipeline) {
  const restart=pipeline?.restart?.state,ha=pipeline?.home_assistant;
  let status='Not configured';
  if(restart==='failed')status='Failed';
  else if(restart==='pending')status=enabled?'Enabling':'Disabling';
  else if(enabled) {
    status='Configured — status unavailable';
    if(pipeline?.mode==='home-assistant'&&restart==='ready'&&
        typeof ha?.ready==='boolean'&&typeof ha?.connected==='boolean') {
      status=!ha.ready?'Unavailable':ha.connected?'Connected':'Ready — awaiting Home Assistant';
    }
  }
  return {status,okay:status==='Connected'};
}

/*
 * Home Assistant onboarding, mirroring the stock ESPHome flow: HA discovers the
 * satellite over mDNS (or the owner adds it by host and port 6053), then asks
 * for the device's API encryption key. The key is the one libreecho-esphomed
 * generated and stores; the link opens HA's "add ESPHome integration" flow.
 */
const HOME_ASSISTANT_DEFAULT_URL='http://homeassistant.local:8123';
function homeAssistantSetupLink(url) {
  const base=String(url||HOME_ASSISTANT_DEFAULT_URL).replace(/\/+$/,'');
  return /^https?:\/\/[^\s"'<>`]+$/.test(base)?base+'/config/integrations/dashboard/add?domain=esphome':'';
}
/*
 * Optional features and sensors of the ESPHome satellite, off unless the owner
 * switches them on. This is the one place for them: each switch saves at once
 * through PUT /home-assistant/options; the satellite reloads and Home Assistant
 * reconnects. The third field groups them on the card.
 */
const HOME_ASSISTANT_OPTIONS=[
  ['server_wake','Wake word in Home Assistant','Home Assistant listens for the wake word instead of this device. The microphone audio is streamed to Home Assistant all the time.','feature'],
  ['bluetooth_proxy','Bluetooth proxy (experimental)','Passes nearby Bluetooth Low Energy advertisements to Home Assistant and lets it connect to BLE devices.','feature'],
  ['speech_text_sensors','Transcript sensors','Adds Last transcript and Last reply sensors. What was said becomes visible in Home Assistant.','sensor'],
  ['room_level_sensor','Room level','Adds a sound level sensor in dBFS. No audio leaves the device for it.','sensor'],
  ['sound_activity_sensor','Sound activity','Adds Sound activity (quiet, some or busy) and Restlessness sensors from the room level. No audio leaves the device.','sensor'],
  ['voice_heard_sensor','Voice heard','Turns on when someone talks near this device, so Home Assistant can announce in the room where a person is. Only on or off leaves the device.','sensor'],
  ['sound_events','Sound events','Reports household sounds such as a smoke alarm, doorbell or dog bark as a Sound event. Recognised on the device; no audio leaves it.','sensor']
];
function homeAssistantOptionsPanel(options) {
  if(!options||typeof options!=='object')return '';
  const group=kind=>HOME_ASSISTANT_OPTIONS.filter(o=>o[3]===kind).map(([name,label,help])=>`${toggle(label,options[name]===true,'ha-option-'+name)}<p class="muted">${help}</p>`).join('');
  return `<div class="ha-options" id="ha-options">
    <h4>Optional features</h4>
    <p class="muted">Home Assistant reconnects after a change.</p>
    ${group('feature')}
    <h4>Sensors for Home Assistant</h4>
    ${group('sensor')}
    <p class="muted">Knock gestures are set with the other buttons on the LED &amp; Buttons page.</p>
  </div>`;
}
function bindHomeAssistantOptions() {
  for(const [name,label] of HOME_ASSISTANT_OPTIONS) {
    const input=$('#ha-option-'+name);
    if(input)input.onchange=()=>mutate('/home-assistant/options',{[name]:input.checked===true},label+(input.checked?' turned on':' turned off'));
  }
}/*
 * "Connected before, not since": esphomed records the last Home Assistant
 * connection on /data, so after an update, a reinstall or a new Home Assistant
 * the page can say so and lead with the setup steps below instead of looking
 * merely idle. Quiet for ten minutes so a normal reboot or HA restart does not
 * trip it.
 */
const HOME_ASSISTANT_LOST_NOTICE=true; /* the rule is haLost() in app.js, shared with the overview */
function homeAssistantLostNotice(enabled,pipeline,nowSeconds) {
  const ha=pipeline?.home_assistant,last=Number(ha?.last_connected||0);
  if(!enabled||pipeline?.mode!=='home-assistant'||!haLost(ha,nowSeconds))return '';
  const when=new Date(last*1000).toLocaleString([], {dateStyle:'medium',timeStyle:'short'});
  return `<p class="notice" role="status" id="ha-lost">Home Assistant was connected until ${esc(when)} but has not reconnected. If the device was updated or reinstalled, or Home Assistant was replaced, set it up again with the steps below. In Home Assistant you may need to remove the old LibreEcho device first, then add it again with the encryption key.</p>`;
}
function homeAssistantSetupPanel(ha,connected) {
  ha=ha||{};const url=ha.url||HOME_ASSISTANT_DEFAULT_URL,key=ha.encryption_key||'';
  const link=homeAssistantSetupLink(url),host=location.hostname||'this device';
  const keyRow=key
    ?`<div class="field"><span>Encryption key</span><div class="ha-key-row"><code id="ha-encryption-key" class="ha-key" data-revealed="false">${'•'.repeat(16)}</code>
        <button type="button" class="secondary-btn" id="ha-key-reveal" aria-controls="ha-encryption-key">Show</button>
        ${provenanceCopy('encryption key',key)}</div></div>`
    :`<p class="muted">The encryption key is generated when the Home Assistant satellite starts. Refresh this page in a moment.</p>`;
  return `<div class="ha-setup" id="ha-setup">
    <h4>${connected?'Home Assistant setup details':'Set up in Home Assistant'}</h4>
    <ol class="ha-setup-steps">
      <li>Open Home Assistant. LibreEcho is usually discovered automatically under <strong>Settings → Devices &amp; services</strong>; otherwise add the <strong>ESPHome</strong> integration with host <code>${esc(host)}</code> and port <code>6053</code>.</li>
      <li>When Home Assistant asks for the encryption key, paste the key below.</li>
    </ol>
    ${keyRow}
    ${field('Home Assistant address',url,'ha-url','url','placeholder="'+HOME_ASSISTANT_DEFAULT_URL+'" spellcheck="false" autocomplete="off"')}
    <div class="button-row">
      ${link?`<a class="primary-btn" id="ha-open-link" href="${esc(link)}" target="_blank" rel="noopener noreferrer">Set up in Home Assistant</a>`:''}
      <button class="save-btn save-changes" id="save-ha-url" disabled>Save address</button>
    </div>
    ${homeAssistantOptionsPanel(ha.options)}
  </div>`;
}
function bindHomeAssistantSetup() {
  const reveal=$('#ha-key-reveal'),code=$('#ha-encryption-key');
  if(reveal&&code) {
    const copy=code.parentElement?.querySelector('.copy-provenance');
    reveal.onclick=()=>{
      const show=code.dataset.revealed!=='true';
      code.textContent=show?(copy?.dataset.copyValue||''):'•'.repeat(16);
      code.dataset.revealed=show?'true':'false';
      reveal.textContent=show?'Hide':'Show';
    };
  }
  const input=$('#ha-url'),save=$('#save-ha-url'),open=$('#ha-open-link');
  if(!input||!save)return;
  bindDirty(['#ha-url'],'#save-ha-url');
  input.addEventListener('input',()=>{
    const link=homeAssistantSetupLink(input.value.trim()||HOME_ASSISTANT_DEFAULT_URL);
    if(open){if(link)open.href=link;open.classList.toggle('disabled',!link);}
  });
  save.onclick=()=>mutate('/home-assistant',{url:input.value.trim()||HOME_ASSISTANT_DEFAULT_URL},'Home Assistant address saved');
}

const HIDDEN_INTEGRATIONS=new Set(['mqtt']);

async function integrationsPage() {
  const generation=state.renderGeneration,page=state.page;
  const [d,pipeline,homeAssistant]=await Promise.all([
    api('/integrations'),
    api('/voice-pipeline').catch(()=>({})),
    api('/home-assistant').then(async ha=>({...ha,options:await Promise.resolve(api('/home-assistant/options')).catch(()=>null)})).catch(()=>({}))
  ]);
  if(generation!==state.renderGeneration||page!==state.page)return;
  clearTimeout(state.timer);
  /*
   * integrationBlurb/integrationStatus come from app.js, which loads first.
   * An integration the image was built without reports installed:false; it is
   * listed so the absence is visible, but renders no toggle or save button --
   * enabling it could only ever fail. The handler loop below skips those rows.
   */
  /*
   * MQTT is listed by the API but the image has no MQTT client, so its switch
   * stored a setting nothing read (#369). Keep it off the page until a client
   * ships; the API entry stays so existing callers are unaffected.
   */
  const shown=d.items.filter(x=>!HIDDEN_INTEGRATIONS.has(x.id));
  const homeAssistantEnabled=d.items.some(x=>x.id==='home-assistant'&&x.enabled);
  const homeAssistantState=homeAssistantVoiceStatus(homeAssistantEnabled,pipeline);
  const transitionError=pipeline?.restart?.error
    ?`<p class="notice" role="alert">Voice pipeline error: ${esc(pipeline.restart.error)}</p>`:'';
  const integrations=shown.map(x=>collapsiblePanel(x.name,
    `<p class="muted">${integrationBlurb(x)}</p>
    ${x.installed===false?'':toggle('Enabled',x.enabled,'int-'+x.id,x.forced)}
    <div class="status-line"><span class="status-dot ${x.id==='home-assistant'?(homeAssistantState.okay?'ok':''):(x.enabled?'ok':'')}"></span><span>${esc(x.id==='home-assistant'&&x.installed!==false?homeAssistantState.status:integrationStatus(x))}</span></div>
    ${x.id==='home-assistant'?transitionError:''}
    ${x.id==='sendspin'&&x.enabled&&x.installed!==false?'<div id="sendspin-detail" aria-live="polite"><p class="muted">Checking the player\u2026</p></div>':''}
    ${x.installed===false?'':saveButton('save-int-'+x.id)}`
  )).join('');

  if(homeAssistantEnabled) {
    content.innerHTML=`<div class="integration-grid">
      <section class="panel setting-panel voice-assistants wide"><h3>Voice Assistants</h3>${collapsiblePanel(homeAssistantState.okay?'Managed by Home Assistant':'Home Assistant voice',`<div class="assistant-heading"><div><span class="source-pill">Integration</span><h4>Home Assistant</h4><p class="muted">${homeAssistantState.okay?'Voice is handled by Home Assistant over the encrypted ESPHome connection (TCP 6053).':'Home Assistant is selected for voice using the encrypted ESPHome connection (TCP 6053).'} Your Local and Custom settings are kept for when you disable Home Assistant. The on-device assistant (Local LLM and ChatGPT) controls stay hidden while the Home Assistant integration is enabled. Disable it on this page to use the on-device assistant.</p></div><div class="assistant-state"><span class="status-dot ${homeAssistantState.okay?'ok':''}"></span>${esc(homeAssistantState.status)}</div></div>${homeAssistantLostNotice(homeAssistantEnabled,pipeline)}${homeAssistantSetupPanel(homeAssistant,homeAssistantState.okay)}`,'assistant-mode',!homeAssistantState.okay)}</section>
      ${integrations}
    </div>`;
  } else {
    /* Voice runs through Home Assistant only; the wake word stays on the device. */
    content.innerHTML=`<div class="integration-grid">
      <section class="panel setting-panel voice-assistants wide"><h3>Voice Assistants</h3><p class="muted">Voice on this device is handled by Home Assistant. Turn on the Home Assistant integration below to use it; the wake word is always detected on the device.</p></section>
      ${integrations}
    </div>`;
  }

  if(homeAssistantEnabled){bindHomeAssistantSetup();bindHomeAssistantOptions();bindProvenanceCopy();}
  shown.forEach(x=>{
    const save=$('#save-int-'+x.id);
    if(!save)return;                       /* not installed: nothing rendered to bind */
    bindDirty(['#int-'+x.id],'#save-int-'+x.id);
    save.onclick=()=>{
      mutate('/integrations/'+x.id,{enabled:$('#int-'+x.id).checked},x.name+' changes saved');
    };
  });
  if($('#sendspin-detail'))await sendspinDetail();
}

/*
 * Sendspin card detail: live player status and the pairing token. The token is
 * fetched only when the owner asks, shown in a read-only field with Copy and
 * Hide, and never stored in localStorage, state or the page after Hide.
 */
async function sendspinDetail(){
  let s;
  try{s=await api('/sendspin');}
  catch(e){const host=$('#sendspin-detail');if(host)host.innerHTML=`<p class="error-text">${esc(e.message)}</p>`;return;}
  const host=$('#sendspin-detail');
  if(!host)return;                           /* the page changed meanwhile */
  host.innerHTML=`<div class="status-line"><span class="status-dot ${s.connected?'ok':''}"></span><span>${sendspinStateText(s)}</span></div>
    <p class="muted">Music Assistant finds this speaker on your network. To add it, pair it there with this speaker's pairing token.</p>
    <div class="button-row"><button class="secondary-btn" id="sendspin-pair">Show pairing token</button><button class="secondary-btn" id="sendspin-unpair">Forget paired servers</button></div>
    <label class="sound-row${s.unpaired_access?' on':''}"><input type="checkbox" id="sendspin-unpaired"${s.unpaired_access?' checked':''}> Play without pairing (off)</label>
    <p class="muted">When on, any Music Assistant server on your network can play to this speaker, including ones that have not paired. Paired servers work either way.</p>
    <div id="sendspin-token" hidden></div>`;
  $('#sendspin-pair').onclick=showSendspinToken;
  $('#sendspin-unpair').onclick=forgetSendspinServers;
  $('#sendspin-unpaired').onchange=setSendspinUnpaired;
}
/* Owner's play-without-pairing switch. Turning it on is confirmed first; the
   box is put back if the change is refused. */
async function setSendspinUnpaired(e){
  const box=e.target,enabled=box.checked;
  if(enabled&&!confirm('Let Music Assistant servers play without pairing?\n\nAny server on your network can then stream audio to this speaker until you turn this off. Paired servers are not affected.')){box.checked=false;return;}
  try{await api('/sendspin/unpaired-access',{method:'PUT',body:JSON.stringify({enabled})});}
  catch(err){box.checked=!enabled;toast(err.message,true);return;}
  toast(enabled?'Play without pairing is on':'Play without pairing is off');
  await sendspinDetail();
}
/* Clears every pairing and issues a new token; servers must pair again. */
async function forgetSendspinServers(){
  if(!confirm('Forget every Music Assistant server paired with this speaker?\n\nThe speaker gets a new pairing token, and each server has to pair again with it.'))return;
  try{await api('/sendspin/unpair',{method:'POST',body:'{}'});}
  catch(e){toast(e.message,true);return;}
  toast('Paired servers forgotten. Pair again with the new token.');
  await sendspinDetail();
}
async function showSendspinToken(){
  let token;
  try{token=(await api('/sendspin/pairing',{method:'POST',body:'{}'})).pairing_token;}
  catch(e){toast(e.message,true);return;}
  const box=$('#sendspin-token');
  if(!box)return;
  box.hidden=false;
  box.innerHTML=`<label class="field"><span>Pairing token. Anyone with it can pair a server with this speaker, so keep it private.</span><input id="sendspin-token-value" readonly autocomplete="off" spellcheck="false" value="${esc(token)}"></label>
    <div class="button-row"><button class="secondary-btn" id="sendspin-token-copy">Copy</button><button class="secondary-btn" id="sendspin-token-hide">Hide</button></div>`;
  $('#sendspin-token-copy').onclick=async()=>{try{await copyTextCompat(token);toast('Pairing token copied');}catch(e){toast(e.message,true);}};
  $('#sendspin-token-hide').onclick=()=>{box.innerHTML='';box.hidden=true;token='';};
}
