/* Wake-up alarms as Home Assistant entities (keys 250-259).
 *
 * timerd owns the alarms and writes /run/libreecho/alarms.json (timerd_alarm.inc) whenever they or their
 * events change; this reads that file on the status poll, so no job slot is spent on it, and publishes:
 *   250 "Next alarm" text sensor, device class timestamp (ISO 8601 UTC; unknown when none is set)
 *   251 "Alarm" event: ringing, snoozed, stopped, missed
 *   252 "Snooze alarm" button
 *   255 "Alarms" text sensor (diagnostic): every alarm as id:HHMM:days:sound:state:tag, ";" between
 *       alarms, days a two-digit hex mask (bit 0 Sunday, 00 once), sound a/b/m (auto, beep, music),
 *       state p/r/z (pending, ringing, snoozed). Cut at an alarm boundary to fit 255 bytes.
 * and the actions
 *   253 set_alarm(epoch, hour, minute, days, sound, tag, label): epoch > 0 rings once at that instant;
 *       else hour:minute, on days (mask) or once at the next such time when days is 0.
 *   254 cancel_alarm(id)
 *   259 alarm_music(playing): Home Assistant started (or could not start) Music Assistant for the
 *       music alarm ringing here.
 * Keys 256-258 (alarm volume, ramp, snooze) are household settings in esphomed_household.inc.
 * ha-libreecho keeps the rest of each alarm (owner, music, lights) under the alarm's tag. */
#define ALARM_NEXT_KEY 250U
#define ALARM_EVENT_KEY 251U
#define ALARM_SNOOZE_KEY 252U
#define ALARM_SET_KEY 253U
#define ALARM_CANCEL_KEY 254U
#define ALARM_LIST_KEY 255U
#define ALARM_MUSIC_KEY 259U
#define ALARM_TEXT_MAX 255U
static const char *const alarm_events[]={"ringing","snoozed","stopped","missed"};
static struct {char next[32],list[ALARM_TEXT_MAX+1];int known;unsigned seq;struct timespec mtime;off_t size;} A;
static const char *alarm_status_path(void){const char *p=getenv("LIBREECHO_ALARMS_STATUS");return p&&p[0]?p:"/run/libreecho/alarms.json";}
static void alarm_text_state(struct client *c,unsigned key,const char *v){unsigned char b[ALARM_TEXT_MAX+32];struct ep_writer w={b,sizeof b,0,0};
 ep_fixed32(&w,1,key);ep_string(&w,2,v);if(!v[0])ep_uint(&w,3,1);(void)send_writer(c,TEXT_STATE_TYPE,&w);}
static void alarm_states(struct client *c){if(!A.known)return;alarm_text_state(c,ALARM_NEXT_KEY,A.next);alarm_text_state(c,ALARM_LIST_KEY,A.list);}
static void alarm_list_entities(struct client *c){unsigned char b[256];struct ep_writer w={b,sizeof b,0,0};
 ep_string(&w,1,"next_alarm");ep_fixed32(&w,2,ALARM_NEXT_KEY);ep_string(&w,3,"Next alarm");ep_string(&w,5,"mdi:alarm");ep_string(&w,8,"timestamp");(void)send_writer(c,TEXT_LIST_TYPE,&w);
 w.length=0;ep_string(&w,1,"alarm");ep_fixed32(&w,2,ALARM_EVENT_KEY);ep_string(&w,3,"Alarm");ep_string(&w,5,"mdi:alarm-bell");for(unsigned i=0;i<NELEM(alarm_events);i++)ep_string(&w,9,alarm_events[i]);(void)send_writer(c,EVENT_LIST_TYPE,&w);
 w.length=0;ep_string(&w,1,"snooze_alarm");ep_fixed32(&w,2,ALARM_SNOOZE_KEY);ep_string(&w,3,"Snooze alarm");ep_string(&w,5,"mdi:alarm-snooze");(void)send_writer(c,61,&w);
 w.length=0;ep_string(&w,1,"alarms");ep_fixed32(&w,2,ALARM_LIST_KEY);ep_string(&w,3,"Alarms");ep_string(&w,5,"mdi:alarm-multiple");ep_uint(&w,7,2);(void)send_writer(c,TEXT_LIST_TYPE,&w);}
/* The next flat {...} object of the array whose body starts at *p; 0 when there is none. */
static int alarm_next_object(const char **p,char *out,size_t size){const char *s=*p,*e;while(*s==' '||*s==',')s++;if(*s!='{')return 0;e=strchr(s,'}');if(!e||(size_t)(e-s)+2>size)return 0;
 memcpy(out,s,(size_t)(e-s)+1);out[e-s+1]=0;*p=e+1;return 1;}
static const char *alarm_array(const char *body,const char *key){char needle[24];const char *p;snprintf(needle,sizeof needle,"\"%s\"",key);p=strstr(body,needle);if(!p)return NULL;p+=strlen(needle);
 while(*p==' ')p++;if(*p++!=':')return NULL;while(*p==' ')p++;return *p=='['?p+1:NULL;}
