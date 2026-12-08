/* Household settings as Home Assistant entities (keys 200-241, 256-258 for wake-up alarms, and 140 for auto ring brightness).
 *
 * ha-libreecho keeps one household value per setting and pushes it to every
 * Echo that follows it (its Settings tab). These are the settings that only the
 * web UI could change before: each one is a config-category switch, number or
 * select here, read back from where the device really keeps it (the web
 * configuration, audiod, ledd, waked, timerd or dnd.json) and written through
 * the same daemon command or file the web API uses, so the web UI and Home
 * Assistant always show the same value. A change from either side is
 * published to Home Assistant, which is how the integration sees a setting
 * changed on the Echo itself.
 *
 * Each object id is its name in lower case with anything else turned into "_", the rule
 * ha-libreecho uses to find an Echo's entities. Select options are the human labels Home Assistant shows; hs_opts holds the
 * stored values in the same order. Numbers carry `scale` steps per unit (the
 * equaliser bands are stored in half-dB steps). Keys 201 (wake phrase: Home
 * Assistant's own wake word select covers it), 235 and 236 (updates) are not
 * used. */
#include "../owner_eq.h"
#include "auto_restart.h"
/* Restart for updates defaults (Austin, 2026-12-07): on, during Do not disturb, after 30 idle minutes. */
#define AUTO_RESTART_DEFAULT_ON 1
#define AUTO_RESTART_DEFAULT_WINDOW LE_AUTO_RESTART_DND
#define AUTO_RESTART_DEFAULT_IDLE 30
#define HS_JOB 30          /* a daemon write; target = index << 16 | value */
#define HS_SUNRISE_JOB 31  /* timerd sunrise_get */
enum {HS_SWITCH,HS_NUMBER,HS_SELECT};
enum {HS_CFG_BOOL,HS_CFG_INT,HS_CFG_STR,HS_AUDIO,HS_LED,HS_WAKE,HS_DND,HS_TIMER,HS_EQ_PRESET,HS_EQ_BAND,HS_BOOST};
struct hs_def {unsigned key;const char *id,*label,*icon;unsigned char type,src;const char *field;int lo,hi,def;unsigned char scale;const char *unit;const char *const *opts,*const *labels;unsigned nopts;unsigned char reload;};
static const char *const hs_idle_opts[]={"off","indicator","always"},*const hs_idle_labels[]={"Off","Indicator","Always on"};
static const char *const hs_off_opts[]={"0","5","10","30","60"},*const hs_off_labels[]={"Never","5 minutes","10 minutes","30 minutes","1 hour"};
static const char *const hs_style_opts[]={"glow","bloom","drift"},*const hs_style_labels[]={"Glow","Bloom","Drift"};
static const char *const hs_music_opts[]={"lively","tide","breathe","drift","bands"},*const hs_music_labels[]={"Lively","Tide","Breathe","Drift","Bands"};
static const char *const hs_action_opts[]={"sound","listen","playpause","next","previous","disabled","same"};
static const char *const hs_action_labels[]={"Play a sound","Start listening","Play or pause","Next track","Previous track","Do nothing","Same as a press"};
static const char *const hs_eq_opts[]={"flat","bass_boost","treble_boost","vocal","loudness","late_night","warm","custom"};
static const char *const hs_eq_labels[]={"Flat","Bass boost","Treble boost","Vocal","Loudness","Late night","Warm","Custom"};
/* Same order as enum le_auto_restart_window. */
static const char *const hs_restart_opts[]={"idle","dnd"},*const hs_restart_labels[]={"When idle","During Do not disturb"};
static const char *const hs_boost_opts[]={"0","3","6"},*const hs_boost_labels[]={"Off","+3 dB","+6 dB"};
#define HS_OPTS(o,l) o,l,NELEM(o)
static const struct hs_def hs_defs[]={
 {200,"stop_word_sensitivity","Stop word sensitivity","mdi:hand-back-left",HS_NUMBER,HS_WAKE,"stop_sensitivity",0,100,50,1,"",NULL,NULL,0,0},
 {202,"noise_suppression","Noise suppression","mdi:waveform",HS_SWITCH,HS_CFG_BOOL,"voice_noise_suppression",0,1,0,1,"",NULL,NULL,0,0},
 {203,"whisper_volume","Whisper volume","mdi:volume-low",HS_NUMBER,HS_CFG_INT,"voice_whisper_volume",10,100,25,1,"%",NULL,NULL,0,0},
 {204,"follow-up_listen_time","Follow-up listen time","mdi:timer-sand",HS_NUMBER,HS_CFG_INT,"voice_followup_seconds",2,15,6,1,"s",NULL,NULL,0,0},
 {205,"listen_tone","Listen tone","mdi:bell-ring-outline",HS_SWITCH,HS_CFG_BOOL,"voice_sound_listen",0,1,1,1,"",NULL,NULL,0,0},
 {206,"follow-up_tone","Follow-up tone","mdi:bell-ring-outline",HS_SWITCH,HS_CFG_BOOL,"voice_sound_followup",0,1,1,1,"",NULL,NULL,0,0},
 {207,"end_tone","End tone","mdi:bell-ring-outline",HS_SWITCH,HS_CFG_BOOL,"voice_sound_end",0,1,0,1,"",NULL,NULL,0,0},
 {208,"error_tone","Error tone","mdi:bell-alert-outline",HS_SWITCH,HS_CFG_BOOL,"voice_sound_error",0,1,1,1,"",NULL,NULL,0,0},
 {209,"button_tones","Button tones","mdi:gesture-tap-button",HS_SWITCH,HS_CFG_BOOL,"button_tones",0,1,1,1,"",NULL,NULL,0,0},
 {210,"ducking_level","Ducking level","mdi:volume-minus",HS_NUMBER,HS_AUDIO,"duck_percent",0,100,25,1,"%",NULL,NULL,0,0},
 {211,"volume_leveling","Volume leveling","mdi:tune-vertical-variant",HS_SWITCH,HS_AUDIO,"volume_leveling",0,1,0,1,"",NULL,NULL,0,0},
 {212,"equalizer","Equalizer","mdi:equalizer",HS_SELECT,HS_EQ_PRESET,"preset",0,0,0,1,"",HS_OPTS(hs_eq_opts,hs_eq_labels),0},
 {213,"equalizer_bass","Equalizer bass","mdi:equalizer",HS_NUMBER,HS_EQ_BAND,"bass",-LE_EQ_LIMIT_HALVES,LE_EQ_LIMIT_HALVES,0,2,"dB",NULL,NULL,0,0},
 {214,"equalizer_low_mid","Equalizer low mid","mdi:equalizer",HS_NUMBER,HS_EQ_BAND,"low_mid",-LE_EQ_LIMIT_HALVES,LE_EQ_LIMIT_HALVES,0,2,"dB",NULL,NULL,0,0},
 {215,"equalizer_high_mid","Equalizer high mid","mdi:equalizer",HS_NUMBER,HS_EQ_BAND,"high_mid",-LE_EQ_LIMIT_HALVES,LE_EQ_LIMIT_HALVES,0,2,"dB",NULL,NULL,0,0},
 {216,"equalizer_treble","Equalizer treble","mdi:equalizer",HS_NUMBER,HS_EQ_BAND,"treble",-LE_EQ_LIMIT_HALVES,LE_EQ_LIMIT_HALVES,0,2,"dB",NULL,NULL,0,0},
 {217,"speaker_boost","Speaker boost","mdi:volume-plus",HS_SELECT,HS_BOOST,"boost_db",0,0,0,1,"",HS_OPTS(hs_boost_opts,hs_boost_labels),0},
 {218,"idle_light","Idle light","mdi:led-on",HS_SELECT,HS_LED,"idle_mode",0,0,1,1,"",HS_OPTS(hs_idle_opts,hs_idle_labels),0},
 {219,"idle_light_auto-off","Idle light auto-off","mdi:timer-off-outline",HS_SELECT,HS_LED,"idle_auto_off",0,0,0,1,"",HS_OPTS(hs_off_opts,hs_off_labels),0},
 {220,"music_visualizer","Music visualizer","mdi:music-note",HS_SWITCH,HS_LED,"visualizer_enabled",0,1,1,1,"",NULL,NULL,0,0},
 {221,"speech-reactive_ring","Speech-reactive ring","mdi:account-voice",HS_SWITCH,HS_LED,"speech_reactive",0,1,1,1,"",NULL,NULL,0,0},
 {222,"speech_style","Speech style","mdi:palette",HS_SELECT,HS_LED,"speech_style",0,0,0,1,"",HS_OPTS(hs_style_opts,hs_style_labels),0},
 {223,"ring_points_at_talker","Ring points at talker","mdi:compass-outline",HS_SWITCH,HS_LED,"ring_aim",0,1,1,1,"",NULL,NULL,0,0},
 /* Key 140 (the Do not disturb / ring brightness range): the ring follows the room light. Off by default. */
 {140,"auto_ring_brightness","Auto ring brightness","mdi:brightness-auto",HS_SWITCH,HS_LED,"auto_brightness",0,1,0,1,"",NULL,NULL,0,0},
 {224,"do_not_disturb_indicator","Do not disturb indicator","mdi:circle-small",HS_SWITCH,HS_DND,"indicator",0,1,1,1,"",NULL,NULL,0,0},
 {225,"announcements_during_do_not_disturb","Announcements during Do not disturb","mdi:bullhorn-outline",HS_SWITCH,HS_DND,"announcements",0,1,0,1,"",NULL,NULL,0,0},
 {226,"action_button_press","Action button press","mdi:gesture-tap",HS_SELECT,HS_CFG_STR,"button_action",0,0,0,1,"",hs_action_opts,hs_action_labels,6,0},
 {227,"action_button_long_press","Action button long press","mdi:gesture-tap-hold",HS_SELECT,HS_CFG_STR,"button_action_long",0,0,6,1,"",hs_action_opts,hs_action_labels,7,0},
 {228,"knock_commands","Knock commands","mdi:gesture-double-tap",HS_SWITCH,HS_CFG_BOOL,"knock_commands",0,1,0,1,"",NULL,NULL,0,1},
 {229,"sound_events","Sound events","mdi:waveform",HS_SWITCH,HS_CFG_BOOL,"sound_events",0,1,0,1,"",NULL,NULL,0,1},
 {230,"voice_heard_sensor","Voice heard sensor","mdi:account-voice",HS_SWITCH,HS_CFG_BOOL,"esphome_voice_heard_sensor",0,1,0,1,"",NULL,NULL,0,1},
 {231,"room_level_sensor","Room level sensor","mdi:ear-hearing",HS_SWITCH,HS_CFG_BOOL,"esphome_room_level_sensor",0,1,0,1,"",NULL,NULL,0,1},
 {232,"sound_activity_sensor","Sound activity sensor","mdi:bed-clock",HS_SWITCH,HS_CFG_BOOL,"esphome_sound_activity_sensor",0,1,0,1,"",NULL,NULL,0,1},
 {233,"speech_text_sensors","Speech text sensors","mdi:message-text-outline",HS_SWITCH,HS_CFG_BOOL,"esphome_speech_text_sensors",0,1,0,1,"",NULL,NULL,0,1},
 {234,"bluetooth_proxy","Bluetooth proxy","mdi:bluetooth",HS_SWITCH,HS_CFG_BOOL,"esphome_bluetooth_proxy",0,1,0,1,"",NULL,NULL,0,1},
 {237,"sunrise_alarm_lead","Sunrise alarm lead","mdi:weather-sunset-up",HS_NUMBER,HS_TIMER,"lead_minutes",0,30,15,1,"min",NULL,NULL,0,0},
 /* Wake-up alarms (timerd_alarm.inc): volume 0 keeps the volume as it is. */
 {256,"alarm_volume","Alarm volume","mdi:volume-high",HS_NUMBER,HS_TIMER,"volume",0,100,50,1,"%",NULL,NULL,0,0},
 {257,"alarm_volume_ramp","Alarm volume ramp","mdi:trending-up",HS_NUMBER,HS_TIMER,"ramp_seconds",0,300,60,1,"s",NULL,NULL,0,0},
 {258,"snooze_length","Snooze length","mdi:alarm-snooze",HS_NUMBER,HS_TIMER,"snooze_minutes",1,30,9,1,"min",NULL,NULL,0,0},
 /* Restart to finish an installed update (auto_restart.h, esphomed_auto_restart.inc). */
 {238,"auto_restart_for_updates","Auto restart for updates","mdi:restart",HS_SWITCH,HS_CFG_BOOL,"auto_restart_updates",0,1,AUTO_RESTART_DEFAULT_ON,1,"",NULL,NULL,0,0},
 {239,"auto_restart_when","Auto restart when","mdi:restart-alert",HS_SELECT,HS_CFG_STR,"auto_restart_window",0,0,AUTO_RESTART_DEFAULT_WINDOW,1,"",HS_OPTS(hs_restart_opts,hs_restart_labels),0},
 {240,"auto_restart_idle_time","Auto restart idle time","mdi:timer-sand-complete",HS_NUMBER,HS_CFG_INT,"auto_restart_idle_minutes",LE_AUTO_RESTART_IDLE_MIN,LE_AUTO_RESTART_IDLE_MAX,AUTO_RESTART_DEFAULT_IDLE,1,"min",NULL,NULL,0,0},
 {241,"music_style","Music style","mdi:music-circle-outline",HS_SELECT,HS_LED,"music_style",0,0,0,1,"",HS_OPTS(hs_music_opts,hs_music_labels),0}};
