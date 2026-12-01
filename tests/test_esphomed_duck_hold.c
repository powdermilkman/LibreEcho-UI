/* Voice-turn duck hold (#550).  esphomed keeps media ducked from wake to the
 * end of the reply by keeping duck.hold fresh beside the system bus; the
 * audio engine reads it.  These regressions pin that:
 *  - the hold is taken with or without a custom duck level (duck.volume):
 *    the level only says how far the engine ducks;
 *  - the hold starts with a local turn, is re-touched about once
 *    a second, lasts through playback and ends when playback stops, on
 *    turn_clear and on cancel;
 *  - a server-wake stream holds only once HA reports the wake word;
 *  - nothing is ever written to the system bus FIFO itself. */
#define _POSIX_C_SOURCE 200809L
#define main esphomed_main
#ifndef ESPHOMED_SOURCE
#define ESPHOMED_SOURCE "../src/adapter/esphomed.c"
#endif
#include ESPHOMED_SOURCE
#undef main
#include <assert.h>

static char dir[200],bus[256],hold[256],level[256],status_path[256],missing[256];
static int bus_reader;
static void setup(const char *d){
 memset(&S,0,sizeof S);S.owner=-1;S.now=100000;S.ha_selected=S.active_wake=1;S.turn_limit=120000;S.privacy=0;
 for(unsigned i=0;i<CLIENTS;i++)S.clients[i].fd=-1;for(unsigned i=0;i<JOBS;i++)S.jobs[i].fd=-1;S.wake.fd=S.mic.fd=-1;S.mdns_fd=-1;esp_playback_init(&S.playback);
#ifdef JOB_TIMER
 S.timer_cleanup.fd=-1;
#endif
 snprintf(dir,sizeof dir,"%s",d);snprintf(bus,sizeof bus,"%s/system.pcm",dir);snprintf(hold,sizeof hold,"%s/duck.hold",dir);snprintf(level,sizeof level,"%s/duck.volume",dir);
 snprintf(status_path,sizeof status_path,"%s/status.json",dir);snprintf(missing,sizeof missing,"%s/absent.sock",dir);
 S.status_path=status_path;S.led_path=S.timer_path=S.audio_path=S.wake_path=S.radio_path=missing;S.bus_path=bus;
 assert(!mkfifo(bus,0600));bus_reader=open(bus,O_RDONLY|O_NONBLOCK|O_CLOEXEC);assert(bus_reader>=0);
 duck_paths();assert(!strcmp(S.duck_hold_path,hold));
}
static int exists(const char *p){struct stat st;return !lstat(p,&st)&&S_ISREG(st.st_mode);}
static void set_level(int on){if(on){FILE *f=fopen(level,"w");assert(f);fputs("10\n",f);fclose(f);}else (void)unlink(level);}
/* Run the loop's hold step for ms milliseconds in 10 ms passes. */
static void run(uint64_t ms){for(uint64_t t=0;t<ms;t+=10){S.now+=10;duck_hold_tick();}}
static void bus_untouched(void){char b[64];assert(read(bus_reader,b,sizeof b)<=0&&"nothing may be written to the system bus");}
/* A VoiceAssistantEventResponse with only the event type. */
static void event(unsigned type){unsigned char b[8];struct ep_writer w={b,sizeof b,0,0};ep_uint(&w,1,type);voice_event(b,w.length);}
int main(int argc,char **argv){assert(argc==3);setbuf(stdout,NULL);setup(argv[2]);
 if(!strcmp(argv[1],"holds-without-custom-level")){
  run(100);assert(!exists(hold)&&"no turn: no hold");
  S.turn=1;run(10);assert(exists(hold)&&"no custom level: the turn is still held");
  S.turn=3;run(1100);assert(exists(hold));S.turn=4;S.playing=1;run(1100);assert(exists(hold));
  S.playing=0;run(10);assert(!exists(hold)&&"playback stopped: hold released");
 }else if(!strcmp(argv[1],"local-turn-holds-until-playback-ends")){
  set_level(1);run(100);assert(!exists(hold)&&"no turn: no hold");
  S.turn=1;run(10);assert(exists(hold)&&"wake must take the hold at once");
  assert(!unlink(hold));run(500);assert(!exists(hold)&&"re-touch faster than once a second");
  run(600);assert(exists(hold)&&"hold must be re-touched about once a second");
  S.turn=2;run(1100);assert(exists(hold));S.turn=3;run(1100);assert(exists(hold)&&"thinking keeps the hold");
  S.turn=4;S.playing=1;run(1100);assert(exists(hold)&&"the reply keeps the hold");
  S.playing=0;run(10);assert(!exists(hold)&&"playback stopped: hold released");
 }else if(!strcmp(argv[1],"turn-clear-and-cancel-release")){
  set_level(1);S.turn=2;run(10);assert(exists(hold));
  turn_clear("success",0);assert(!exists(hold)&&"turn_clear must release the hold at once");
  run(2000);assert(!exists(hold));
  S.turn=1;run(10);assert(exists(hold));cancel_turn("timeout");assert(!exists(hold)&&"cancel must release the hold");
 }else if(!strcmp(argv[1],"level-switched-off-mid-turn")){
  set_level(1);S.turn=1;run(10);assert(exists(hold));
  set_level(0);run(1100);assert(exists(hold)&&"switching the custom level off keeps the turn held");
 }else if(!strcmp(argv[1],"server-wake-waits-for-wake-word")){
  set_level(1);S.turn=1;S.server_turn=1;run(3000);assert(!exists(hold)&&"server wake stream waiting for its wake word must not duck");
  S.turn=2;run(3000);assert(!exists(hold));
  event(10);run(10);assert(S.server_heard&&exists(hold)&&"HA's wake word end must take the hold");
  turn_clear("success",0);assert(!S.server_heard&&!exists(hold));
  S.turn=1;S.server_turn=1;run(1100);assert(!exists(hold)&&"server_heard must not carry into the next stream");
 }else if(!strcmp(argv[1],"no-bus-path-directory")){
  S.bus_path="system.pcm";duck_paths();assert(!S.duck_hold_path[0]);set_level(1);S.turn=1;run(2000);assert(!exists(hold));
 }else assert(!"unknown test");
 bus_untouched();
 close(bus_reader);unlink(bus);unlink(hold);unlink(level);unlink(status_path);for(unsigned i=0;i<JOBS;i++)io_close(&S.jobs[i]);esp_playback_close(&S.playback);
 printf("%s: PASS\n",argv[1]);return 0;}
