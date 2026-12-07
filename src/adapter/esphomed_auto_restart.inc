/* Restart to finish an installed update (keys 238-240 in esphomed_household.inc,
 * logic in auto_restart.c).
 *
 * Every 5 s the settings, uptime, Do not disturb, the update records and what
 * the Echo is doing are handed to le_auto_restart_step(). An update waits for a
 * restart when the install state is reboot-pending and the pending record names
 * its slot (the rule update_identity.h applies for the web UI). Busy means: the
 * audio engine is not idle (music, a reply, an announcement or a ringing timer),
 * a voice turn or intercom call, a sleep timer, or an update being written.
 * timerd is asked ("next") every 30 s, but only while an update waits, so the
 * poll costs no job slot otherwise; an answer older than 90 s counts as unknown.
 *
 * Before restarting, the pending record's identity (transaction id, else
 * manifest hash, else version) is saved to /data/libreecho/config/auto-restart-update.
 * An update with that identity never gets a second automatic restart, so a
 * failed activation cannot loop. The reboot itself is the supervised request
 * networkd uses: "reboot" published atomically at /tmp/reboot.request
 * (LIBREECHO_REBOOT_REQUEST) for the init supervisor. */
#define AR_TIMER_JOB 32
/* Timings are in twelfths of a minute so tests can shorten the minute (LIBREECHO_AUTO_RESTART_MINUTE_MS). */
#define AR_TICK_MS (AR.minute/12U)
#define AR_TIMER_POLL_MS (AR.minute/2U)
#define AR_TIMER_STALE_MS (AR.minute*3U/2U)
static struct {struct le_auto_restart s;uint64_t tick_due,timer_due,timer_at;int timer_block,timer_known,init,said_done;uint32_t minute;} AR;
static int ar_value(unsigned key){int i=hs_index(key);return i<0?0:H.known[i]?H.value[i]:hs_defs[i].def;}
static const char *ar_env(const char *name,const char *fallback){const char *p=getenv(name);return p&&p[0]?p:fallback;}
static long long ar_uptime(void){char b[64];double up;
 if(config_read(ar_env("LIBREECHO_UPTIME_PATH","/proc/uptime"),b,sizeof b)<1||sscanf(b,"%lf",&up)!=1||!(up>=0))return -1;return (long long)up;}
/* The audio engine's own state: anything but "idle" is busy; an unreadable status is busy too. */
static int ar_audio_busy(void){char b[768],st[24];int n=config_read(S.media_status_path,b,sizeof b);
 if(n<=0||!json_valid_object(b,(size_t)n)||json_get_string(b,"state",st,sizeof st)<1)return 1;return strcmp(st,"idle")!=0||S.media_active;}
/* Whether an installed update waits for a restart; id gets the pending record's identity. Returns 1 while one is being written. */
static int ar_update(int *pending,char *id,size_t size){char st[32],slot[8];update_field("state","state",st,sizeof st);update_field("pending","slot",slot,sizeof slot);
 *pending=!strcmp(st,"reboot-pending")&&(!strcmp(slot,"a")||!strcmp(slot,"b"));id[0]=0;
 if(*pending){update_field("pending","transaction_id",id,size);if(!id[0])update_field("pending","manifest_sha256",id,size);if(!id[0])update_field("pending","version",id,size);if(!id[0])snprintf(id,size,"slot-%s",slot);}
 return (S.update_pid>0&&S.update_installing)||update_busy_state(st);}
static int ar_already(const char *id){char b[160];int n=config_read(ar_env("LIBREECHO_AUTO_RESTART_MARKER","/data/libreecho/config/auto-restart-update"),b,sizeof b);
 if(n<1)return 0;b[strcspn(b,"\r\n")]=0;return !strcmp(b,id);}