#define HS_COUNT NELEM(hs_defs)
static struct {int known[HS_COUNT],value[HS_COUNT],sent_known[HS_COUNT],sent_value[HS_COUNT],sent_any;} H;
static void voice_sounds_poll(void);
static int hs_index(unsigned key){for(unsigned i=0;i<HS_COUNT;i++)if(hs_defs[i].key==key)return (int)i;return -1;}
static int hs_option(unsigned i,const char *stored){for(unsigned k=0;k<hs_defs[i].nopts;k++)if(!strcmp(stored,hs_defs[i].opts[k]))return (int)k;return -1;}
static void hs_set(unsigned i,int v){H.known[i]=1;H.value[i]=v;}
static void hs_state(struct client *c,unsigned i){const struct hs_def *d=&hs_defs[i];unsigned char b[96];struct ep_writer w={b,sizeof b,0,0};int known=H.known[i];
 ep_fixed32(&w,1,d->key);
 if(d->type==HS_SWITCH){ep_uint(&w,2,known&&H.value[i]?1:0);(void)send_writer(c,26,&w);return;}
 if(d->type==HS_NUMBER){if(known)put_float(&w,2,(float)H.value[i]/(float)d->scale);else ep_uint(&w,3,1);(void)send_writer(c,50,&w);return;}
 if(known&&H.value[i]>=0&&(unsigned)H.value[i]<d->nopts)ep_string(&w,2,d->labels[H.value[i]]);else{ep_string(&w,2,"");ep_uint(&w,3,1);}(void)send_writer(c,53,&w);}