static void alarm_parse(const char *body){char obj[512],next[32]="",list[ALARM_TEXT_MAX+1]="";long long due=0;const char *p;unsigned top=A.seq;
 if(json_get_int64(body,"next",&due)>0&&due>0){time_t t=(time_t)due;struct tm tm;if(gmtime_r(&t,&tm))strftime(next,sizeof next,"%Y-%m-%dT%H:%M:%S+00:00",&tm);}
 if((p=alarm_array(body,"events")))while(alarm_next_object(&p,obj,sizeof obj)){long long n=0;char type[16];if(json_get_int64(obj,"n",&n)<1||n<=0||json_get_string(obj,"type",type,sizeof type)<1)continue;
  if((unsigned)n>top)top=(unsigned)n;if(!A.known||(unsigned)n<=A.seq)continue;for(unsigned k=0;k<NELEM(alarm_events);k++)if(!strcmp(type,alarm_events[k]))event_send(ALARM_EVENT_KEY,alarm_events[k]);}
 A.seq=top;
 if((p=alarm_array(body,"alarms")))while(alarm_next_object(&p,obj,sizeof obj)){int id=0,h=-1,m=-1,days=0,snoozed=0;char sound[8]="auto",state[12]="pending",tag[32]="",item[64];size_t used=strlen(list);
  if(json_get_int(obj,"id",&id)<1||json_get_int(obj,"hour",&h)<1||json_get_int(obj,"minute",&m)<1)continue;(void)json_get_int(obj,"days",&days);(void)json_get_bool(obj,"snoozed",&snoozed);
  (void)json_get_string(obj,"sound",sound,sizeof sound);(void)json_get_string(obj,"state",state,sizeof state);(void)json_get_string(obj,"tag",tag,sizeof tag);
  snprintf(item,sizeof item,"%s%d:%02d%02d:%02x:%c:%c:%s",used?";":"",id,h<0?0:h,m<0?0:m,(unsigned)days&0x7fu,sound[0]=='m'?'m':sound[0]=='b'?'b':'a',state[0]=='r'?'r':snoozed?'z':'p',tag);
  if(used+strlen(item)>ALARM_TEXT_MAX)break;memcpy(list+used,item,strlen(item)+1);}
 if(A.known&&!strcmp(next,A.next)&&!strcmp(list,A.list))return;
 snprintf(A.next,sizeof A.next,"%s",next);snprintf(A.list,sizeof A.list,"%s",list);A.known=1;
 for(unsigned i=0;i<CLIENTS;i++)if(S.clients[i].fd>=0&&S.clients[i].states)alarm_states(&S.clients[i]);}
/* Status poll: re-read only when timerd replaced the file. The first read publishes the list but replays no
 * old event. */
static void alarm_poll(void){struct stat st;char body[4096];int fd;ssize_t n;
 if(stat(alarm_status_path(),&st)<0)return;if(A.known&&st.st_mtim.tv_sec==A.mtime.tv_sec&&st.st_mtim.tv_nsec==A.mtime.tv_nsec&&st.st_size==A.size)return;
 fd=open(alarm_status_path(),O_RDONLY|O_CLOEXEC|O_NOFOLLOW);if(fd<0)return;n=read(fd,body,sizeof body-1);close(fd);if(n<=0)return;body[n]=0;if(!json_valid_object(body,(size_t)n))return;
 A.mtime=st.st_mtim;A.size=st.st_size;alarm_parse(body);}
/* Optional text argument: empty is allowed (no tag, no label). */
static int alarm_svc_text(const struct svc_value *v,char *out,size_t cap){if(ep_get_text(v->data,v->length,4,out,cap)){if(cap)out[0]=0;return v->length?-1:0;}return 0;}
static int alarm_service(unsigned key,const struct svc_value *v,unsigned count){char args[512];
 if(key==ALARM_SET_KEY){int epoch,hour,minute,days;char sound[8],tag[32],label[64],el[400];
  if(count!=7||svc_int(&v[0],&epoch)||svc_int(&v[1],&hour)||svc_int(&v[2],&minute)||svc_int(&v[3],&days)||alarm_svc_text(&v[4],sound,sizeof sound)||alarm_svc_text(&v[5],tag,sizeof tag)||alarm_svc_text(&v[6],label,sizeof label))return -1;
  if(!sound[0])snprintf(sound,sizeof sound,"auto");if(strcmp(sound,"auto")&&strcmp(sound,"beep")&&strcmp(sound,"music"))return -1;
  if(!svc_plain_text(label)||days<0||days>0x7f||(epoch<=0&&(hour<0||hour>23||minute<0||minute>59)))return -1;
  for(const char *q=tag;*q;q++)if(!isalnum((unsigned char)*q)&&*q!='-'&&*q!='_')return -1;if(strlen(tag)>23)return -1;
  json_escape(el,sizeof el,label);
  if(epoch>0)snprintf(args,sizeof args,"{\"epoch\":%d,\"sound\":\"%s\",\"tag\":\"%s\",\"label\":\"%s\"}",epoch,sound,tag,el);
  else if(days)snprintf(args,sizeof args,"{\"hour\":%d,\"minute\":%d,\"days\":%d,\"sound\":\"%s\",\"tag\":\"%s\",\"label\":\"%s\"}",hour,minute,days,sound,tag,el);
  else snprintf(args,sizeof args,"{\"hour\":%d,\"minute\":%d,\"sound\":\"%s\",\"tag\":\"%s\",\"label\":\"%s\"}",hour,minute,sound,tag,el);
  return job(S.timer_path,days&&epoch<=0?"add_repeat":"add_alarm",args,0,0)?-1:0;}
 if(key==ALARM_CANCEL_KEY){int id;if(count!=1||svc_int(&v[0],&id)||id<=0)return -1;snprintf(args,sizeof args,"{\"id\":%d,\"kind\":\"alarm\"}",id);return job(S.timer_path,"cancel",args,0,0)?-1:0;}
 if(key==ALARM_MUSIC_KEY){if(count!=1)return -1;return job(S.timer_path,"alarm_music",svc_bool(&v[0])?"{\"playing\":true}":"{\"playing\":false}",0,0)?-1:0;}
 return 1;}