static int ar_remember(const char *id){const char *path=ar_env("LIBREECHO_AUTO_RESTART_MARKER","/data/libreecho/config/auto-restart-update");char tmp[256],line[160];int fd,n,ok;
 n=snprintf(line,sizeof line,"%s\n",id);if(n<0||(size_t)n>=sizeof line||snprintf(tmp,sizeof tmp,"%s.tmp",path)>=(int)sizeof tmp)return -1;
 fd=open(tmp,O_WRONLY|O_CREAT|O_TRUNC|O_CLOEXEC|O_NOFOLLOW,0600);if(fd<0)return -1;ok=write(fd,line,(size_t)n)==n&&!fsync(fd);if(close(fd))ok=0;
 if(!ok||rename(tmp,path)){unlink(tmp);return -1;}return 0;}
static void ar_timer_done(const struct io *j,int ok){int block;if(ok&&!le_auto_restart_timers_block(j->rx,&block)){AR.timer_block=block;AR.timer_known=1;AR.timer_at=S.now;}}
static int ar_request_reboot(void){const char *path=ar_env("LIBREECHO_REBOOT_REQUEST","/tmp/reboot.request");char tmp[256],b[16];static const char req[]="reboot\n";int fd,ok;
 if(snprintf(tmp,sizeof tmp,"%s.esphomed",path)>=(int)sizeof tmp)return -1;(void)unlink(tmp);
 fd=open(tmp,O_WRONLY|O_CREAT|O_EXCL|O_CLOEXEC|O_NOFOLLOW,0600);if(fd<0)return -1;
 ok=write(fd,req,sizeof req-1)==(ssize_t)(sizeof req-1)&&!fsync(fd);if(close(fd))ok=0;if(!ok){unlink(tmp);return -1;}
 if(link(tmp,path)){int e=errno;unlink(tmp);/* Someone already asked for the same reboot. */return e==EEXIST&&config_read(path,b,sizeof b)==(int)sizeof req-1&&!memcmp(b,req,sizeof req-1)?0:-1;}
 unlink(tmp);return 0;}
static void auto_restart_tick(void){struct le_auto_restart_config c;struct le_auto_restart_inputs in;char id[128];int writing;
 if(!AR.init){const char *m=getenv("LIBREECHO_AUTO_RESTART_MINUTE_MS");long v=m?strtol(m,NULL,10):0;AR.minute=v>=120&&v<=60000?(uint32_t)v:60000U;le_auto_restart_init(&AR.s,S.now);AR.init=1;}if(S.now<AR.tick_due)return;AR.tick_due=S.now+AR_TICK_MS;
 c.enabled=ar_value(238);c.window=ar_value(239);c.idle_minutes=ar_value(240);c.minute_ms=AR.minute;
 memset(&in,0,sizeof in);in.now_ms=S.now;in.uptime_s=ar_uptime();in.dnd_active=dnd_on();writing=ar_update(&in.update_pending,id,sizeof id);
 in.busy=writing||ar_audio_busy()||S.turn||S.ic_phase||S.sleep.state!=LE_SLEEP_IDLE;
 in.already_restarted=in.update_pending&&ar_already(id);
 if(in.update_pending&&in.already_restarted&&c.enabled&&!AR.said_done){AR.said_done=1;fprintf(stderr,"esphomed: update %s is still waiting after its automatic restart; restart it by hand\n",id);}
 if(AR.timer_known&&S.now-AR.timer_at>AR_TIMER_STALE_MS)AR.timer_known=0;
 if(le_auto_restart_due(&c,&in)&&!AR.s.requested&&S.now>=AR.timer_due){AR.timer_due=S.now+AR_TIMER_POLL_MS;(void)job(S.timer_path,"next","{}",AR_TIMER_JOB,0);}
 in.timers_known=AR.timer_known;in.timers_block=AR.timer_block;
 if(!le_auto_restart_step(&AR.s,&c,&in))return;
 fprintf(stderr,"esphomed: restarting to finish update %s (idle %d min%s)\n",id,c.idle_minutes,c.window==LE_AUTO_RESTART_DND?", Do not disturb":"");
 if(ar_remember(id)){fprintf(stderr,"esphomed: auto restart marker could not be saved (%s); not restarting\n",strerror(errno));return;}
 if(ar_request_reboot())fprintf(stderr,"esphomed: auto restart request could not be written: %s\n",strerror(errno));}