static void hs_states(struct client *c){for(unsigned i=0;i<HS_COUNT;i++)hs_state(c,i);}
/* Publish only what changed (or was never sent), so the status polls stay quiet. */
static void hs_sync(void){for(unsigned i=0;i<HS_COUNT;i++){if(H.sent_any&&H.known[i]==H.sent_known[i]&&(!H.known[i]||H.value[i]==H.sent_value[i]))continue;
  H.sent_known[i]=H.known[i];H.sent_value[i]=H.value[i];for(unsigned k=0;k<CLIENTS;k++)if(S.clients[k].fd>=0&&S.clients[k].states)hs_state(&S.clients[k],i);}H.sent_any=1;}
/* Republish one entity as it stands: a refused or failed write puts Home Assistant's control back. */
static void hs_resend(unsigned i){for(unsigned k=0;k<CLIENTS;k++)if(S.clients[k].fd>=0&&S.clients[k].states)hs_state(&S.clients[k],i);}
static void hs_list(struct client *c){unsigned char b[512];for(unsigned i=0;i<HS_COUNT;i++){const struct hs_def *d=&hs_defs[i];struct ep_writer w={b,sizeof b,0,0};
 ep_string(&w,1,d->id);ep_fixed32(&w,2,d->key);ep_string(&w,3,d->label);ep_string(&w,5,d->icon);
 if(d->type==HS_SWITCH){ep_uint(&w,8,1);(void)send_writer(c,17,&w);continue;}
 if(d->type==HS_NUMBER){put_float(&w,6,(float)d->lo/(float)d->scale);put_float(&w,7,(float)d->hi/(float)d->scale);put_float(&w,8,1.0f/(float)d->scale);ep_uint(&w,10,1);if(d->unit[0])ep_string(&w,11,d->unit);ep_uint(&w,12,d->scale>1?1:2);(void)send_writer(c,49,&w);continue;}
 for(unsigned k=0;k<d->nopts;k++)ep_string(&w,6,d->labels[k]);ep_uint(&w,8,1);(void)send_writer(c,52,&w);}}
/* ---- Reading: each source fills its own settings; an absent field is the owner's default. ---- */
static void hs_from_config(const char *b,size_t n){for(unsigned i=0;i<HS_COUNT;i++){const struct hs_def *d=&hs_defs[i];int v=d->def,x;char s[32];
 if(d->src==HS_CFG_BOOL){if(json_get_top_level_bool(b,n,d->field,&x)==1)v=!!x;}
 else if(d->src==HS_CFG_INT){if(json_get_int(b,d->field,&x)>0&&x>=d->lo&&x<=d->hi)v=x;}
 else if(d->src==HS_CFG_STR){if(json_get_string_top_level(b,d->field,s,sizeof s)==1&&(x=hs_option(i,s))>=0&&(unsigned)x<d->nopts)v=x;}
 else continue;hs_set(i,v);}}
static void hs_config_poll(void){char b[16384];int n=config_read(S.config_path,b,sizeof b);if(n>0&&json_valid_object(b,(size_t)n))hs_from_config(b,(size_t)n);}
static void hs_from_dnd(void){const struct le_dnd *d=le_dnd_follow(NULL,NULL);for(unsigned i=0;i<HS_COUNT;i++)if(hs_defs[i].src==HS_DND)hs_set(i,!strcmp(hs_defs[i].field,"indicator")?!!d->indicator:!!d->announcements);}
/* Copies the flat object that is the value of "key" (no nested objects) into out; 0 when found. */
static int hs_object(const char *rx,const char *key,char *out,size_t size){char needle[40];const char *p,*end;snprintf(needle,sizeof needle,"\"%s\"",key);
 if(!(p=strstr(rx,needle)))return -1;p+=strlen(needle);while(*p==' ')p++;if(*p++!=':')return -1;while(*p==' ')p++;if(*p!='{'||!(end=strchr(p,'}'))||(size_t)(end-p)+2>size)return -1;
 memcpy(out,p,(size_t)(end-p)+1);out[end-p+1]=0;return 0;}
/* audiod status: duck_percent, volume_leveling, eq {preset,bass,...} and boost_db. */
static void hs_audio_status(const char *rx){int x;
 for(unsigned i=0;i<HS_COUNT;i++){const struct hs_def *d=&hs_defs[i];
  if(d->src==HS_AUDIO){if(!strcmp(d->field,"volume_leveling"))hs_set(i,json_get_bool(rx,d->field,&x)>0?!!x:d->def);else hs_set(i,json_get_int(rx,d->field,&x)>0&&x>=d->lo&&x<=d->hi?x:d->def);}
  else if(d->src==HS_BOOST){char s[4];snprintf(s,sizeof s,"%d",json_get_int(rx,"boost_db",&x)>0&&le_boost_valid(x)?x:0);x=hs_option(i,s);hs_set(i,x<0?0:x);}}
 {char eq[256];int halves[LE_EQ_BANDS],ok=1;char preset[LE_EQ_PRESET_MAX]="flat";memset(halves,0,sizeof halves);
  if(!hs_object(rx,"eq",eq,sizeof eq)){for(int b=0;b<LE_EQ_BANDS;b++)if(le_eq_find_number(eq,strlen(eq),le_eq_band_name(b),&halves[b])!=1)ok=0;if(json_get_string(eq,"preset",preset,sizeof preset)<=0)snprintf(preset,sizeof preset,"custom");}
  if(ok){const char *canonical=le_eq_canonical_preset(preset,halves);if(!canonical)canonical="custom";
  for(unsigned i=0;i<HS_COUNT;i++){const struct hs_def *d=&hs_defs[i];if(d->src==HS_EQ_PRESET){x=hs_option(i,canonical);hs_set(i,x<0?7:x);}
   else if(d->src==HS_EQ_BAND)for(int b=0;b<LE_EQ_BANDS;b++)if(!strcmp(d->field,le_eq_band_name(b)))hs_set(i,halves[b]);}}}
 hs_sync();}
/* ledd status: visualizer_enabled, speech_reactive, speech_style, music_style, ring_aim, auto_brightness, idle_mode, idle_auto_off.minutes. */
static void hs_led_status(const char *rx){int x;char s[16];
 for(unsigned i=0;i<HS_COUNT;i++){const struct hs_def *d=&hs_defs[i];if(d->src!=HS_LED)continue;
  if(d->type==HS_SWITCH)hs_set(i,json_get_bool(rx,d->field,&x)>0?!!x:d->def);
  else if(!strcmp(d->field,"idle_auto_off")){char o[96];x=0;if(!hs_object(rx,"idle_auto_off",o,sizeof o))(void)json_get_int(o,"minutes",&x);snprintf(s,sizeof s,"%d",x);x=hs_option(i,s);hs_set(i,x<0?d->def:x);}
  else{x=json_get_string(rx,d->field,s,sizeof s)>0?hs_option(i,s):-1;hs_set(i,x<0?d->def:x);}}
 hs_sync();}
static void hs_wake_status(const char *rx){int x;for(unsigned i=0;i<HS_COUNT;i++)if(hs_defs[i].src==HS_WAKE&&json_get_int(rx,hs_defs[i].field,&x)>0&&x>=hs_defs[i].lo&&x<=hs_defs[i].hi)hs_set(i,x);hs_sync();}
static void hs_timer_status(const char *rx){long long v;for(unsigned i=0;i<HS_COUNT;i++)if(hs_defs[i].src==HS_TIMER&&json_get_int64(rx,hs_defs[i].field,&v)>0&&v>=hs_defs[i].lo&&v<=hs_defs[i].hi)hs_set(i,(int)v);hs_sync();}
/* Every settings poll: the web configuration, dnd.json and timerd (audiod, ledd and waked answer their own status polls). */
static void hs_poll(void){hs_config_poll();hs_from_dnd();hs_sync();}
/* timerd's sunrise lead changes rarely: asked every 30 s, and only while most job slots are free, so the poll
 * never takes the slot a Home Assistant command needs (a command that finds none fails). */
#define HS_SUNRISE_POLL_MS 30000U
static uint64_t hs_sunrise_due;
static void hs_sunrise_tick(void){unsigned free=0;if(S.now<hs_sunrise_due)return;for(unsigned i=0;i<JOBS;i++)if(S.jobs[i].fd<0&&!S.jobs[i].stage)free++;
 if(free<JOBS/2){hs_sunrise_due=S.now+500;return;}hs_sunrise_due=S.now+HS_SUNRISE_POLL_MS;(void)job(S.timer_path,"sunrise_get","{}",HS_SUNRISE_JOB,0);}
/* A daemon's answer to a write: on success the value stands until its next status says otherwise. */
static void hs_job_done(const struct io *j,int ok){unsigned i=(unsigned)j->target>>16;int v=(int)(short)(j->target&0xffff);if(i>=HS_COUNT)return;if(ok&&hs_defs[i].src!=HS_EQ_PRESET&&hs_defs[i].src!=HS_EQ_BAND)hs_set(i,v);if(!ok)hs_resend(i);hs_sync();}
static int hs_send(const char *path,const char *cmd,const char *args,unsigned i,int v){return job(path,cmd,args,HS_JOB,(int)((i<<16)|((unsigned)v&0xffffU)));}
/* ---- Writing ---- */
static int hs_eq_write(unsigned i,int v){int halves[LE_EQ_BANDS];char args[160];const char *preset;
 for(int b=0;b<LE_EQ_BANDS;b++){int k=-1;for(unsigned m=0;m<HS_COUNT;m++)if(hs_defs[m].src==HS_EQ_BAND&&!strcmp(hs_defs[m].field,le_eq_band_name(b)))k=(int)m;halves[b]=k>=0&&H.known[k]?H.value[k]:0;}
 if(hs_defs[i].src==HS_EQ_PRESET){if(!strcmp(hs_eq_opts[v],"custom"))return 1;if(!le_eq_preset(v,halves))return -1;preset=hs_eq_opts[v];}
 else{for(int b=0;b<LE_EQ_BANDS;b++)if(!strcmp(hs_defs[i].field,le_eq_band_name(b)))halves[b]=v;if(!le_eq_valid_halves(halves))return -1;preset=le_eq_canonical_preset("custom",halves);}
 if(le_eq_json(args,sizeof args,preset,halves)<0)return -1;return hs_send(S.audio_path,"set_tone",args,i,v);}
static int hs_apply(unsigned i,int v){const struct hs_def *d=&hs_defs[i];char args[128];
 switch(d->src){
 case HS_CFG_BOOL:if(config_set_bool(d->field,v))return -1;hs_set(i,v);
  if(!strcmp(d->field,"voice_noise_suppression")){int was=S.noise_suppression;S.noise_suppression=v;if(v&&!was)le_voice_ns_reset(&S.ns);}
  if(!strncmp(d->field,"voice_sound_",12))voice_sounds_poll();
  if(d->reload)reload_config=1;return 0;
 case HS_CFG_INT:if(config_set_int(d->field,v))return -1;hs_set(i,v);if(!strncmp(d->field,"voice_",6))voice_sounds_poll();return 0;
 case HS_CFG_STR:if(config_set_string(d->field,d->opts[v]))return -1;hs_set(i,v);return 0;
 case HS_DND:{struct le_dnd dn;(void)le_dnd_load(NULL,&dn);if(!strcmp(d->field,"indicator"))dn.indicator=v;else dn.announcements=v;if(dnd_write(&dn))return -1;hs_set(i,v);return 0;}
 case HS_AUDIO:if(!strcmp(d->field,"volume_leveling"))snprintf(args,sizeof args,"{\"enabled\":%s}",v?"true":"false");else snprintf(args,sizeof args,"{\"percent\":%d}",v);
  return hs_send(S.audio_path,!strcmp(d->field,"volume_leveling")?"set_volume_leveling":"set_duck_percent",args,i,v);
 case HS_BOOST:snprintf(args,sizeof args,"{\"boost_db\":%s}",d->opts[v]);return hs_send(S.audio_path,"set_boost",args,i,v);
 case HS_EQ_PRESET:case HS_EQ_BAND:return hs_eq_write(i,v);
 case HS_WAKE:snprintf(args,sizeof args,"{\"sensitivity\":%d}",v);return hs_send(S.wake_path,"set_stop_sensitivity",args,i,v);
 case HS_TIMER:snprintf(args,sizeof args,"{\"%s\":%d}",d->field,v);return hs_send(S.timer_path,strcmp(d->field,"lead_minutes")?"alarm_settings_set":"sunrise_set",args,i,v);
 case HS_LED:
  if(!strcmp(d->field,"idle_mode")||!strcmp(d->field,"idle_auto_off")){int m=hs_index(218),o=hs_index(219);
   int mode=!strcmp(d->field,"idle_mode")?v:(H.known[m]?H.value[m]:hs_defs[m].def),off=!strcmp(d->field,"idle_auto_off")?v:(H.known[o]?H.value[o]:-1);
   if(off>=0)snprintf(args,sizeof args,"{\"mode\":\"%s\",\"auto_off_minutes\":%s}",hs_idle_opts[mode],hs_off_opts[off]);else snprintf(args,sizeof args,"{\"mode\":\"%s\"}",hs_idle_opts[mode]);
   return hs_send(S.led_path,"set_idle_mode",args,i,v);}
  if(!strcmp(d->field,"speech_style")||!strcmp(d->field,"music_style")){snprintf(args,sizeof args,"{\"style\":\"%s\"}",d->opts[v]);return hs_send(S.led_path,d->field[0]=='m'?"set_music_style":"set_speech_style",args,i,v);}
  snprintf(args,sizeof args,"{\"enabled\":%s}",v?"true":"false");
  return hs_send(S.led_path,!strcmp(d->field,"visualizer_enabled")?"set_visualizer_enabled":!strcmp(d->field,"speech_reactive")?"set_speech_reactive":!strcmp(d->field,"auto_brightness")?"set_auto_brightness":"set_ring_aim",args,i,v);}
 return -1;}
/* SwitchCommandRequest (33), NumberCommandRequest (51) or SelectCommandRequest (54) for a household setting.
 * Returns 1 when the key is not one of these, so the caller tries its other entities. A malformed message is
 * -1 (the connection drops, as for every entity); a value the device refuses, or a write that cannot be queued,
 * is answered with the state as it stands, so Home Assistant's control snaps back instead. */
static int hs_command(unsigned type,const void *p,size_t n){int i=hs_index((unsigned)ep_get_uint(p,n,1,0)),v;if(i<0)return 1;const struct hs_def *d=&hs_defs[i];
 if(type==33){if(d->type!=HS_SWITCH)return -1;v=!!ep_get_uint(p,n,2,0);}
 else if(type==51){uint32_t bits=(uint32_t)ep_get_uint(p,n,2,0);float f;memcpy(&f,&bits,4);if(d->type!=HS_NUMBER||!isfinite(f))return -1;f*=(float)d->scale;
  if(f!=truncf(f)||f<(float)d->lo||f>(float)d->hi||(d->src==HS_TIMER&&!strcmp(d->field,"lead_minutes")&&f>0&&f<5)){hs_resend((unsigned)i);return 0;}v=(int)f;}
 else if(type==54){char label[48];if(d->type!=HS_SELECT||ep_get_text(p,n,2,label,sizeof label))return -1;v=-1;for(unsigned k=0;k<d->nopts;k++)if(!strcmp(label,d->labels[k]))v=(int)k;if(v<0){hs_resend((unsigned)i);return 0;}}
 else return 1;
 if(hs_apply((unsigned)i,v)<0){fprintf(stderr,"esphomed: %s could not be changed\n",d->id);hs_resend((unsigned)i);return 0;}
 hs_sync();return 0;}
