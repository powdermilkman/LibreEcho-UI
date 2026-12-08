/* LibreEcho finite ESPHome satellite, API 1.14 / aioesphomeapi 46.2.0.
 * One poll owner. Fixed queues; no fork, thread, blocking DNS or socket reads.
 * Native API capabilities: VA/API_AUDIO/TIMERS/ANNOUNCE/START_CONVERSATION,
 * deliberately NOT SPEAKER (HA must deliver finite URLs, not streamed PCM). */
#define _POSIX_C_SOURCE 200809L
#include "esphome_proto.h"
#include "esphome_frame.h"
#include "esphome_noise.h"
#include "esphome_playback.h"
#include "mdns_client.h"
#include "voice_ns.h"
#include "voice_whisper.h"
#include "intercom.h"
#include "radio_resample.h"
#include "sound_activity.h"
#include "sleep_timer.h"
#include "voice_stream.h"
#include "adapter.h"
#include "../config_store.h"
#include "../json.h"
#include "../esphome_health.h"
#include "../timezone.h"
#include "../wake_model.h"
#include "../wake_model_store.h"
#include "../wake_model_fetch.h"
#include "../service_env.h"
/* Do not disturb settings; LE_DND_PATH is the old flag file, read only until ledd migrates it. */
#ifndef LE_DND_PATH
#define LE_DND_PATH "/data/libreecho/config/do-not-disturb"
#endif
#define LE_DND_LEGACY_FLAG_PATH LE_DND_PATH
#include "../dnd.h"
#include "adapter.h"
#include "esphome_ble_proxy.h"
#include "esphome_ble_gatt.h"
#include "../room_eq.h"
#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include "esphome_name.h"
#include <time.h>
#include <unistd.h>
#include <mbedtls/base64.h>
#include <mbedtls/platform_util.h>
#define CLIENTS 2
#define TX_CAP (256U*1024U)
#define RX_CAP (EF_MAX_FRAME+16U)
#define JOBS 8
#define JOB_TIMER 7
#define JOB_TIMER_RETIRED 8
#define RING_SAMPLES 48000U
#define MEDIA_KEY 1U
#define MUTE_KEY 2U
/* "Cancel request" button (#404); distinct from small sequential keys. */
#define CANCEL_KEY 404U
/* "Stop alarms and timers" button: dismisses everything timerd is ringing, from dashboards and automations. */
#define STOP_RINGING_KEY 405U
/* Separate reply volume (#409): a 0-100 % config number in Home Assistant. */
#define REPLY_KEY 50U
#define JOB_REPLY 14
/* sendspind status poll: is a Music Assistant server connected, and is its queue playing. */
#define JOB_SENDSPIN 17
#define SENDSPIN_POLL_MS 1000
/* MediaPlayerCommand VOLUME_UP/VOLUME_DOWN step, the same as the volume buttons. */
#define MEDIA_VOLUME_STEP 5
/* Ambient light (#392): the board's TSL2540 lux as an HA illuminance sensor.
 * Read at most once a second, published on a real change (5% or 1 lx) or,
 * for smaller drift, at most once a minute -- never more than ~1/s per client. */
#define LIGHT_KEY 3U
#define LIGHT_POLL_MS 1000U
#define LIGHT_REFRESH_MS 60000U
/* Wi-Fi signal (diagnostic sensor): dBm of the first interface in /proc/net/wireless, read every 10 s, sent on a 2 dB change or after a minute. */
#define WIFI_SIGNAL_KEY 74U
#define WIFI_POLL_MS 10000U
#define WIFI_REFRESH_MS 60000U
#define WIFI_NONE (-1000)
/* Firmware update entity: the signed A/B updater's check record and install state, read every 2 s; commands run
 * libreecho-update-fetch check/install in a child. Listed only where that helper is installed. */
#define UPDATE_KEY 80U
#define UPDATE_POLL_MS 2000U
#define UPDATE_RELEASES "https://github.com/powdermilkman/LibreEcho/releases"
#ifndef LE_OS_VERSION
#define LE_OS_VERSION "0.0.0"
#endif
/* Room level (#399): dBFS of the 16 kHz stream esphomed already reads for the ring. Each 1 s window is a
 * LEQ; a value is published at most every LEVEL_MIN_MS, on a LEVEL_STEP_DB change or each LEVEL_REFRESH_MS. */
#define LEVEL_KEY 73U
/* Sound events: soundd reports "sound <type>" on the button socket; one event entity, listed only while the owner has
 * sound_events on (the same key soundd reads). */
#define SOUND_KEY 120U
#define LEVEL_WINDOW_SAMPLES 16000U
#define LEVEL_STALE_MS 3000U
#define LEVEL_MIN_MS 5000U
#define LEVEL_REFRESH_MS 60000U
#define LEVEL_STEP_DB 2.0
#define LEVEL_FLOOR_DBFS -90.0
/* Sound activity: a binary sensor (someone moving or making noise nearby, held 60 s) and a per-minute
 * restlessness percentage, from the same stream and with the same own-playback rule as the room level. */
#define SOUND_ACTIVITY_KEY 150U
#define RESTLESSNESS_KEY 151U
/* Voice heard (localized announcements): a binary sensor that turns on when this device hears sustained voice
 * activity (waked's VOICE frame flag, frames captured while the device itself was quiet) or a local wake word,
 * and stays on for the hold time after the last one. Home Assistant routes an announcement to the Echo whose
 * sensor turned on most recently. A window is VOICE_WINDOW_SAMPLES of quiet-device audio; it counts as heard when
 * at least voice_min_ms of it was voice. Both thresholds are tunable until checked on hardware. */
#define VOICE_HEARD_KEY 90U
#define VOICE_WINDOW_SAMPLES 16000U
#define VOICE_MIN_MS_DEFAULT 400
#define VOICE_HOLD_S_DEFAULT 60
/* Hardware buttons as Home Assistant event entities (#394). buttond sends one
 * datagram per gesture, "<button> <gesture>", to the button socket. */
#define BUTTON_KEY_BASE 10U
#define BUTTON_COUNT 4U
#define GESTURE_COUNT 3U
#define BUTTON_MSG_MAX 40U
#define BUTTON_BATCH 8U
#define EVENT_LIST_TYPE 107U
#define EVENT_STATE_TYPE 108U
/* Device activity as event entities (#393): voice steps, playback and the
 * timer events Home Assistant sends. Event types only -- never transcript,
 * TTS/media URL or timer text. */
#define ACTIVITY_VOICE_KEY 20U
#define ACTIVITY_PLAYBACK_KEY 21U
#define ACTIVITY_TIMER_KEY 22U
/* Knock commands: buttond reports knock sequences on the button socket as "knock <type>"; listed only while the
 * owner has knock_commands on. */
#define KNOCK_KEY 24U
/* LED ring as a light (#395): Home Assistant's state is ledd's owner-scoped overlay. */
#define LED_RING_KEY 30U
#define LED_OWNER "esphome-light"
/* Settings as HA entities (#396): wake word on/off is a switch; volume, wake sensitivity and
 * LED brightness are integer 0-100 numbers. Config category. Values are read back from the
 * owning daemons every SETTINGS_POLL_MS so changes made in the web UI reach HA too. */
#define WAKE_SWITCH_KEY 43U
#define SOUNDS_SWITCH_KEY 44U
/* Whisper replies: a whispered request gets its spoken reply at voice_whisper_volume % (default 25). */
#define WHISPER_SWITCH_KEY 180U
/* Echo intercom (keys 182-184): Home Assistant's intercom_start/intercom_end actions and the call state
 * ("idle", "calling", "connected") as the "intercom" text sensor. 181 stays reserved. */
#define INTERCOM_START_KEY 182U
#define INTERCOM_END_KEY 183U
#define INTERCOM_STATE_KEY 184U
/* Sleep timer (keys 185-188): actions sleep_timer(minutes 1-720, fade_seconds 0-600) and sleep_timer_cancel,
 * a "Sleep timer" sensor with the whole minutes left (0 when off) and a "Sleep timer ended" event
 * (finished, cancelled). The fade steps the master volume and dims a "sleep" ambient glow on the ring. */
#define SLEEP_TIMER_KEY 185U
#define SLEEP_TIMER_CANCEL_KEY 186U
#define SLEEP_TIMER_SENSOR_KEY 187U
#define SLEEP_TIMER_EVENT_KEY 188U
#define SLEEP_GLOW_ID "sleep"
/* Inbox (keys 189-190): Home Assistant's set_inbox(count 0-99) says how many notifications wait; while any do,
 * a short Action press reads them instead of its usual job (buttond asks through the control socket) and the
 * "Inbox" event (key 190) fires "read" for Home Assistant to speak them. Forgotten when Home Assistant leaves. */
#define INBOX_SET_KEY 189U
#define INBOX_EVENT_KEY 190U
#define INBOX_MAX 99
/* Spoken audio (key 191): Home Assistant's set_spoken_audio(active) says the player is reading an audiobook or
 * podcast, so ledd holds the music visualiser off (set_visualizer_hold) without changing its saved setting.
 * Sent again when no job slot was free, every 60 s while held (a restarted ledd forgets) and once at start (an
 * esphomed restart must not leave ledd held); released when Home Assistant leaves. */
#define SPOKEN_AUDIO_KEY 191U
/* Wake models from a trainer (keys 192-194): install_wake_model(name, manifest, model_url, sha256, select)
 * downloads and installs a model in a child process (wake_model_fetch.c); delete_wake_model(name) removes
 * one that is not in use; the Wake model install event says how the last install went. */
#define INSTALL_WAKE_MODEL_KEY 192U
#define DELETE_WAKE_MODEL_KEY 193U
#define WAKE_MODEL_EVENT_KEY 194U
#define WAKE_INSTALL_MANIFEST_MAX 4096U
#define WAKE_INSTALL_LIMIT_MS 180000U
#define SLEEP_GLOW_RGB "\"r\":255,\"g\":110,\"b\":40"
#define WHISPER_PCM_MAX (LE_VOICE_WHISPER_MAX_ANALYSED_FRAMES*LE_VOICE_WHISPER_FRAME_SAMPLES)
#define VOLUME_NUMBER_KEY 40U
#define SENSITIVITY_NUMBER_KEY 41U
#define LED_BRIGHTNESS_KEY 42U
#define SETTINGS_POLL_MS 2000U
/* Do not disturb (src/dnd.h) as entities: the mode itself (a switch), and in the config category
 * its schedule switch, start and end times, the ring while quiet (a select) and the quiet brightness.
 * dnd.json is the state; esphomed re-reads it (at most once a second) and publishes only changes. */
#define DND_SWITCH_KEY 81U
#define DND_SCHEDULE_KEY 82U
#define DND_RING_KEY 46U
#define DND_BRIGHTNESS_KEY 47U
#define DND_START_KEY 48U
#define DND_END_KEY 49U
/* Last-turn text sensors (#398): the last wake word (waked's model name) is always listed; the last
 * transcript and reply carry speech, so they are listed and published only when the owner sets
 * esphome_speech_text_sensors. All three clear when the voice history is cleared (agentd's generation). */
#define TEXT_WAKE_KEY 70U
#define TEXT_TRANSCRIPT_KEY 71U
#define TEXT_REPLY_KEY 72U
#define TEXT_LIST_TYPE 18U
#define TEXT_STATE_TYPE 27U
#define TEXT_VALUE_MAX 1024U
#define HISTORY_GENERATION_KIND 13
/* Wake models offered to Home Assistant: the stock model plus every valid
 * owner-staged folder. Revalidating the graphs is a few megabytes of reads, so
 * the list is refreshed at most once per TTL and after a selection change. */
#define WAKE_MODELS_MAX 16U
#define WAKE_LIST_TTL_MS 5000U
#define WAKE_INIT_DEFAULT "/etc/init.d/libreecho-waked.init"
/* Room (#64) as a writable ESPHome text entity, so Home Assistant (and the ha-libreecho companion
 * integration, which keeps it in step with the device's HA area) can read and change it. The web UI
 * stays the other writer: the value is re-read from web-config.json every SETTINGS_POLL_MS. */
#define ROOM_TEXT_KEY 83U
#define ROOM_TEXT_MAX 48U
/* Writable "Device name" text: Home Assistant (ha-libreecho) sends the name the
 * owner gave the device there; the Echo turns it into its hostname. */
#define NAME_TEXT_KEY 242U
#define NAME_TEXT_MAX 63U
#define TEXT_ENTITY_LIST_TYPE 97U
#define TEXT_ENTITY_STATE_TYPE 98U
#define TEXT_ENTITY_COMMAND_TYPE 99U
/* Room EQ (room_eq.h) for Home Assistant: a "Room EQ" switch (on keeps the measured filters running), a
 * diagnostic "Room EQ filters" text sensor holding audiod's compact list, and the set_room_eq and
 * room_eq_sweep actions the ha-libreecho calibration page calls. State comes from audiod's status. */
#define ROOM_EQ_SWITCH_KEY 84U
#define ROOM_EQ_TEXT_KEY 85U
#define NELEM(a) (sizeof(a)/sizeof((a)[0]))
struct client { int fd,mode,phase,hello,states,closing,light,led_light,text_speech,level,wifi,update,activity,voice;unsigned char rx[RX_CAP],tx[TX_CAP];size_t rx_n,tx_n,tx_sent;uint64_t deadline,last_seen,ping_at,time_at;struct en_session noise; };
struct io {int fd,stage,kind;char tx[2048],rx[4096];size_t tx_n,tx_sent,rx_n;uint64_t deadline;int target;};
struct state {
 /* Room EQ as audiod last reported it (room_eq.h compact list). */
 int room_eq_known,room_eq_enabled;char room_eq_list[LE_ROOM_LIST_MAX];
 struct client clients[CLIENTS];struct io jobs[JOBS],wake,mic,timer_cleanup,speech,aimq;
 /* Ring aimed at the talker: micd's socket, ledd's ring_aim setting (read back by the status poll, on until known),
  * the smoothed bearing as a unit vector and when a confident reading last moved it, and what ledd was last sent. */
 const char *mic_path;int ring_aim,aim_known,aim_sent_ok;double aim_x,aim_y,aim_sent_deg;uint64_t aim_poll,aim_at,aim_sent_at;
 /* Speech-reactive ring: ledd's setting (read back by the status poll, on until known), whether this
  * playback holds the speech pattern, and the loudest level not yet sent. */
 int speech_reactive,speech_on,speech_dirty;unsigned speech_level;uint64_t speech_sent;
 const char *config_path,*status_path,*control_path,*audio_path,*wake_path,*radio_path,*timer_path,*led_path,*mdns_path,*bus_path,*privacy_path,*sendspin_path,*media_status_path,*ca_path,*idme_path,*bt_address_path,*ble_gatt_socket;
 /* Optional room from web-config (#64), offered to Home Assistant as the suggested area when it adds this device. */
 char room[49];
 /* Light sensor file (--light-sensor, else the first readable TSL2540 als_lux); empty until found. */
 char ha_seen_path[160];long long ha_seen;char light_path[160];int lux,lux_sent;uint64_t light_poll,light_sent_at;
 /* /proc/net/wireless, or --wireless for tests; wifi_dbm is WIFI_NONE while no interface is listed. */
 char wireless_path[160];int wifi_dbm,wifi_sent;uint64_t wifi_poll,wifi_sent_at;
 /* Update entity: --update-root / --update-helper for tests; update_sig is the last published state; update_pid the running helper (update_installing while it installs). */
 char update_root[160],update_helper[160];unsigned char update_sig[512];size_t update_sig_len;int update_installing;pid_t update_pid;uint64_t update_poll;
 int button_fd;char button_path[160];
 /* HA light state for the LED ring (#395); the device's own indicators are never stored here. */
 int led_on,led_r,led_g,led_b,led_brightness,led_effect,led_dirty;
 /* Settings entities (#396): ledd global brightness and waked sensitivity, read back by status poll. */
 int led_master,led_master_known,sensitivity,sensitivity_known;uint64_t settings_poll;
 int set_sent_known[6],set_sent_value[6],reply_sent_known,reply_sent;
 /* Whisper replies: the request audio after the 200 ms preroll (the wake word's tail), classified once
  * the reply starts. whispered stays set through follow-ups that are too short to decide. */
 int whisper_on,whisper_volume,whispered;int16_t whisper_pcm[WHISPER_PCM_MAX];size_t whisper_n,whisper_skip;
 /* Voice sounds: voice_sounds is the master (HA "Voice sounds" switch), voice_sound_<name> picks each one.
  * followup marks a turn the reply's question (or an announcement) reopened; followup_deadline is when it
  * gives up if Home Assistant has heard no speech, 0 once speech started. */
 int sounds,sound_on[4],followup;uint64_t followup_deadline,followup_ms;
 char name[32],friendly[64],mac[18],hostname[NAME_TEXT_MAX+1];int name_pinned;char hostname_path[256];unsigned char psk[32];int provisioned,plaintext,ha_selected,ready,owner,turn,muted,local_mute_gate,privacy,volume,output_muted,restore_volume,radio_state,sendspin_connected,sendspin_playing,sendspin_misses,volume_want,media_active,active_wake,reply_volume,voice_open,server_wake,server_turn;
 /* The loaded wake model: the id Home Assistant lists/selects, its display
  * phrase, and the owned list of stock plus valid staged models. */
 char wake_model[LE_WAKE_MODEL_NAME_MAX],wake_phrase[64];
 struct le_wake_model_paths wake_paths;int wake_paths_ok;pid_t wake_install_pid;int wake_install_select;uint64_t wake_install_deadline;char wake_install_name[LE_WAKE_MODEL_NAME_MAX+2];
 struct { char id[LE_WAKE_MODEL_NAME_MAX];char phrase[64]; } wake_list[WAKE_MODELS_MAX];
 unsigned wake_list_count;uint64_t wake_list_at;const char *wake_init_path;
 uint64_t cancel_guard,control_retry,sendspin_poll,output_mute_at,volume_want_until;int control_fd;
 /* Stop word: what waked was last told (-1 unknown) and when to renew the hold. */
 int stop_armed;uint64_t stop_refresh;
 uint64_t sound_sent_at[6];uint64_t now,server_retry,turn_deadline,turn_limit,last_audio_status,last_status_poll,wake_retry,mdns_retry,ring_first,ring_end,capture_next,timer_retry;
 int16_t ring[RING_SAMPLES];unsigned char mic_rx[24+2560];size_t mic_n;int mic_ack;
 /* Optional noise suppression on the speech sent to Home Assistant (#401), off unless web-config says voice_noise_suppression. It runs on every frame so the noise estimate is settled when a turn starts. */
 int noise_suppression;struct le_voice_ns ns;
 char conversation[128],tts_url[1024],next_url[1024],result[24];int continue_turn,run_end,early_tts,playing,announcement,pipeline,tts_done,timer_pending;
 time_t result_time;struct esp_playback playback;int mdns_fd;
 /* Voice-turn duck hold (#550): duck.hold beside the system bus; held: the hold file is ours; refresh: next re-touch (ms). */
 char duck_hold_path[256];int duck_held,server_heard;uint64_t duck_refresh;
 /* Server-side wake failures in a row before HA heard a wake word, and HA's last error code for them. */
 int server_fails;char server_error[48];
 char process_start[32],boot_id[64],listener_inode[32];unsigned listener_port;
 /* set_ring (#397): when its ledd overlay ends; 0 when none is running. */
 uint64_t action_ring_end;
 /* Last-turn text sensors (#398) and the voice-history generation they clear on. */
 char last_wake[TEXT_VALUE_MAX],last_transcript[TEXT_VALUE_MAX],last_reply[TEXT_VALUE_MAX];int speech_text,history_known;long long history_generation;
 /* Room level sensor (#399), opt-in through esphome_room_level_sensor; the LEQ window and what was last published. */
 struct le_dnd dnd_sent;int dnd_active_sent,dnd_sent_known;
 int knock_commands;
 int ble_proxy,room_level_sensor,level_known,level_sent_ok;float level_db,level_sent_db;double level_sum;unsigned level_n;uint64_t level_at,level_sent_at;
 /* Sound activity, opt-in through esphome_sound_activity_sensor; act_sent is the last published state (-2 none). */
 int sound_activity_sensor,act_sent;struct le_sound_activity act;
 /* Voice heard: opt-in through esphome_voice_heard_sensor; window counters, last heard time, what was last sent, and until when
    another Echo that won the wake arbitration owns the talker (voice_yield_until). */
 int voice_sensor,voice_min_ms,voice_hold_s,voice_sent_known,voice_sent;unsigned voice_n,voice_active_n;uint64_t voice_at,voice_yield_until;
 int sound_events;
 const char *agent_path;
 /* Echo intercom. ic_phase: 0 idle, 1 set up and waiting for this Echo's own turn (the "Calling the
  * kitchen" reply) to finish, 2 call open, nothing heard from the peer yet, 3 connected. The peer's
  * audio and the call tones go to the system bus on ic_bus (the echo canceller's reference) at
  * ic_play_at's pace; ic_send is the next mic ring sample to send. */
 struct le_intercom ic;int ic_phase,ic_caller,ic_bus,ic_sent;unsigned ic_port,ic_peer_port;
 char ic_peer[INET_ADDRSTRLEN+1],ic_token[2*LE_INTERCOM_TOKEN_BYTES+2],ic_room[ROOM_TEXT_MAX+2];
 uint64_t ic_setup_at,ic_send,ic_last_send,ic_play_at,ic_ring_at,ic_ha_at;int ic_ring_off;struct le_radio_resampler ic_rs;
 int16_t ic_tone[LE_INTERCOM_TONE_MAX];size_t ic_tone_n,ic_tone_pos;
 struct le_sleep sleep;int sleep_volume_sent,sleep_glow_sent,sleep_minutes_sent;uint64_t sleep_glow_at;
 int inbox_count;
 int spoken_audio,spoken_sent;uint64_t spoken_refresh;
};
static void ble_state_flush(void);
static struct state S;static struct le_ble_proxy B;static struct le_gatt G;static volatile sig_atomic_t running=1,reload_config;
/* One waked restart at a time. waked is micd's only stream consumer and micd
 * offers it once, so the init script's restart bounces the pair (micd first).
 * The child is tracked so a second selection coalesces into one more run
 * instead of starting a competing restart. */
static pid_t wake_restart_pid=-1;static int wake_restart_again;static uint64_t wake_restart_deadline;
static void sigstop(int sig){if(sig==SIGHUP)reload_config=1;else running=0;}
static uint64_t now_ms(void){struct timespec t;clock_gettime(CLOCK_MONOTONIC,&t);return (uint64_t)t.tv_sec*1000+(unsigned)t.tv_nsec/1000000;}
static void io_close(struct io *j){if(j->fd>=0)close(j->fd);j->fd=-1;j->stage=0;j->rx_n=j->tx_n=j->tx_sent=0;}
static int io_connect(struct io *j,const char *path){struct sockaddr_un a;
 if(j->fd>=0||strlen(path)>=sizeof a.sun_path)return -1;memset(&a,0,sizeof a);a.sun_family=AF_UNIX;memcpy(a.sun_path,path,strlen(path)+1);
 j->fd=socket(AF_UNIX,SOCK_STREAM|SOCK_NONBLOCK|SOCK_CLOEXEC,0);if(j->fd<0)return -1;
 if(connect(j->fd,(struct sockaddr*)&a,sizeof a)<0&&errno!=EINPROGRESS){io_close(j);return -1;}
 return 0;
}
static int io_open(struct io *j,const char *path,const char *cmd,const char *args,int kind){int n;if(j->fd>=0||strlen(path)>=sizeof(((struct sockaddr_un*)0)->sun_path))return -1;
 n=snprintf(j->tx,sizeof j->tx,"{\"v\":1,\"id\":1,\"cmd\":\"%s\",\"args\":%s}\n",cmd,args);if(n<0||(size_t)n>=sizeof j->tx)return -1;
 int defer=kind==JOB_TIMER&&S.timer_pending;if(!defer&&io_connect(j,path)<0)return -1;j->tx_n=(size_t)n;j->tx_sent=j->rx_n=0;j->deadline=S.now+(kind==5?6000:500);j->stage=defer?3:1;j->kind=kind;return 0;
}
static int job(const char *path,const char *cmd,const char *args,int kind,int target){for(unsigned i=0;i<JOBS;i++)if(S.jobs[i].fd<0&&!S.jobs[i].stage){if(io_open(&S.jobs[i],path,cmd,args,kind)<0)return -1;S.jobs[i].target=target;return 0;}return -1;}
/* Returns one complete response line; remaining bytes stay buffered for LVS1. */
static int io_tick(struct io *j){ssize_t n;if(j->fd<0)return -1;if(S.now>j->deadline)return -1;
 if(j->stage==1){n=send(j->fd,j->tx+j->tx_sent,j->tx_n-j->tx_sent,MSG_DONTWAIT|MSG_NOSIGNAL);if(n<0&&(errno==EAGAIN||errno==EWOULDBLOCK||errno==EINTR))return 0;if(n<=0)return -1;j->tx_sent+=(size_t)n;if(j->tx_sent<j->tx_n)return 0;j->stage=2;}
 char *end=memchr(j->rx,'\n',j->rx_n);if(end)return 1;
 if(j->rx_n>=sizeof j->rx-1)return -1;n=recv(j->fd,j->rx+j->rx_n,sizeof j->rx-1-j->rx_n,MSG_DONTWAIT);if(n<0&&(errno==EAGAIN||errno==EWOULDBLOCK||errno==EINTR))return 0;if(n<=0)return -1;j->rx_n+=(size_t)n;j->rx[j->rx_n]=0;return memchr(j->rx,'\n',j->rx_n)?1:0;
}
/* Retire unsent old-owner events. Submitted transactions settle before clear;
 * replacement-owner events stay queued without sockets until cleanup is acked
 * (timerd has only four clients; idle queued connections could starve clear). */
static void timer_owner_end(void){S.timer_pending=1;S.timer_retry=S.now;for(unsigned i=0;i<JOBS;i++){struct io *j=&S.jobs[i];if((j->fd>=0||j->stage==3)&&j->kind==JOB_TIMER){if(!j->tx_sent)io_close(j);else j->kind=JOB_TIMER_RETIRED;}}}
static void timer_cleanup_tick(void){if(!S.timer_pending)return;for(unsigned i=0;i<JOBS;i++)if(S.jobs[i].fd>=0&&S.jobs[i].kind==JOB_TIMER_RETIRED)return;
 struct io *j=&S.timer_cleanup;if(j->fd<0){if(S.now<S.timer_retry)return;if(io_open(j,S.timer_path,"remote_clear","{}",0)<0){S.timer_retry=S.now+1000;return;}}
 int rc=io_tick(j);if(!rc)return;int ok=0;if(rc>0){char *end=memchr(j->rx,'\n',j->rx_n);*end=0;(void)json_get_bool(j->rx,"ok",&ok);}io_close(j);if(ok)S.timer_pending=0;else S.timer_retry=S.now+1000;
}
static int queued(struct client *c,const unsigned char *p,size_t n){if(c->tx_sent){memmove(c->tx,c->tx+c->tx_sent,c->tx_n-c->tx_sent);c->tx_n-=c->tx_sent;c->tx_sent=0;}if(n>sizeof c->tx-c->tx_n)return -1;memcpy(c->tx+c->tx_n,p,n);c->tx_n+=n;return 0;}
static int outer(struct client *c,const unsigned char *p,size_t n){unsigned char h[3]={1,(unsigned char)(n>>8),(unsigned char)n};if(n>65535||n+3>sizeof c->tx-c->tx_n)return -1;return queued(c,h,3)||queued(c,p,n)?-1:0;}
static int send_msg(struct client *c,unsigned type,const void *p,size_t n){unsigned char buf[RX_CAP],plain[RX_CAP];size_t z;
 if(c->fd<0||c->closing)return -1;
 if(c->mode==1){if(n>65515)return -1;plain[0]=(unsigned char)(type>>8);plain[1]=(unsigned char)type;plain[2]=(unsigned char)(n>>8);plain[3]=(unsigned char)n;if(n)memcpy(plain+4,p,n);if(en_encrypt(&c->noise,plain,n+4,buf,sizeof buf,&z))return -1;int rc=outer(c,buf,z);if(rc)c->closing=1;return rc;}
 z=ef_plain_encode(buf,sizeof buf,type,p,n);int rc=z?queued(c,buf,z):-1;if(rc)c->closing=1;return rc;
}
static int send_writer(struct client *c,unsigned t,struct ep_writer *w){return w->error?-1:send_msg(c,t,w->data,w->length);}
/* Last time Home Assistant completed a hello, kept on /data so the control centre can tell "connected before, not
 * since" across reboots and updates. Written at most hourly to spare the flash; 0 when unknown. */
static void ha_seen_note(void){char b[32],tmp[200];long long now=(long long)time(NULL);int fd,n;if(!S.ha_seen_path[0]||now<1577836800LL||(S.ha_seen&&now-S.ha_seen<3600&&now>=S.ha_seen))return;
 n=snprintf(b,sizeof b,"%lld\n",now);if(snprintf(tmp,sizeof tmp,"%s.tmp",S.ha_seen_path)>=(int)sizeof tmp)return;fd=open(tmp,O_WRONLY|O_CREAT|O_TRUNC|O_CLOEXEC|O_NOFOLLOW,0644);if(fd<0)return;
 if(write(fd,b,(size_t)n)==n&&!fsync(fd)){close(fd);if(!rename(tmp,S.ha_seen_path))S.ha_seen=now;else unlink(tmp);}else{close(fd);unlink(tmp);}}
static void ha_seen_load(void){char b[32];FILE *f=S.ha_seen_path[0]?fopen(S.ha_seen_path,"r"):NULL;S.ha_seen=0;if(!f)return;if(fgets(b,sizeof b,f))S.ha_seen=atoll(b);fclose(f);if(S.ha_seen<0)S.ha_seen=0;}
/* Server-side wake that Home Assistant keeps rejecting (no wake engine, unknown
 * word) must not loop or leave the device deaf: after SERVER_FALLBACK_FAILS
 * runs in a row fail before HA hears a wake word, the device's own detector
 * starts turns again, and the stream is retried with a growing delay. */
#define SERVER_FALLBACK_FAILS 3
static int server_fallback(void){return S.server_wake&&S.server_fails>=SERVER_FALLBACK_FAILS;}
static void status_write(void){char b[640],tmp[512];int connected=0,fd,n;for(unsigned i=0;i<CLIENTS;i++)if(S.clients[i].fd>=0&&S.clients[i].hello)connected=1;
 n=snprintf(b,sizeof b,"{\"pid\":%ld,\"start_time\":\"%s\",\"boot_id\":\"%s\",\"listener_inode\":\"%s\",\"port\":%u,\"ready\":%s,\"connected\":%s,\"in_progress\":%s,\"server_wake\":%s,\"server_wake_streaming\":%s,\"server_wake_error\":\"%s\",\"server_wake_fallback\":%s,\"last_result\":\"%s\",\"last_result_time\":%lld,\"inbox\":%d}\n",(long)getpid(),S.process_start,S.boot_id,S.listener_inode,S.listener_port,S.ready?"true":"false",connected?"true":"false",(S.turn||S.ic_phase)?"true":"false",S.server_wake?"true":"false",S.server_turn&&S.turn==2?"true":"false",S.server_error,server_fallback()?"true":"false",S.result,(long long)S.result_time,connected?S.inbox_count:0);
 if(n<0||(size_t)n>=sizeof b||snprintf(tmp,sizeof tmp,"%s.tmp",S.status_path)>=(int)sizeof tmp)return;
 fd=open(tmp,O_WRONLY|O_CREAT|O_TRUNC|O_CLOEXEC|O_NOFOLLOW,0600);if(fd<0)return;if(write(fd,b,(size_t)n)==n){close(fd);if(rename(tmp,S.status_path))unlink(tmp);}else{close(fd);unlink(tmp);}
}
static int mic_muted(void){return S.local_mute_gate||S.muted||S.privacy!=0||!S.last_audio_status||S.now-S.last_audio_status>1500;}
/* Turn indicators use ledd's owner-scoped pattern layer, never "animate":
 * animate persists the theme as the ring's saved colour and breathes until
 * another command replaces it, and nothing ever ended it -- a failed turn left
 * the ring pulsing the error colour indefinitely. Colour and brightness follow
 * the user's saved ledd state theme. Errors flash briefly and expire;
 * idle releases only this owner, leaving the saved ring settings untouched. */
/* waked's red wake pulse is only a previous-owner entry to ledd, which
 * restores it when esphome's pattern stops, so the ring turned red again
 * seconds after the reply. The HA turn owns the ring from listening on, so
 * release that owner outright (voice_listening_led.c does the same). */
static void wake_stop(void){static const char a[]="{\"name\":\"stop\",\"owner\":\"wakeword\"}";(void)job(S.led_path,"pattern",a,0,0);}
/* Voice earcons (earcon.h, played by audiod): best effort, a busy job table just means no sound. */
static const char *const earcon_names[4]={"listen","followup","end","error"};
static void earcon(unsigned i){char a[48];if(i>=4||!S.sounds||!S.sound_on[i])return;snprintf(a,sizeof a,"{\"name\":\"%s\"}",earcon_names[i]);(void)job(S.audio_path,"earcon",a,0,0);}
/* A follow-up listens with the ring steady in the Listening colour instead of pulsing, so it reads as
 * "still talking with you" rather than a fresh wake. */
static void profile(const char *name){char a[192];S.speech_on=0;if(!strcmp(name,"followup")){(void)job(S.led_path,"pattern","{\"name\":\"solid\",\"r\":72,\"g\":185,\"b\":255,\"brightness\":100,\"repeats\":0,\"profile\":\"listening\",\"profile_colour\":true,\"owner\":\"esphome\"}",0,0);return;}if(!strcmp(name,"idle")){(void)job(S.led_path,"pattern","{\"name\":\"stop\",\"owner\":\"esphome\"}",0,0);wake_stop();return;}
 int error=!strcmp(name,"error");unsigned r=72,g=185,b=255;if(!strcmp(name,"thinking")){r=168;g=115;b=239;}else if(error){r=239;g=80;b=80;}
 snprintf(a,sizeof a,"{\"name\":\"%s\",\"r\":%u,\"g\":%u,\"b\":%u,\"brightness\":100,\"repeats\":%d,\"profile\":\"%s\",\"profile_colour\":true,\"owner\":\"esphome\"}",error?"flash":"pulse",r,g,b,error?3:0,name);(void)job(S.led_path,"pattern",a,0,0);}
/* While a reply plays the ring follows its loudness instead of pulsing. ledd's "speech" pattern replaces
 * this owner's thinking pulse and takes the Listening theme's colour and brightness; with the setting off
 * ledd leaves the pulse alone. Levels come from the playback slot, timed to the speaker, and go out on one
 * reserved connection at most every SPEECH_LEVEL_MS: a slow ledd skips levels, it never queues them. */
#define SPEECH_LEVEL_MS 30U
static void speech_start(void){if(!S.speech_reactive||S.speech_on)return;
 if(!job(S.led_path,"pattern","{\"name\":\"speech\",\"r\":72,\"g\":185,\"b\":255,\"brightness\":100,\"repeats\":0,\"profile\":\"listening\",\"profile_colour\":true,\"owner\":\"esphome\"}",0,0)){S.speech_on=1;S.speech_dirty=0;S.speech_level=0;}}
static void speech_tick(void){struct io *j=&S.speech;unsigned level;char a[64];
 if(j->fd>=0&&io_tick(j))io_close(j);
 if(!S.speech_on||!S.playing)return;
 if(esp_playback_level(&S.playback,S.now,&level)){if(level>S.speech_level)S.speech_level=level;S.speech_dirty=1;}
 if(!S.speech_dirty||j->fd>=0||S.now<S.speech_sent+SPEECH_LEVEL_MS)return;
 snprintf(a,sizeof a,"{\"level\":%u,\"owner\":\"esphome\"}",S.speech_level);S.speech_dirty=0;S.speech_level=0;
 if(!io_open(j,S.led_path,"speech_level",a,0))S.speech_sent=S.now;}
/* Point the ring at the talker. micd's beam snapshot gives a direction of arrival (doa_deg, clockwise from the front)
 * and how directional the sound is (contrast_db: diffuse noise reads near 0). Only confident readings move the bearing,
 * a unit vector averaged so it never jumps across north. It is polled lightly whenever Home Assistant is connected, so
 * the wake word's own direction is known the moment it is detected, and faster while the device listens. The ring is
 * aimed only while listening and keeps that aim through thinking and the reply: by then the loudest sound in the room
 * is the device's own speaker. ledd ends the aim with this owner's pattern. */
#define AIM_IDLE_MS 250U
#define AIM_POLL_MS 100U
#define AIM_CONTRAST_DB 3.0
#define AIM_STALE_MS 200
#define AIM_FRESH_MS 1500U
#define AIM_SEND_MS 150U
#define AIM_STEP_DEG 8.0
#define AIM_PI 3.14159265358979323846
static double aim_number(const char *rx,const char *key,int *ok){const char *p=strstr(rx,key);char *end;double v;*ok=0;if(!p)return 0.0;p+=strlen(key);v=strtod(p,&end);if(end==p)return 0.0;*ok=1;return v;}
static void aim_read(const char *rx){int running=0,ok_doa,ok_contrast,ok_age;double doa=aim_number(rx,"\"doa_deg\":",&ok_doa),contrast=aim_number(rx,"\"contrast_db\":",&ok_contrast),age=aim_number(rx,"\"age_ms\":",&ok_age),x,y,w;
 if(json_get_bool(rx,"running",&running)<=0||!running||!ok_doa||!ok_contrast||!ok_age||age<0||age>AIM_STALE_MS||doa<0||doa>=360||contrast<AIM_CONTRAST_DB)return;
 x=cos(doa*AIM_PI/180.0);y=sin(doa*AIM_PI/180.0);w=0.15+0.35*(contrast-AIM_CONTRAST_DB)/6.0;if(w>0.5)w=0.5;
 if(!S.aim_known||S.now>S.aim_at+AIM_FRESH_MS){S.aim_x=x;S.aim_y=y;}else{S.aim_x+=w*(x-S.aim_x);S.aim_y+=w*(y-S.aim_y);}S.aim_known=1;S.aim_at=S.now;}
static void aim_tick(void){struct io *j=&S.aimq;int listening=S.turn==1||S.turn==2;double deg,diff;char a[80];
 if(j->fd>=0){int rc=io_tick(j);if(rc){if(rc>0){char *end=memchr(j->rx,'\n',j->rx_n);*end=0;aim_read(j->rx);}io_close(j);}}
 if(!S.ring_aim||S.owner<0||mic_muted()){S.aim_known=0;return;}
 if(j->fd<0&&S.now>=S.aim_poll+(listening?AIM_POLL_MS:AIM_IDLE_MS)){S.aim_poll=S.now;(void)io_open(j,S.mic_path,"beams","{}",0);}
 /* Readings that disagree average towards the centre: no confident bearing yet. */
 if(!listening||!S.aim_known||S.now>S.aim_at+AIM_FRESH_MS||S.aim_x*S.aim_x+S.aim_y*S.aim_y<0.09)return;
 deg=atan2(S.aim_y,S.aim_x)*180.0/AIM_PI;if(deg<0)deg+=360.0;diff=fmod(deg-S.aim_sent_deg+540.0,360.0)-180.0;if(diff<0)diff=-diff;
 if(S.aim_sent_ok&&(diff<AIM_STEP_DEG||S.now<S.aim_sent_at+AIM_SEND_MS))return;
 snprintf(a,sizeof a,"{\"deg\":%u,\"owner\":\"esphome\"}",(unsigned)(deg+0.5)%360U);
 if(!job(S.led_path,"ring_direction",a,0,0)){S.aim_sent_ok=1;S.aim_sent_deg=deg;S.aim_sent_at=S.now;}}
static void light_state(struct client *c){unsigned char b[16];struct ep_writer w={b,sizeof b,0,0};float f=(float)(S.lux<0?0:S.lux);uint32_t bits;memcpy(&bits,&f,4);ep_fixed32(&w,1,LIGHT_KEY);ep_fixed32(&w,2,bits);if(S.lux<0)ep_uint(&w,3,1);(void)send_writer(c,25,&w);}
/* Room level (#399): a level window is computed from the stream frames ring_frame() already receives, so there
 * is no second capture or subscriber. Muted, stale or disabled input reads as missing; only the number leaves. */
static int level_available(void){return S.room_level_sensor&&S.level_known&&S.now-S.level_at<=LEVEL_STALE_MS&&!mic_muted();}
/* One key=value field of a small updater record ("" when absent); values are bounded and kept printable. */
static void update_field(const char *name,const char *key,char *out,size_t size){char path[224],b[2048];size_t kl=strlen(key);out[0]=0;snprintf(path,sizeof path,"%s/%s",S.update_root,name);if(config_read(path,b,sizeof b)<1)return;
 for(char *line=b;line&&*line;){char *nl=strchr(line,'\n');if(nl)*nl=0;if(!strncmp(line,key,kl)&&line[kl]=='='){size_t n=0;for(const char *v=line+kl+1;*v&&n+1<size;v++)if((unsigned char)*v>=32&&*v!=127)out[n++]=*v;out[n]=0;return;}line=nl?nl+1:NULL;}}
static int update_busy_state(const char *st){static const char *const busy[]={"verifying","verified","writing","verifying-write","activating"};for(unsigned i=0;i<NELEM(busy);i++)if(!strcmp(st,busy[i]))return 1;return 0;}
static size_t update_state_msg(unsigned char *b,size_t size){struct ep_writer w={b,size,0,0};char installed[64],status[48],latest[64],tag[96],st[32],prog[8],url[192];float f=0;uint32_t bits;int busy;
 update_field("installed","version",installed,sizeof installed);if(!installed[0])snprintf(installed,sizeof installed,"%s",LE_OS_VERSION);
 update_field("check-status","status",status,sizeof status);update_field("check-status","latest_version",latest,sizeof latest);update_field("check-status","resolved_release_tag",tag,sizeof tag);
 update_field("state","state",st,sizeof st);update_field("state","progress",prog,sizeof prog);busy=(S.update_pid>0&&S.update_installing)||update_busy_state(st);
 /* Home Assistant offers Install when latest differs from current, so only a checked, available update names a newer version. */
 if(strcmp(status,"update-available")||!latest[0])snprintf(latest,sizeof latest,"%s",installed);
 if(tag[0])snprintf(url,sizeof url,UPDATE_RELEASES "/tag/%s",tag);else snprintf(url,sizeof url,UPDATE_RELEASES);
 ep_fixed32(&w,1,UPDATE_KEY);if(busy)ep_uint(&w,3,1);if(busy&&update_busy_state(st)){f=(float)atoi(prog);if(f<0||f>100)f=0;ep_uint(&w,4,1);memcpy(&bits,&f,4);ep_fixed32(&w,5,bits);}
 ep_string(&w,6,installed);ep_string(&w,7,latest);ep_string(&w,8,"LibreEcho");
 if(!strcmp(st,"reboot-pending")||!strcmp(status,"reboot-pending"))ep_string(&w,9,"Installed. Restart the device to finish the update.");else if(!strcmp(st,"failed"))ep_string(&w,9,"The last install failed; see the control centre's System page.");
 ep_string(&w,10,url);return w.length;}
static void update_command(const unsigned char *p,size_t n);
static void update_state(struct client *c){unsigned char b[512];size_t n=update_state_msg(b,sizeof b);(void)send_msg(c,117,b,n);}
static int update_available(void){return access(S.update_helper,X_OK)==0;}
static void wifi_state(struct client *c){unsigned char b[16];struct ep_writer w={b,sizeof b,0,0};float f=(float)(S.wifi_dbm==WIFI_NONE?0:S.wifi_dbm);uint32_t bits;memcpy(&bits,&f,4);ep_fixed32(&w,1,WIFI_SIGNAL_KEY);ep_fixed32(&w,2,bits);if(S.wifi_dbm==WIFI_NONE)ep_uint(&w,3,1);(void)send_writer(c,25,&w);}
static void level_state(struct client *c){unsigned char b[16];struct ep_writer w={b,sizeof b,0,0};int ok=level_available();float f=ok?S.level_db:0.0f;uint32_t bits;memcpy(&bits,&f,4);ep_fixed32(&w,1,LEVEL_KEY);ep_fixed32(&w,2,bits);if(!ok)ep_uint(&w,3,1);(void)send_writer(c,25,&w);}
/* Own playback (waked's PLAYBACK frame flag) restarts the window: the echo canceller leaves enough of the device's
 * own sound to raise the reading by ~25 dB, so a window is one second of audio captured while the device was quiet.
 * While the device plays, no window completes and the sensor reads missing once the last value is stale. */
static void voice_frame(unsigned count,unsigned flags){
 if(!S.voice_sensor)return;
 if(mic_muted()||(flags&LE_VOICE_STREAM_FLAG_PLAYBACK)||S.now<S.voice_yield_until){S.voice_n=S.voice_active_n=0;return;}
 S.voice_n+=count;if(flags&LE_VOICE_STREAM_FLAG_VOICE)S.voice_active_n+=count;
 if(S.voice_active_n>=(unsigned)S.voice_min_ms*16U){S.voice_at=S.now?S.now:1;S.voice_n=S.voice_active_n=0;return;}
 if(S.voice_n>=VOICE_WINDOW_SAMPLES)S.voice_n=S.voice_active_n=0;
}
static void voice_heard_now(void){if(S.voice_sensor){S.voice_at=S.now?S.now:1;S.voice_yield_until=0;}}
/* Another Echo heard the wake word better and answers it (waked's wake_yielded). Voice heard follows the arbitration
 * winner: this Echo drops its own reading and ignores speech for the rest of the turn, so HA sees the talker in one room
 * rather than in every room within earshot. The winner's wake_detected sets its sensor through voice_heard_now. */
#define VOICE_YIELD_MS 15000U
static void voice_yielded(void){if(!S.voice_sensor)return;S.voice_at=0;S.voice_n=S.voice_active_n=0;S.voice_yield_until=S.now+VOICE_YIELD_MS;}
static int voice_on(void){return S.voice_sensor&&S.voice_at&&S.now<S.voice_at+(uint64_t)S.voice_hold_s*1000U;}
static void voice_state(struct client *c){unsigned char b[16];struct ep_writer w={b,sizeof b,0,0};ep_fixed32(&w,1,VOICE_HEARD_KEY);ep_uint(&w,2,voice_on());(void)send_writer(c,21,&w);}
static void voice_tick(void){
 int on=voice_on();if(S.voice_sent_known&&on==S.voice_sent)return;
 S.voice_sent_known=1;S.voice_sent=on;
 for(unsigned i=0;i<CLIENTS;i++)if(S.clients[i].fd>=0&&S.clients[i].states&&S.clients[i].voice)voice_state(&S.clients[i]);
}
static void level_frame(const unsigned char *pcm,unsigned count,unsigned flags){
 if(mic_muted()||(flags&LE_VOICE_STREAM_FLAG_PLAYBACK)){S.level_sum=0;S.level_n=0;return;}
 for(unsigned i=0;i<count;i++){double v=(double)(int16_t)((unsigned)pcm[2*i]|((unsigned)pcm[2*i+1]<<8));S.level_sum+=v*v;}
 S.level_n+=count;if(S.level_n<LEVEL_WINDOW_SAMPLES)return;
 {double ms=S.level_sum/(double)S.level_n/(32768.0*32768.0);double db=ms>0.0?10.0*log10(ms):LEVEL_FLOOR_DBFS;if(db<LEVEL_FLOOR_DBFS)db=LEVEL_FLOOR_DBFS;S.level_db=(float)db;S.level_known=1;S.level_at=S.now;}
 S.level_sum=0;S.level_n=0;
}
static int activity_now(void){return mic_muted()?-1:le_sound_activity_state(&S.act,S.now);}
static void activity_state(struct client *c){unsigned char b[16];struct ep_writer w={b,sizeof b,0,0};int st=activity_now();ep_fixed32(&w,1,SOUND_ACTIVITY_KEY);ep_uint(&w,2,st==1);if(st<0)ep_uint(&w,3,1);(void)send_writer(c,21,&w);}
static void restless_state(struct client *c){unsigned char b[16];struct ep_writer w={b,sizeof b,0,0};float f=S.act.restless_known?S.act.restlessness:0.0f;uint32_t bits;memcpy(&bits,&f,4);ep_fixed32(&w,1,RESTLESSNESS_KEY);ep_fixed32(&w,2,bits);if(!S.act.restless_known)ep_uint(&w,3,1);(void)send_writer(c,25,&w);}
/* Muted input and frames marked as the device's own playback are skipped (see sound_activity.h). */
static void activity_frame(const unsigned char *pcm,unsigned count,unsigned flags){
 if(!S.sound_activity_sensor)return;
 int16_t s16[1280];if(count>1280)count=1280;for(unsigned i=0;i<count;i++)s16[i]=(int16_t)((unsigned)pcm[2*i]|((unsigned)pcm[2*i+1]<<8));
 le_sound_activity_feed(&S.act,s16,count,!mic_muted()&&!(flags&LE_VOICE_STREAM_FLAG_PLAYBACK),S.now);
}
static void activity_tick(void){
 if(!S.sound_activity_sensor)return;
 int st=activity_now(),minute=le_sound_activity_tick(&S.act,S.now);
 for(unsigned i=0;i<CLIENTS;i++)if(S.clients[i].fd>=0&&S.clients[i].states&&S.clients[i].activity){if(st!=S.act_sent)activity_state(&S.clients[i]);if(minute)restless_state(&S.clients[i]);}
 S.act_sent=st;
}
static void level_tick(void){
 int ok=level_available();
 if(!ok&&!S.level_sent_ok)return;
 if(S.now<S.level_sent_at+LEVEL_MIN_MS)return;
 if(ok&&S.level_sent_ok&&fabs((double)S.level_db-(double)S.level_sent_db)<LEVEL_STEP_DB&&S.now<S.level_sent_at+LEVEL_REFRESH_MS)return;
 S.level_sent_ok=ok;S.level_sent_db=S.level_db;S.level_sent_at=S.now;
 for(unsigned i=0;i<CLIENTS;i++)if(S.clients[i].fd>=0&&S.clients[i].states&&S.clients[i].level)level_state(&S.clients[i]);
}
/* LED ring as a Home Assistant light (#395). HA's state is one ledd overlay,
 * owner "esphome-light" (solid, pulse or flash, repeats 0). Device voice
 * indicators use owner "esphome"; ledd keeps the overlay as their previous layer
 * and restores it when they stop. A HA change while a turn is open, or while an
 * earlier overlay write is unacknowledged, waits (led_dirty) and is applied by
 * led_tick once the turn has ended, so device animations always win. */
static const char *const led_effects[]={"Solid","Pulse","Flash"};
static const char *const led_ledd_names[]={"solid","pulse","flash"};
static int led_busy(void){return S.turn||S.voice_open;}
static void led_apply(void){char a[192];S.led_dirty=0;
 if(!S.led_on){(void)job(S.led_path,"pattern","{\"name\":\"stop\",\"owner\":\"" LED_OWNER "\"}",0,0);return;}
 snprintf(a,sizeof a,"{\"name\":\"%s\",\"r\":%d,\"g\":%d,\"b\":%d,\"brightness\":%d,\"repeats\":0,\"owner\":\"" LED_OWNER "\"}",led_ledd_names[S.led_effect],S.led_r,S.led_g,S.led_b,S.led_brightness);
 (void)job(S.led_path,"pattern",a,0,0);}
/* Overlay writes are serialised: ledd sees the device's stop/flash before HA's
 * write, because the next write is only sent once the previous one is acknowledged. */
static int led_job_pending(void){for(unsigned i=0;i<JOBS;i++){struct io *j=&S.jobs[i];if((j->fd>=0||j->stage)&&j->kind==0&&strstr(j->tx,"\"cmd\":\"pattern\""))return 1;}return 0;}
static void led_changed(void){if(led_busy()||led_job_pending())S.led_dirty=1;else led_apply();}
static void led_tick(void){if(S.led_dirty&&!led_busy()&&!led_job_pending())led_apply();}
static void put_float(struct ep_writer *w,unsigned f,float v){uint32_t bits;memcpy(&bits,&v,4);ep_fixed32(w,f,bits);}
/* LightStateResponse: what HA shows. Brightness and colour are the HA-set values, not the ring's live output. */
static void led_state(struct client *c){unsigned char b[160];struct ep_writer w={b,sizeof b,0,0};float level=(float)S.led_brightness/100.0f;
 ep_fixed32(&w,1,LED_RING_KEY);ep_uint(&w,2,S.led_on?1:0);put_float(&w,3,level);ep_uint(&w,11,35);put_float(&w,10,level);
 put_float(&w,4,(float)S.led_r/255.0f);put_float(&w,5,(float)S.led_g/255.0f);put_float(&w,6,(float)S.led_b/255.0f);ep_string(&w,9,led_effects[S.led_effect]);(void)send_writer(c,24,&w);}
static void led_states_all(void){for(unsigned i=0;i<CLIENTS;i++)if(S.clients[i].fd>=0&&S.clients[i].states&&S.clients[i].led_light)led_state(&S.clients[i]);}
static int led_float(const void *p,size_t n,unsigned f,float *out){uint32_t bits=(uint32_t)ep_get_uint(p,n,f,0);float v;memcpy(&v,&bits,4);if(!isfinite(v)||v<0.0f||v>1.0f)return -1;*out=v;return 0;}
/* LightCommandRequest. Every field is validated before any state changes. */
static int led_command(const void *p,size_t n){float r=0,g=0,b=0,level=0;char effect[16];int on=S.led_on,index=S.led_effect,rr=S.led_r,gg=S.led_g,bb=S.led_b,brightness=S.led_brightness;
 if(ep_get_uint(p,n,1,0)!=LED_RING_KEY)return -1;
 if(ep_get_uint(p,n,2,0))on=ep_get_uint(p,n,3,0)!=0;
 if(ep_get_uint(p,n,6,0)){if(led_float(p,n,7,&r)||led_float(p,n,8,&g)||led_float(p,n,9,&b))return -1;rr=(int)lroundf(r*255.0f);gg=(int)lroundf(g*255.0f);bb=(int)lroundf(b*255.0f);}
 /* color_brightness is what HA sends for RGB lights; brightness is the legacy field. */
 if(ep_get_uint(p,n,20,0)){if(led_float(p,n,21,&level))return -1;brightness=(int)lroundf(level*100.0f);}
 else if(ep_get_uint(p,n,4,0)){if(led_float(p,n,5,&level))return -1;brightness=(int)lroundf(level*100.0f);}
 if(ep_get_uint(p,n,18,0)){if(ep_get_text(p,n,19,effect,sizeof effect))return -1;index=-1;for(unsigned i=0;i<NELEM(led_effects);i++)if(!strcmp(effect,led_effects[i]))index=(int)i;if(index<0)return -1;}
 S.led_on=on;S.led_effect=index;S.led_r=rr;S.led_g=gg;S.led_b=bb;S.led_brightness=brightness;
 led_changed();led_states_all();return 0;}
static const struct {unsigned key;const char *id,*label,*unit,*icon;} setting_numbers[]={
 {VOLUME_NUMBER_KEY,"volume","Volume","%","mdi:volume-high"},
 {SENSITIVITY_NUMBER_KEY,"wake_word_sensitivity","Wake word sensitivity","","mdi:tune-variant"},
 {LED_BRIGHTNESS_KEY,"led_brightness","LED brightness","%","mdi:brightness-6"}};
/* Settings entities by index: 0 volume, 1 wake sensitivity, 2 LED brightness, 3 wake word switch.
 * Returns whether the value is known; a daemon that has not reported yet is sent as missing. */
static int setting_now(unsigned i,int *v){switch(i){
 case 0:*v=S.volume;return S.last_audio_status!=0;
 case 1:*v=S.sensitivity;return S.sensitivity_known;
 case 2:*v=S.led_master;return S.led_master_known;
 case 3:*v=S.active_wake;return 1;
 case 4:*v=S.sounds;return 1;
 case 5:*v=S.whisper_on;return 1;}
 return 0;}
static void setting_send(struct client *c,unsigned i){int v=0,known=setting_now(i,&v);unsigned char b[64];struct ep_writer w={b,sizeof b,0,0};
 if(i>=3){ep_fixed32(&w,1,i==3?WAKE_SWITCH_KEY:i==4?SOUNDS_SWITCH_KEY:WHISPER_SWITCH_KEY);ep_uint(&w,2,(unsigned)v);(void)send_writer(c,26,&w);return;}
 ep_fixed32(&w,1,i==0?VOLUME_NUMBER_KEY:i==1?SENSITIVITY_NUMBER_KEY:LED_BRIGHTNESS_KEY);if(known)put_float(&w,2,(float)v);else ep_uint(&w,3,1);(void)send_writer(c,50,&w);}
/* Reply volume number (#409): state for one client, and broadcast only on change so the 250 ms status polls stay quiet (#396 rule). */
static void reply_state(struct client *c){unsigned char b[16];struct ep_writer w={b,sizeof b,0,0};float f=(float)S.reply_volume;uint32_t bits;memcpy(&bits,&f,4);if(!S.last_audio_status)return;ep_fixed32(&w,1,REPLY_KEY);ep_fixed32(&w,2,bits);(void)send_writer(c,50,&w);}
static void reply_sync(void){if(!S.last_audio_status||(S.reply_sent_known&&S.reply_volume==S.reply_sent))return;S.reply_sent_known=1;S.reply_sent=S.reply_volume;for(unsigned k=0;k<CLIENTS;k++)if(S.clients[k].fd>=0&&S.clients[k].states)reply_state(&S.clients[k]);}
/* Sends a settings entity only when it changed (or was never sent), so the 250 ms status polls stay quiet. */
static void settings_sync(void){for(unsigned i=0;i<6;i++){int v=0,known=setting_now(i,&v);
 if(known==S.set_sent_known[i]&&(!known||v==S.set_sent_value[i]))continue;
 S.set_sent_known[i]=known;S.set_sent_value[i]=v;
 for(unsigned k=0;k<CLIENTS;k++)if(S.clients[k].fd>=0&&S.clients[k].states)setting_send(&S.clients[k],i);}reply_sync();}
/* A media player volume from Home Assistant. A slider drag sends many in a row; when every job slot is busy the newest
 * value waits here and is sent from the main loop, instead of failing the command and dropping the connection. */
static void media_volume_send(int volume){char args[32];snprintf(args,sizeof args,"{\"volume\":%d}",volume);if(job(S.audio_path,"set_volume",args,4,volume))S.volume_want=volume;else S.volume_want=-1;}
static void media_volume(int volume){S.volume_want_until=S.now+2000;media_volume_send(volume);}
/* A volume that still cannot be sent after two seconds (the audio daemon is down) is given up. */
static void media_volume_tick(void){if(S.volume_want<0)return;if(S.now>S.volume_want_until)S.volume_want=-1;else media_volume_send(S.volume_want);}
/* Where a play (0), pause (1), stop (2) or toggle (5) command goes. The radio this speaker plays itself comes first while it
 * is playing or, for play, paused. Otherwise a connected Music Assistant server is asked through the Sendspin companion,
 * which pauses or starts the whole queue. Returns the companion's transport action, or NULL for the radio. */
static const char *media_transport(unsigned command){if(!S.sendspin_connected)return NULL;
 if(command==1)return S.radio_state==2?NULL:S.sendspin_playing?"pause":NULL;
 if(command==2)return S.radio_state!=1?NULL:S.sendspin_playing?"stop":NULL;
 if(command==0)return S.radio_state==3?NULL:"play";
 return S.radio_state==2?NULL:S.sendspin_playing?"toggle":S.radio_state==3?NULL:"toggle";}
/* MediaPlayerState for Home Assistant: 1 idle, 2 playing, 3 paused. The satellite's own reply or announcement
 * and the radio it controls come first. Otherwise music shows as playing when the audio engine's media bus
 * carries audio (Bluetooth or any other FIFO sender) or when Music Assistant's Sendspin queue is playing.
 * Sendspin audio reaches the engine through its framed sink, not a media bus, so the engine's status.json
 * never marks it as media; the Sendspin status poll (sendspin_playing) is the answer for it. The same poll
 * also decides where pause, play and stop go (media_transport). Bluetooth is controlled from the phone. */
static unsigned media_state(void){return S.playing?2U:S.radio_state!=1?(unsigned)S.radio_state:S.media_active||S.sendspin_playing?2U:1U;}
/* The audio engine's runtime status: top-level "media" is true while its media bus carries audio.
 * A missing, oversized or malformed file reads as idle. */
/* The audio engine publishes which buses carry audio in status.json
 * ({"state","active","buses":{"media",...}}).  This is the one "is music
 * playing" answer: media_state and anything else that needs it read it here.
 * "media" also appears as the value of "active", so the flag is read from
 * inside the "buses" object. */
static int media_playing(void){char b[768],*buses;int v=0,n=config_read(S.media_status_path,b,sizeof b);
 if(n<=0||!json_valid_object(b,(size_t)n))return 0;
 buses=strstr(b,"\"buses\"");
 if(!buses||!(buses=strchr(buses,':'))||!(buses=strchr(buses,'{')))return 0;
 return json_get_bool(buses,"media",&v)>0&&v;
}
static void media_poll(void){S.media_active=media_playing();}
static void states_send(struct client *c){unsigned char b[64];struct ep_writer w={b,sizeof b,0,0};float f=(float)S.volume/100.0f;uint32_t bits;memcpy(&bits,&f,4);
 ep_fixed32(&w,1,MEDIA_KEY);ep_uint(&w,2,media_state());ep_fixed32(&w,3,bits);ep_uint(&w,4,S.output_muted);if(S.last_audio_status)(void)send_writer(c,64,&w);
 w.length=0;ep_fixed32(&w,1,MUTE_KEY);ep_uint(&w,2,mic_muted());(void)send_writer(c,26,&w);
}
static const char *const button_ids[BUTTON_COUNT]={"volume_up","volume_down","microphone_mute","action"};
static const char *const button_labels[BUTTON_COUNT]={"Volume up button","Volume down button","Microphone mute button","Action button"};
static const char *const gesture_ids[GESTURE_COUNT]={"press","long_press","double_press"};
/* EventResponse for one event. Only subscribed clients get it, as with other states. */
static void event_send(unsigned key,const char *type){unsigned char b[64];
 for(unsigned i=0;i<CLIENTS;i++){struct ep_writer w={b,sizeof b,0,0};if(S.clients[i].fd<0||!S.clients[i].states)continue;ep_fixed32(&w,1,key);ep_string(&w,2,type);(void)send_writer(&S.clients[i],EVENT_STATE_TYPE,&w);}}
static void button_event(unsigned button,unsigned gesture){event_send(BUTTON_KEY_BASE+button,gesture_ids[gesture]);}
/* Last-turn text sensors (#398). Values change only on a real turn event or a history clear. Clients get
 * the wake word once subscribed; transcript and reply only when they listed them (speech text on). */
static char *text_slot(unsigned key){return key==TEXT_WAKE_KEY?S.last_wake:key==TEXT_TRANSCRIPT_KEY?S.last_transcript:S.last_reply;}
static void text_state(struct client *c,unsigned key){unsigned char b[TEXT_VALUE_MAX+64];struct ep_writer w={b,sizeof b,0,0};const char *v=text_slot(key);
 ep_fixed32(&w,1,key);ep_string(&w,2,v);if(!v[0])ep_uint(&w,3,1);(void)send_writer(c,TEXT_STATE_TYPE,&w);}
static void text_states(struct client *c){text_state(c,TEXT_WAKE_KEY);if(c->text_speech){text_state(c,TEXT_TRANSCRIPT_KEY);text_state(c,TEXT_REPLY_KEY);}}
static void text_set(unsigned key,const char *value){char *slot=text_slot(key);if(!strcmp(slot,value))return;snprintf(slot,TEXT_VALUE_MAX,"%s",value);
 for(unsigned i=0;i<CLIENTS;i++){struct client *c=&S.clients[i];if(c->fd>=0&&c->states&&(key==TEXT_WAKE_KEY||c->text_speech))text_state(c,key);}}
static int room_text_ok(const char *room){size_t i;if(strlen(room)>ROOM_TEXT_MAX)return 0;for(i=0;room[i];i++){unsigned char ch=(unsigned char)room[i];if(ch<0x20||ch==0x7f||ch=='"'||ch=='\\')return 0;}return 1;}
static void room_state(struct client *c){unsigned char b[ROOM_TEXT_MAX+32];struct ep_writer w={b,sizeof b,0,0};ep_fixed32(&w,1,ROOM_TEXT_KEY);ep_string(&w,2,S.room);(void)send_writer(c,TEXT_ENTITY_STATE_TYPE,&w);}
static void name_state(struct client *c){unsigned char b[NAME_TEXT_MAX+32];struct ep_writer w={b,sizeof b,0,0};ep_fixed32(&w,1,NAME_TEXT_KEY);ep_string(&w,2,S.hostname[0]?S.hostname:S.name);(void)send_writer(c,TEXT_ENTITY_STATE_TYPE,&w);}
static void room_publish(void){for(unsigned i=0;i<CLIENTS;i++)if(S.clients[i].fd>=0&&S.clients[i].states)room_state(&S.clients[i]);}
static void room_eq_states(struct client *c){unsigned char b[LE_ROOM_LIST_MAX+32];struct ep_writer w={b,sizeof b,0,0};if(!S.room_eq_known)return;
 ep_fixed32(&w,1,ROOM_EQ_SWITCH_KEY);ep_uint(&w,2,(uint64_t)S.room_eq_enabled);(void)send_writer(c,26,&w);
 w.length=0;ep_fixed32(&w,1,ROOM_EQ_TEXT_KEY);ep_string(&w,2,S.room_eq_list);(void)send_writer(c,TEXT_STATE_TYPE,&w);}
/* audiod's status carries room_eq_enabled and room_eq; an older audiod reports neither and no state is sent. */
static void room_eq_status(const char *status){int enabled=0;char list[LE_ROOM_LIST_MAX];struct le_room_eq r;memset(&r,0,sizeof r);
 if(json_get_bool(status,"room_eq_enabled",&enabled)<1||json_get_string(status,"room_eq",list,sizeof list)<0||le_room_parse_list(list,strlen(list),&r)<0)return;
 enabled=!!enabled;if(S.room_eq_known&&S.room_eq_enabled==enabled&&!strcmp(S.room_eq_list,list))return;
 S.room_eq_known=1;S.room_eq_enabled=enabled;snprintf(S.room_eq_list,sizeof S.room_eq_list,"%s",list);
 for(unsigned i=0;i<CLIENTS;i++)if(S.clients[i].fd>=0&&S.clients[i].states)room_eq_states(&S.clients[i]);}
static void text_clear_all(void){text_set(TEXT_WAKE_KEY,"");text_set(TEXT_TRANSCRIPT_KEY,"");text_set(TEXT_REPLY_KEY,"");}
/* agentd's voice_history_generation: every clear of the voice history bumps it (web clear or history_clear). */
static void history_generation_seen(long long generation){if(S.history_known&&generation!=S.history_generation)text_clear_all();S.history_known=1;S.history_generation=generation;}
/* Event types are fixed in each entity's list; the order here is the list order. */
static const char *const voice_events[]={"wake_word","listening","thinking","replying","finished","stopped"};
static const char *const playback_events[]={"started","stopped"};
/* LibreEcho timer event types 0-3 as Home Assistant sends them (STARTED, UPDATED, CANCELLED, FINISHED). */
static const char *const timer_events[]={"started","updated","cancelled","finished"};
static const struct {unsigned key;const char *id,*label;const char *const *types;unsigned count;} activity_entities[]={
 {ACTIVITY_VOICE_KEY,"voice_assistant","Voice assistant",voice_events,NELEM(voice_events)},
 {ACTIVITY_PLAYBACK_KEY,"playback","Playback",playback_events,NELEM(playback_events)},
 {ACTIVITY_TIMER_KEY,"timer","Timer",timer_events,NELEM(timer_events)}};
/* Datagrams are "<button> <gesture>" exactly; anything else is dropped unseen. */
#define SOUND_EVENT_HOLD_MS 30000U
static const char *const sound_events[]={"smoke_alarm","doorbell","dog_bark","baby_crying","glass_breaking","siren"};
static const char *const knock_events[]={"double_knock","triple_knock"};
static void button_tick(void){char msg[BUTTON_MSG_MAX+1];
 for(unsigned n=0;n<BUTTON_BATCH;n++){ssize_t got=recv(S.button_fd,msg,sizeof msg-1,MSG_DONTWAIT);if(got<0)break;msg[got]=0;char *sp=strchr(msg,' ');if(!sp)continue;*sp++=0;
  /* Two sources report sounds: soundd's classifier and waked's smoke alarm
   * pattern (via buttond). One sound is one event: the same type again within
   * SOUND_EVENT_HOLD_MS is the other source, or the same alarm still going. */
  if(!strcmp(msg,"sound")){if(S.sound_events)for(unsigned k=0;k<NELEM(sound_events);k++)if(!strcmp(sp,sound_events[k])){
    if(S.sound_sent_at[k]&&S.now<S.sound_sent_at[k]+SOUND_EVENT_HOLD_MS)break;S.sound_sent_at[k]=S.now?S.now:1;event_send(SOUND_KEY,sound_events[k]);}continue;}
  if(!strcmp(msg,"knock")){if(S.knock_commands)for(unsigned k=0;k<NELEM(knock_events);k++)if(!strcmp(sp,knock_events[k]))event_send(KNOCK_KEY,knock_events[k]);continue;}
  int button=-1,gesture=-1;for(unsigned i=0;i<BUTTON_COUNT;i++)if(!strcmp(msg,button_ids[i]))button=(int)i;for(unsigned g=0;g<GESTURE_COUNT;g++)if(!strcmp(sp,gesture_ids[g]))gesture=(int)g;
  if(button>=0&&gesture>=0)button_event((unsigned)button,(unsigned)gesture);}
}
static int button_socket_open(const char *path){struct sockaddr_un a;int fd;
 if(strlen(path)>=sizeof a.sun_path)return -1;memset(&a,0,sizeof a);a.sun_family=AF_UNIX;memcpy(a.sun_path,path,strlen(path)+1);
 fd=socket(AF_UNIX,SOCK_DGRAM|SOCK_NONBLOCK|SOCK_CLOEXEC,0);if(fd<0)return -1;unlink(path);
 if(bind(fd,(struct sockaddr*)&a,sizeof a)<0){close(fd);return -1;}return fd;}
static void all_states(void){for(unsigned i=0;i<CLIENTS;i++)if(S.clients[i].fd>=0&&S.clients[i].states)states_send(&S.clients[i]);}
/* Do not disturb (src/dnd.h). While it is on and announcements are not
 * allowed, a Home Assistant announcement is acknowledged as finished without
 * playing, so the automation that sent it does not see an error. */
static int dnd_on(void){(void)le_timezone_follow(NULL);return le_dnd_now();}
static int dnd_blocks_announcements(void){le_dnd_follow_invalidate();return dnd_on()&&!le_dnd_follow(NULL,NULL)->announcements;}
static const char *const dnd_ring_labels[3]={"Dim","Off","Night light"};
static void dnd_switch_state(struct client *c,unsigned key,int on){unsigned char b[16];struct ep_writer w={b,sizeof b,0,0};ep_fixed32(&w,1,key);ep_uint(&w,2,on?1:0);(void)send_writer(c,26,&w);}
static void dnd_time_state(struct client *c,unsigned key,int minute){unsigned char b[24];struct ep_writer w={b,sizeof b,0,0};ep_fixed32(&w,1,key);ep_uint(&w,3,(unsigned)(minute/60));ep_uint(&w,4,(unsigned)(minute%60));ep_uint(&w,5,0);(void)send_writer(c,104,&w);}
static void dnd_states(struct client *c,const struct le_dnd *d,int active){unsigned char b[48];struct ep_writer w={b,sizeof b,0,0};
 dnd_switch_state(c,DND_SWITCH_KEY,active);dnd_switch_state(c,DND_SCHEDULE_KEY,d->schedule);
 ep_fixed32(&w,1,DND_RING_KEY);ep_string(&w,2,dnd_ring_labels[d->ring>=0&&d->ring<3?d->ring:0]);(void)send_writer(c,53,&w);
 w.length=0;ep_fixed32(&w,1,DND_BRIGHTNESS_KEY);put_float(&w,2,(float)d->quiet_brightness);(void)send_writer(c,50,&w);
 dnd_time_state(c,DND_START_KEY,d->start_minute);dnd_time_state(c,DND_END_KEY,d->end_minute);}
/* Publish when the mode or a setting changed: a schedule boundary, the web UI or another HA client. */
static void dnd_sync(void){const struct le_dnd *d=le_dnd_follow(NULL,NULL);int active=dnd_on();
 if(S.dnd_sent_known&&active==S.dnd_active_sent&&!memcmp(d,&S.dnd_sent,sizeof *d))return;
 S.dnd_sent=*d;S.dnd_active_sent=active;S.dnd_sent_known=1;
 for(unsigned i=0;i<CLIENTS;i++)if(S.clients[i].fd>=0&&S.clients[i].states)dnd_states(&S.clients[i],d,active);}
/* Save, tell ledd at once (it would also notice within seconds) and publish. A change to the schedule or
 * its times drops a hand-made change, so the new schedule applies at once (as in the web UI). */
static int dnd_write(struct le_dnd *d){if(le_dnd_save(NULL,d))return -1;le_dnd_follow_invalidate();(void)job(S.led_path,"dnd_changed","{}",0,0);dnd_sync();return 0;}
static int dnd_command(unsigned type,const void *p,size_t n){struct le_dnd d;unsigned key=(unsigned)ep_get_uint(p,n,1,0);time_t now=time(NULL);
 /* An unreadable dnd.json loads as defaults: the command still applies (and rewrites a good file), and a
  * command for some other entity is never refused over it. */
 (void)le_dnd_load(NULL,&d);
 if(type==33&&key==DND_SWITCH_KEY){le_dnd_set(&d,!!ep_get_uint(p,n,2,0),now);return dnd_write(&d);}
 if(type==33&&key==DND_SCHEDULE_KEY){d.schedule=!!ep_get_uint(p,n,2,0);d.manual=LE_DND_MANUAL_SCHEDULE;d.manual_until=0;return dnd_write(&d);}
 if(type==54&&key==DND_RING_KEY){char label[32];int ring=-1;if(ep_get_text(p,n,2,label,sizeof label))return -1;for(int i=0;i<3;i++)if(!strcmp(label,dnd_ring_labels[i]))ring=i;if(ring<0)return -1;d.ring=ring;return dnd_write(&d);}
 if(type==51&&key==DND_BRIGHTNESS_KEY){uint32_t bits=(uint32_t)ep_get_uint(p,n,2,0);float v;memcpy(&v,&bits,4);if(!isfinite(v)||v<0.0f||v>100.0f||v!=truncf(v))return -1;d.quiet_brightness=(int)v;return dnd_write(&d);}
 if(type==105&&(key==DND_START_KEY||key==DND_END_KEY)){uint64_t h=ep_get_uint(p,n,2,0),m=ep_get_uint(p,n,3,0);if(h>23||m>59)return -1;if(key==DND_START_KEY)d.start_minute=(int)(h*60+m);else d.end_minute=(int)(h*60+m);d.manual=LE_DND_MANUAL_SCHEDULE;d.manual_until=0;return dnd_write(&d);}
 return 1;}
static int announce_done(int success){unsigned char b[4];struct ep_writer w={b,sizeof b,0,0};ep_uint(&w,1,(unsigned)success);return S.owner>=0?send_writer(&S.clients[S.owner],120,&w):-1;}
static void capture_end(void){if(S.turn==2&&S.owner>=0){unsigned char b[4];struct ep_writer w={b,sizeof b,0,0};ep_uint(&w,2,1);(void)send_writer(&S.clients[S.owner],106,&w);}/* Only the step out of capture shows the thinking pulse. A repeat (TTS start
 * or end after STT_VAD_END) would go out on another LED job connection and can
 * reach ledd after the reply's speech pattern, restarting the pulse over it. */
 if(S.turn==1||S.turn==2){S.turn=3;S.followup_deadline=0;if(!S.server_turn)earcon(2);event_send(ACTIVITY_VOICE_KEY,"thinking");if(!S.speech_on)profile("thinking");}}
/* Playback ends through turn_clear or the tick; report it once, when S.playing drops. */
static void playback_stopped(void){if(!S.playing)return;S.playing=0;event_send(ACTIVITY_PLAYBACK_KEY,"stopped");}
/* Wake-word ducking (#550): from wake until the reply has played (turn 1-3,
 * then while playback runs) the audio engine keeps media ducked if duck.hold
 * beside the system bus is fresh, so music does not swell back between the
 * chime, the listening window, the thinking pause and the reply.  A server
 * wake stream (turn 1-2 while HA listens for its own wake word) only counts
 * once HA reports the wake word or STT start (server_heard).  Nothing is
 * written to the bus itself: other writers (chimes, replies) share it.  The
 * hold is taken whether or not the owner set a custom duck level: the level
 * (duck.volume) only says how far the engine ducks.  The
 * file is re-touched about once a second; the engine ignores a hold older
 * than 3 s, so a crash cannot leave music ducked, and it is removed when
 * playback stops, at turn end, startup and exit. */
static void duck_release(void){if(S.duck_held&&S.duck_hold_path[0])(void)unlink(S.duck_hold_path);S.duck_held=0;S.duck_refresh=0;}
static void duck_hold_tick(void){
 if(!((S.turn>=1&&S.turn<=3&&(!S.server_turn||S.server_heard))||S.playing||S.ic_phase>=2)){if(S.duck_held)duck_release();S.duck_refresh=0;return;}
 if(S.duck_refresh&&S.now<S.duck_refresh)return;
 S.duck_refresh=S.now+1000;
 if(!S.duck_hold_path[0]){S.duck_held=0;return;}
 int fd=open(S.duck_hold_path,O_WRONLY|O_CREAT|O_NOFOLLOW|O_NONBLOCK|O_CLOEXEC,0640);
 if(fd<0){S.duck_held=0;return;}
 if(futimens(fd,NULL)){close(fd);(void)unlink(S.duck_hold_path);S.duck_held=0;return;}
 close(fd);S.duck_held=1;
}
/* Derive the hold and level paths from the system bus directory. */
static void duck_paths(void){const char *slash=strrchr(S.bus_path,'/');int dir=slash?(int)(slash-S.bus_path):0;S.duck_hold_path[0]=0;
 if(!slash||dir>200)return;snprintf(S.duck_hold_path,sizeof S.duck_hold_path,"%.*s/duck.hold",dir,S.bus_path);}
static void turn_clear(const char *result,int notify){S.aim_sent_ok=0;int active=S.turn||S.playing,server=S.server_turn;duck_release();if(notify)(void)announce_done(0);playback_stopped();esp_playback_close(&S.playback);S.playing=S.turn=S.continue_turn=S.run_end=S.early_tts=S.announcement=S.pipeline=S.tts_done=S.server_turn=S.server_heard=S.followup=0;S.followup_deadline=0;S.next_url[0]=S.tts_url[0]=S.conversation[0]=0;snprintf(S.result,sizeof S.result,"%s",result);S.result_time=time(NULL);
 /* A server-wake stream ends by timeout or HA error; retry after a second so a rejected run cannot spin. */
 if(server){uint64_t delay=1000;if(S.server_fails>0){int shift=S.server_fails<7?S.server_fails-1:6;delay=2000ULL<<shift;if(delay>60000)delay=60000;}S.server_retry=S.now+delay;}
 /* One voice event per opened turn (wake, announcement or continued turn). */
 if(S.voice_open){S.voice_open=0;event_send(ACTIVITY_VOICE_KEY,strcmp(result,"success")?"stopped":"finished");}/* Error flash only for a turn that was really interrupted: an idle HA
 * reconnect is not a user-visible failure. */
 /* no_reply: a follow-up nobody answered. It ends like a cancel, quietly, not as a failure. */
 {int failed=active&&!server&&strcmp(result,"success")&&strcmp(result,"cancelled")&&strcmp(result,"no_reply");profile(failed?"error":"idle");if(failed&&strcmp(result,"wake_disabled")&&strcmp(result,"disconnected")&&strcmp(result,"unsubscribed")&&strcmp(result,"muted"))earcon(3);}status_write();all_states();}
static int voice_start(uint64_t sample,int continued);
static void cancel_turn(const char *reason){if(S.turn&&S.owner>=0){unsigned char b[4];struct ep_writer w={b,sizeof b,0,0};ep_uint(&w,1,0);(void)send_writer(&S.clients[S.owner],90,&w);}turn_clear(reason,S.announcement);}
/* A request the user cancelled (#404) ends quietly: ring straight to idle, no
 * error flash, and the HA pipeline is told to stop so no reply follows. The
 * ESPHome voice events carry no run id, so a brief guard keeps a fresh wake
 * from adopting the stopped run's late events. */
static void user_cancel(const char *source){if(!S.turn)return;fprintf(stderr,"esphomed: request cancelled (%s)\n",source);cancel_turn("cancelled");S.cancel_guard=S.now+1500;}
/* A second wake word while HA is thinking cancels that request. Listening and
 * replying are left to the button, HA and the stop word: there the user's own
 * command or the reply's echo could re-trigger the word. */
static void wake_detected(uint64_t sample){voice_heard_now();if(S.turn==3&&S.pipeline&&!S.announcement&&S.active_wake){user_cancel("wake word");return;}(void)voice_start(sample,0);}
/* Server-wake streaming ends with a stop request, never the on-device end-of-speech path. */
static void stop_capture(const char *reason){if(S.server_turn)cancel_turn(reason);else capture_end();}
static void client_close(unsigned i){struct client *c=&S.clients[i];if(c->fd>=0)close(c->fd);c->fd=-1;le_ble_proxy_close(&B,(int)i);le_gatt_client_close(&G,(int)i);if(S.owner==(int)i){cancel_turn("disconnected");S.owner=-1;timer_owner_end();}en_free(&c->noise);memset(c,0,sizeof *c);c->fd=-1;{int any=0;for(unsigned k=0;k<CLIENTS;k++)if(S.clients[k].fd>=0&&S.clients[k].hello)any=1;if(!any){S.inbox_count=0;S.spoken_audio=0;}}status_write();}
/* VoiceAssistantAudioSettings (field 4): volume_multiplier = 1.0f (field 3)
 * keeps Home Assistant 2026.12+ from inheriting proto3's 0.0 default and
 * silencing microphone audio. */
static void voice_audio_settings(struct ep_writer *w){unsigned char a[8];struct ep_writer s={a,sizeof a,0,0};put_float(&s,3,1.0f);ep_bytes(w,4,s.data,s.length);}
static int voice_start(uint64_t sample,int continued){S.aim_sent_ok=0;unsigned char b[256];struct ep_writer w={b,sizeof b,0,0};if(!S.ha_selected||S.owner<0||S.turn||S.ic_phase>=2||S.now<S.cancel_guard||mic_muted()||(!continued&&!S.active_wake))return -1;
 ep_uint(&w,1,1);ep_string(&w,2,S.conversation);/* flags: USE_VAD only. USE_WAKE_WORD asks Home Assistant to run its own
    wake-word engine on the stream (ESPHome use_wake_word: true); the word was
    already detected here, so HA must start at STT -- with no HA wake engine the
    run otherwise fails instantly with wake-engine-missing. */
 ep_uint(&w,3,1);voice_audio_settings(&w);if(!continued)ep_string(&w,5,S.wake_phrase);if(send_writer(&S.clients[S.owner],90,&w))return -1;
 S.capture_next=sample>3200?sample-3200:0;if(S.capture_next<S.ring_first)S.capture_next=S.ring_first;S.turn=1;S.turn_deadline=S.now+S.turn_limit;S.continue_turn=S.run_end=S.early_tts=S.tts_done=0;S.tts_url[0]=S.next_url[0]=0;S.announcement=0;S.pipeline=1;S.voice_open=1;S.followup=continued;S.followup_deadline=continued?S.now+S.followup_ms:0;S.whisper_n=0;S.whisper_skip=S.capture_next+3200>sample?(size_t)(sample-S.capture_next):3200;if(!continued)S.whispered=0;if(!continued)event_send(ACTIVITY_VOICE_KEY,"wake_word");event_send(ACTIVITY_VOICE_KEY,"listening");earcon(continued?1:0);profile(continued?"followup":"listening");wake_stop();status_write();return 0;
}
/* Server-side wake (esphome_server_wake, off by default): open an ESPHome run with
 * USE_VAD|USE_WAKE_WORD and no phrase, then stream the mic continuously so Home
 * Assistant's wake engine decides when a turn starts. Only while subscribed,
 * unmuted and privacy-off; mute, privacy and unsubscribe stop the stream at once. */
static int server_listen_start(void){unsigned char b[160];struct ep_writer w={b,sizeof b,0,0};uint64_t from;
 if(!S.server_wake||!S.ha_selected||S.owner<0||S.turn||S.ic_phase>=2||mic_muted()||S.now<S.server_retry)return -1;
 ep_uint(&w,1,1);ep_string(&w,2,S.conversation);ep_uint(&w,3,3);voice_audio_settings(&w);if(send_writer(&S.clients[S.owner],90,&w)){S.server_retry=S.now+1000;return -1;}
 from=S.ring_end>16000?S.ring_end-16000:0;if(from<S.ring_first)from=S.ring_first;S.capture_next=from;
 S.turn=1;S.server_turn=1;S.turn_deadline=S.now+S.turn_limit;S.continue_turn=S.run_end=S.early_tts=S.tts_done=0;S.tts_url[0]=S.next_url[0]=0;S.announcement=0;S.pipeline=1;status_write();return 0;
}
static unsigned whisper_gain(void);
static int playback_start(const char *url){if(!url[0]||S.playing||S.ic_phase>=2)return -1;if(esp_playback_start(&S.playback,url,S.bus_path,S.ca_path,S.now)<0){esp_playback_close(&S.playback);return -1;}if(S.pipeline&&!S.announcement)S.playback.gain_permille=whisper_gain();S.playing=1;S.turn=4;speech_start();all_states();event_send(ACTIVITY_PLAYBACK_KEY,"started");return 0;}
/* HA may await the drain ack before RUN_END. Ack once, but keep this pipeline
 * alive until RUN_END so its delayed event cannot address a new capture. */
static void completed(void){if(!S.tts_done)(void)announce_done(1);S.tts_done=1;if(S.pipeline&&!S.run_end)return;char conv[128];int cont=S.continue_turn;snprintf(conv,sizeof conv,"%s",S.conversation);turn_clear("success",0);if(cont&&!mic_muted()){snprintf(S.conversation,sizeof S.conversation,"%s",conv);(void)voice_start(S.ring_end,1);}}
static int valid_proto(const void *p,size_t n){struct ep_reader r;struct ep_field f;ep_reader_init(&r,p,n);while(ep_next(&r,&f)>0){}return r.error?-1:0;}
/* btd publishes the controller BD_ADDR; a proxy reports it so Home Assistant keys each Echo's Bluetooth scanner by its radio. */
static int bt_address(char *out,size_t size){FILE *f=fopen(S.bt_address_path?S.bt_address_path:"/run/libreecho/bluetooth-address","r");char line[32];size_t n;if(!f)return -1;if(!fgets(line,sizeof line,f)){fclose(f);return -1;}fclose(f);n=strcspn(line,"\r\n");line[n]=0;if(n!=17||size<18)return -1;for(size_t i=0;i<17;i++){if(i%3==2?line[i]!=':':!isxdigit((unsigned char)line[i]))return -1;}memcpy(out,line,18);return 0;}
static void device_info(struct client *c){unsigned char b[512];struct ep_writer w={b,sizeof b,0,0};ep_string(&w,2,S.name);ep_string(&w,3,S.mac);ep_string(&w,4,"2026.9.0");ep_string(&w,6,"radar-puffin");ep_string(&w,8,"libreecho.satellite");ep_string(&w,9,"0.14.0");ep_string(&w,12,"LibreEcho");ep_string(&w,13,S.friendly);if(S.room[0])ep_string(&w,16,S.room);ep_uint(&w,15,S.ble_proxy?LE_BLE_PROXY_FEATURES|LE_GATT_FEATURES:0);if(S.ble_proxy){char bt[18];if(!bt_address(bt,sizeof bt))ep_string(&w,18,bt);}ep_uint(&w,17,61);ep_uint(&w,19,1);ep_uint(&w,26,!S.provisioned);(void)send_writer(c,10,&w);}
/* User-defined ESPHome services (#397): Home Assistant automations call announce, play_sound and
 * set_ring. Each call is validated here, then sent to the daemon command the web UI and voice path
 * already use: audiod speak (which goes through ttsd), audiod sample (bundled sounds) and ledd pattern.
 * A call that arrives during a voice turn, playback or another LED write is ignored, never queued,
 * so device activity keeps priority. Malformed or out-of-range arguments close the client before any change. */
#define SERVICE_ANNOUNCE_KEY 60U
#define SERVICE_PLAY_SOUND_KEY 61U
#define SERVICE_SET_RING_KEY 62U
#define SERVICE_SET_ROOM_EQ_KEY 63U
#define SERVICE_ROOM_EQ_SWEEP_KEY 64U
#define SERVICE_ROOM_IDENT_KEY 65U
/* room_eq.h defines it with the identifying chord; the same limit before that lands. */
#ifndef LE_ROOM_IDENT_SLOTS_MAX
#define LE_ROOM_IDENT_SLOTS_MAX 8
#endif
/* Ambient ring: glanceable colours for Home Assistant states, drawn by ledd's resting-ring layer. */
#define SERVICE_SET_AMBIENT_KEY 66U
#define SERVICE_CLEAR_AMBIENT_KEY 67U
#define AMBIENT_MAX_MINUTES 1440
#define LIST_SERVICES_TYPE 41U
#define EXECUTE_SERVICE_TYPE 42U
#define SERVICE_TEXT_MAX 900U /* audiod speak takes up to 1023 bytes; 900 quote-heavy bytes still fit the 2 KiB job line */
#define SERVICE_NAME_MAX 48U
#define SERVICE_RING_MAX_SECONDS 300U
#define SERVICE_RING_OWNER "esphome-action"
#define SERVICE_ARG_BOOL 0U
#define SERVICE_ARG_INT 1U
#define SERVICE_ARG_STRING 3U
struct service_arg { const char *name; unsigned type; };
struct user_service { const char *name; unsigned key; const struct service_arg *args; unsigned count; };
static const struct service_arg announce_args[]={{"text",SERVICE_ARG_STRING}};
static const struct service_arg play_sound_args[]={{"name",SERVICE_ARG_STRING}};
static const struct service_arg set_room_eq_args[]={{"filters",SERVICE_ARG_STRING},{"enabled",SERVICE_ARG_INT}};
static const struct service_arg room_eq_sweep_args[]={{"repeats",SERVICE_ARG_INT}};
static const struct service_arg room_ident_args[]={{"slot",SERVICE_ARG_INT},{"slots",SERVICE_ARG_INT}};
static const struct service_arg set_ring_args[]={{"colour",SERVICE_ARG_STRING},{"effect",SERVICE_ARG_STRING},{"duration",SERVICE_ARG_INT}};
static const struct service_arg set_ambient_args[]={{"name",SERVICE_ARG_STRING},{"colour",SERVICE_ARG_STRING},{"effect",SERVICE_ARG_STRING},{"brightness",SERVICE_ARG_INT},{"minutes",SERVICE_ARG_INT}};
static const struct service_arg clear_ambient_args[]={{"name",SERVICE_ARG_STRING}};
static const struct service_arg intercom_start_args[]={{"peer",SERVICE_ARG_STRING},{"token",SERVICE_ARG_STRING},{"caller",SERVICE_ARG_BOOL},{"peer_room",SERVICE_ARG_STRING}};
static const struct service_arg set_inbox_args[]={{"count",SERVICE_ARG_INT}};
static const struct service_arg spoken_audio_args[]={{"active",SERVICE_ARG_BOOL}};
static const struct service_arg install_wake_model_args[]={{"name",SERVICE_ARG_STRING},{"manifest",SERVICE_ARG_STRING},{"model_url",SERVICE_ARG_STRING},{"sha256",SERVICE_ARG_STRING},{"select",SERVICE_ARG_BOOL}};
static const struct service_arg delete_wake_model_args[]={{"name",SERVICE_ARG_STRING}};
static const struct service_arg sleep_timer_args[]={{"minutes",SERVICE_ARG_INT},{"fade_seconds",SERVICE_ARG_INT}};
static const struct service_arg set_alarm_args[]={{"epoch",SERVICE_ARG_INT},{"hour",SERVICE_ARG_INT},{"minute",SERVICE_ARG_INT},{"days",SERVICE_ARG_INT},{"sound",SERVICE_ARG_STRING},{"tag",SERVICE_ARG_STRING},{"label",SERVICE_ARG_STRING}};
static const struct service_arg cancel_alarm_args[]={{"id",SERVICE_ARG_INT}};
static const struct service_arg alarm_music_args[]={{"playing",SERVICE_ARG_BOOL}};
static const struct user_service user_services[]={
 {"announce",SERVICE_ANNOUNCE_KEY,announce_args,NELEM(announce_args)},
 {"play_sound",SERVICE_PLAY_SOUND_KEY,play_sound_args,NELEM(play_sound_args)},
 {"set_ring",SERVICE_SET_RING_KEY,set_ring_args,NELEM(set_ring_args)},
 {"set_room_eq",SERVICE_SET_ROOM_EQ_KEY,set_room_eq_args,NELEM(set_room_eq_args)},
 {"room_eq_sweep",SERVICE_ROOM_EQ_SWEEP_KEY,room_eq_sweep_args,NELEM(room_eq_sweep_args)},
 {"room_ident",SERVICE_ROOM_IDENT_KEY,room_ident_args,NELEM(room_ident_args)}
,
 {"set_ambient",SERVICE_SET_AMBIENT_KEY,set_ambient_args,NELEM(set_ambient_args)},
 {"clear_ambient",SERVICE_CLEAR_AMBIENT_KEY,clear_ambient_args,NELEM(clear_ambient_args)},
 {"intercom_start",INTERCOM_START_KEY,intercom_start_args,NELEM(intercom_start_args)},
 {"intercom_end",INTERCOM_END_KEY,NULL,0},
 {"sleep_timer",SLEEP_TIMER_KEY,sleep_timer_args,NELEM(sleep_timer_args)},
 {"sleep_timer_cancel",SLEEP_TIMER_CANCEL_KEY,NULL,0},
 {"set_inbox",INBOX_SET_KEY,set_inbox_args,NELEM(set_inbox_args)},
 {"set_spoken_audio",SPOKEN_AUDIO_KEY,spoken_audio_args,NELEM(spoken_audio_args)},
 {"install_wake_model",INSTALL_WAKE_MODEL_KEY,install_wake_model_args,NELEM(install_wake_model_args)},
 {"delete_wake_model",DELETE_WAKE_MODEL_KEY,delete_wake_model_args,NELEM(delete_wake_model_args)},
 {"set_alarm",253U,set_alarm_args,NELEM(set_alarm_args)},
 {"cancel_alarm",254U,cancel_alarm_args,NELEM(cancel_alarm_args)},
 {"alarm_music",259U,alarm_music_args,NELEM(alarm_music_args)}};
/* ListEntitiesServicesResponse: name, key, then one ListEntitiesServicesArgument (name, type) per argument. */
static void services_list(struct client *c){for(unsigned i=0;i<NELEM(user_services);i++){unsigned char b[256];struct ep_writer w={b,sizeof b,0,0};ep_string(&w,1,user_services[i].name);ep_fixed32(&w,2,user_services[i].key);
 for(unsigned a=0;a<user_services[i].count;a++){unsigned char x[64];struct ep_writer n={x,sizeof x,0,0};ep_string(&n,1,user_services[i].args[a].name);ep_uint(&n,2,user_services[i].args[a].type);ep_bytes(&w,3,n.data,n.length);}
 (void)send_writer(c,LIST_SERVICES_TYPE,&w);}}
struct svc_value { const unsigned char *data; size_t length; };
/* ExecuteServiceRequest: fixed32 key (1), then ExecuteServiceArgument (2) in list order. */
static int service_call(const void *p,size_t n,struct svc_value *v,unsigned max,unsigned *count){struct ep_reader r;struct ep_field f;*count=0;ep_reader_init(&r,p,n);
 while(ep_next(&r,&f)>0)if(f.number==2){if(f.wire!=2||*count>=max)return -1;v[(*count)++]=(struct svc_value){f.data,f.length};}
 return r.error?-1:0;}
/* Strings are ExecuteServiceArgument.string_ (4); integers are int_ (5), sint32 as the pinned client sends them. */
static int svc_text(const struct svc_value *v,char *out,size_t cap){if(ep_get_text(v->data,v->length,4,out,cap)||!out[0])return -1;return 0;}
static int svc_int(const struct svc_value *v,int *out){uint64_t raw=ep_get_uint(v->data,v->length,5,0);uint32_t z;if(raw>UINT32_MAX)return -1;z=(uint32_t)raw;*out=(int)(int32_t)((z>>1)^(0U-(z&1U)));return 0;}
/* Booleans are ExecuteServiceArgument.bool_ (1). */
static int svc_bool(const struct svc_value *v){return ep_get_uint(v->data,v->length,1,0)?1:0;}
static int intercom_request(const char *peer,const char *token,int caller,const char *room);
static void sleep_timer_set(int minutes,int fade_seconds);
static void sleep_timer_stop(const char *why);
static void sleep_state(struct client *c);
static void intercom_hang_up(const char *why,int bye);
static void intercom_state(struct client *c);
static int svc_plain_text(const char *s){for(const unsigned char *q=(const unsigned char*)s;*q;q++)if(*q<0x20||*q==0x7f)return 0;return 1;}
static int svc_sound_name(const char *s){size_t n=strlen(s);if(!n||n>SERVICE_NAME_MAX)return 0;for(size_t i=0;i<n;i++){char c=s[i];if(!((c>='a'&&c<='z')||(c>='0'&&c<='9')||c=='-'||c=='_'))return 0;}return 1;}
/* "#RRGGBB" exactly. */
static int svc_colour(const char *s,unsigned *r,unsigned *g,unsigned *b){unsigned v[3];if(strlen(s)!=7||s[0]!='#')return -1;
 for(unsigned i=0;i<3;i++){char h[3]={s[1+2*i],s[2+2*i],0};char *end;if(!isxdigit((unsigned char)h[0])||!isxdigit((unsigned char)h[1]))return -1;v[i]=(unsigned)strtoul(h,&end,16);if(*end)return -1;}
 *r=v[0];*g=v[1];*b=v[2];return 0;}
/* Index into led_effects (Solid, Pulse, Flash), exact match as listed to Home Assistant. */
static int svc_effect(const char *s){for(unsigned i=0;i<NELEM(led_effects);i++)if(!strcmp(s,led_effects[i]))return (int)i;return -1;}
/* Room EQ to audiod: enabled plus a compact list, or the current list when list is NULL (the switch). The
 * held state updates from audiod's next status, so Home Assistant shows what audiod actually runs. */
static int room_eq_set(int enabled,const char *list){char args[LE_ROOM_LIST_MAX+64];if(!list){if(!S.room_eq_known){all_states();return 0;}list=S.room_eq_list;}
 snprintf(args,sizeof args,"{\"enabled\":%s,\"filters\":\"%s\"}",enabled?"true":"false",list);return job(S.audio_path,"set_room_eq",args,0,0)?-1:0;}
/* Ambient glance names: 1-15 of a-z, 0-9, _ and -, as ledd takes them. "all" is reserved for clear_ambient. */
static int svc_ambient_name(const char *s){size_t n=strlen(s);if(!n||n>15||!strcmp(s,"all"))return 0;for(size_t i=0;i<n;i++){char c=s[i];if(!((c>='a'&&c<='z')||(c>='0'&&c<='9')||c=='-'||c=='_'))return 0;}return 1;}
static void wake_install_start(const char *name,const char *manifest,const char *url,const char *sha,int select);
static void wake_list_refresh(int force);
#include "esphomed_alarm.inc"
static int service_execute(const void *p,size_t n){struct svc_value v[7];unsigned count=0;unsigned key=(unsigned)ep_get_uint(p,n,1,0);
 char text[SERVICE_TEXT_MAX+1],escaped[2*SERVICE_TEXT_MAX+16],args[2*SERVICE_TEXT_MAX+64];
 if(service_call(p,n,v,NELEM(v),&count))return -1;
 {int r=alarm_service(key,v,count);if(r<=0)return r;}
 if(key==SERVICE_ANNOUNCE_KEY){if(count!=1||svc_text(&v[0],text,sizeof text)||!svc_plain_text(text)){fprintf(stderr,"esphomed: announce refused: text must be 1 to %u bytes with no control characters\n",SERVICE_TEXT_MAX);return -1;}
  if(S.turn||S.playing||S.ic_phase>=2)return 0;json_escape(escaped,sizeof escaped,text);snprintf(args,sizeof args,"{\"text\":\"%s\"}",escaped);return job(S.audio_path,"speak",args,0,0)?-1:0;}
 if(key==SERVICE_PLAY_SOUND_KEY){char name[SERVICE_NAME_MAX+2];if(count!=1||svc_text(&v[0],name,sizeof name)||!svc_sound_name(name))return -1;
  if(S.turn||S.playing||S.ic_phase>=2)return 0;snprintf(args,sizeof args,"{\"name\":\"%s\"}",name);return job(S.audio_path,"sample",args,0,0)?-1:0;}
 /* set_room_eq: filters is room_eq.h's compact list ("" clears), enabled 0 or 1. */
 if(key==SERVICE_SET_ROOM_EQ_KEY){char list[LE_ROOM_LIST_MAX];struct le_room_eq r;int enabled;memset(&r,0,sizeof r);
  if(count!=2||ep_get_text(v[0].data,v[0].length,4,list,sizeof list)||le_room_parse_list(list,strlen(list),&r)<0||svc_int(&v[1],&enabled)||(enabled!=0&&enabled!=1))return -1;
  return room_eq_set(enabled,list);}
 /* room_eq_sweep: repeats 1-16 plays the calibration sweep, 0 stops it. */
 if(key==SERVICE_ROOM_EQ_SWEEP_KEY){int repeats;if(count!=1||svc_int(&v[0],&repeats)||repeats<0||repeats>LE_ROOM_SWEEP_REPEATS_MAX)return -1;
  if(!repeats)return job(S.audio_path,"room_sweep_stop","{}",0,0)?-1:0;if(S.turn||S.playing||S.ic_phase>=2)return 0;
  snprintf(args,sizeof args,"{\"repeats\":%d}",repeats);return job(S.audio_path,"room_sweep",args,0,0)?-1:0;}
 /* room_ident: play this Echo's identifying chord, slot 0..slots-1 of slots 1-8, so the room EQ page can
  * tell which Echo the phone is nearest. audiod refuses it while a sweep plays. */
 if(key==SERVICE_ROOM_IDENT_KEY){int slot,slots;if(count!=2||svc_int(&v[0],&slot)||svc_int(&v[1],&slots)||slots<1||slots>LE_ROOM_IDENT_SLOTS_MAX||slot<0||slot>=slots)return -1;
  if(S.turn||S.playing||S.ic_phase>=2)return 0;snprintf(args,sizeof args,"{\"slot\":%d,\"slots\":%d}",slot,slots);return job(S.audio_path,"room_ident",args,0,0)?-1:0;}
 if(key==SERVICE_SET_RING_KEY){char colour[8],effect[16];unsigned r,g,b;int index,seconds;
  if(count!=3||svc_text(&v[0],colour,sizeof colour)||svc_colour(colour,&r,&g,&b))return -1;
  if(svc_text(&v[1],effect,sizeof effect))return -1;index=svc_effect(effect);if(index<0)return -1;
  if(svc_int(&v[2],&seconds)||seconds<1||seconds>(int)SERVICE_RING_MAX_SECONDS)return -1;
  if(led_busy()||led_job_pending())return 0;
  snprintf(args,sizeof args,"{\"name\":\"%s\",\"r\":%u,\"g\":%u,\"b\":%u,\"brightness\":100,\"repeats\":0,\"owner\":\"" SERVICE_RING_OWNER "\"}",led_ledd_names[index],r,g,b);
  if(job(S.led_path,"pattern",args,0,0))return -1;S.action_ring_end=S.now+(uint64_t)seconds*1000U;return 0;}
 /* set_ambient(name, colour "#RRGGBB", effect "Solid"|"Breathe", brightness 1-100, minutes 0-1440 with 0 = until cleared).
  * Not refused while ledd is busy: the glance waits under whatever is showing. */
 if(key==SERVICE_SET_AMBIENT_KEY){char name[24],colour[8],effect[16];unsigned r,g,b;int brightness,minutes;
  if(count!=5||svc_text(&v[0],name,sizeof name)||!svc_ambient_name(name)||svc_text(&v[1],colour,sizeof colour)||svc_colour(colour,&r,&g,&b))return -1;
  if(svc_text(&v[2],effect,sizeof effect)||(strcmp(effect,"Solid")&&strcmp(effect,"Breathe")))return -1;
  if(svc_int(&v[3],&brightness)||brightness<1||brightness>100||svc_int(&v[4],&minutes)||minutes<0||minutes>AMBIENT_MAX_MINUTES)return -1;
  snprintf(args,sizeof args,"{\"action\":\"set\",\"id\":\"%s\",\"r\":%u,\"g\":%u,\"b\":%u,\"brightness\":%d,\"effect\":\"%s\",\"seconds\":%d}",name,r,g,b,brightness,effect[0]=='B'?"breathe":"solid",minutes*60);
  return job(S.led_path,"ambient",args,0,0)?-1:0;}
 /* clear_ambient(name): one glance, or "all". */
 if(key==SERVICE_CLEAR_AMBIENT_KEY){char name[24];if(count!=1||svc_text(&v[0],name,sizeof name))return -1;
  if(!strcmp(name,"all"))return job(S.led_path,"ambient","{\"action\":\"clear_all\"}",0,0)?-1:0;
  if(!svc_ambient_name(name))return -1;snprintf(args,sizeof args,"{\"action\":\"clear\",\"id\":\"%s\"}",name);return job(S.led_path,"ambient",args,0,0)?-1:0;}
 /* intercom_start(peer IPv4, token 32 hex digits, caller, peer_room): a call another Echo is getting at the same
  * time. Malformed arguments close the client; a busy Echo ignores it (Home Assistant checks the call state first). */
 if(key==INTERCOM_START_KEY){char peer[INET_ADDRSTRLEN+1],token[2*LE_INTERCOM_TOKEN_BYTES+2],room[ROOM_TEXT_MAX+2];uint8_t raw[LE_INTERCOM_TOKEN_BYTES];struct in_addr ip;
  if(count!=4||svc_text(&v[0],peer,sizeof peer)||inet_pton(AF_INET,peer,&ip)!=1||svc_text(&v[1],token,sizeof token)||le_intercom_parse_token(token,raw))return -1;
  if(ep_get_text(v[3].data,v[3].length,4,room,sizeof room))room[0]=0;if(!room_text_ok(room))return -1;
  return intercom_request(peer,token,svc_bool(&v[2]),room);}
 if(key==INTERCOM_END_KEY){if(count)return -1;intercom_hang_up("Home Assistant",1);return 0;}
 /* sleep_timer(minutes 1-720, fade_seconds 0-600): starts or changes the timer; sleep_timer_cancel stops it. */
 if(key==SLEEP_TIMER_KEY){int minutes,fade;if(count!=2||svc_int(&v[0],&minutes)||svc_int(&v[1],&fade)||minutes<1||minutes>LE_SLEEP_MINUTES_MAX||fade<0||fade>LE_SLEEP_FADE_MAX_SECONDS)return -1;
  sleep_timer_set(minutes,fade);return 0;}
 if(key==SLEEP_TIMER_CANCEL_KEY){if(count)return -1;sleep_timer_stop("Home Assistant");return 0;}
 /* set_inbox(count 0-99): notifications waiting in Home Assistant. */
 /* set_spoken_audio(active): an audiobook or podcast is playing; spoken_audio_tick tells ledd. */
 if(key==SPOKEN_AUDIO_KEY){if(count!=1)return -1;S.spoken_audio=svc_bool(&v[0]);return 0;}
 /* install_wake_model / delete_wake_model: malformed arguments close the client, as for every action;
  * a busy or failed install is reported on the Wake model install event instead. */
 if(key==INSTALL_WAKE_MODEL_KEY){char name[LE_WAKE_MODEL_NAME_MAX+2],url[LE_WAKE_MODEL_FETCH_URL_MAX+2],sha[72];static char manifest[WAKE_INSTALL_MANIFEST_MAX+2];
  if(count!=5||svc_text(&v[0],name,sizeof name)||!le_wake_model_name_valid(name)||svc_text(&v[1],manifest,sizeof manifest)||svc_text(&v[2],url,sizeof url)||!le_wake_model_fetch_url_valid(url)||svc_text(&v[3],sha,sizeof sha)||!le_wake_model_fetch_sha256_valid(sha))return -1;
  wake_install_start(name,manifest,url,sha,svc_bool(&v[4]));return 0;}
 if(key==DELETE_WAKE_MODEL_KEY){char name[LE_WAKE_MODEL_NAME_MAX+2];int rc;if(count!=1||svc_text(&v[0],name,sizeof name)||!le_wake_model_name_valid(name))return -1;
  if(!S.wake_paths_ok||!strcmp(name,LE_WAKE_MODEL_STOCK_NAME)||(S.wake_install_pid>0&&!strcmp(name,S.wake_install_name)))return 0;
  rc=le_wake_model_delete(&S.wake_paths,name);fprintf(stderr,"esphomed: delete wake model %s: %s\n",name,rc==LE_WAKE_MODEL_STORE_OK?"removed":rc==LE_WAKE_MODEL_STORE_CONFLICT?"in use, kept":"not removed");
  wake_list_refresh(1);return 0;}
 if(key==INBOX_SET_KEY){int waiting;if(count!=1||svc_int(&v[0],&waiting)||waiting<0||waiting>INBOX_MAX)return -1;if(waiting!=S.inbox_count){S.inbox_count=waiting;status_write();}return 0;}
 return -1;}
/* A set_ring overlay ends after its duration. Only its own owner is stopped, so ledd restores the layer beneath it. */
/* Stop word (no wake word first): waked runs its stop model only while held. esphomed holds it while a reply
 * or announcement plays and renews the hold every 20 s (waked lets one lapse after 60 s); timerd holds it while
 * a timer rings. A send that finds no free job slot is retried on the next tick. */
static void stop_arm_tick(void){int want=S.playing||S.ic_phase>=2;char a[48];if(want==S.stop_armed&&(!want||S.now<S.stop_refresh))return;snprintf(a,sizeof a,"{\"owner\":\"esphome\",\"active\":%s}",want?"true":"false");if(job(S.wake_path,"set_stop",a,0,0))return;S.stop_armed=want;S.stop_refresh=S.now+20000;}
/* "stop" heard: end the reply or announcement quietly (no follow-up), and stop every ringing timer and alarm.
 * Music and pending timers are left alone. The cancel guard keeps the tail of the word from starting a turn. */
static void stop_heard(void){fprintf(stderr,"esphomed: stop word heard\n");if(S.ic_phase>=2)intercom_hang_up("stop word",1);if(S.turn)user_cancel("stop word");(void)job(S.timer_path,"dismiss_all","{}",0,0);}
static void spoken_audio_tick(void){int want=S.spoken_audio;if(want==S.spoken_sent&&(!want||S.now<S.spoken_refresh))return;
 if(job(S.led_path,"set_visualizer_hold",want?"{\"held\":true}":"{\"held\":false}",0,0))return;S.spoken_sent=want;S.spoken_refresh=S.now+60000;}
static void action_ring_tick(void){if(!S.action_ring_end||S.now<S.action_ring_end||led_job_pending())return;S.action_ring_end=0;(void)job(S.led_path,"pattern","{\"name\":\"stop\",\"owner\":\"" SERVICE_RING_OWNER "\"}",0,0);}
static void wifi_read_now(void);
static void hs_list(struct client *c);static void hs_states(struct client *c);static int hs_command(unsigned type,const void *p,size_t n);
static void entities(struct client *c){unsigned char b[768],nested[80];struct ep_writer w={b,sizeof b,0,0};ep_string(&w,1,"media_player");ep_fixed32(&w,2,MEDIA_KEY);ep_string(&w,3,"Media player");ep_uint(&w,8,1);
 /* aioesphomeapi 46.2.0: PAUSE, VOLUME_SET/MUTE, PLAY_MEDIA, STOP, PLAY, BROWSE_MEDIA, MEDIA_ANNOUNCE.
  * Home Assistant takes these flags as they are, so without BROWSE_MEDIA its media player dialog has no
  * "Browse media" button. Browsing is Home Assistant's own (media sources filtered to the formats below);
  * the pick arrives as an ordinary play_media URL. */
 ep_uint(&w,11,(1U<<0)|(1U<<2)|(1U<<3)|(1U<<9)|(1U<<12)|(1U<<14)|(1U<<17)|(1U<<20));
 for(unsigned i=0;i<3;i++){struct ep_writer n={nested,sizeof nested,0,0};ep_string(&n,1,i==1?"wav":"mp3");ep_uint(&n,2,48000);ep_uint(&n,3,i==1?1:2);ep_uint(&n,4,i?1:0);if(i==1)ep_uint(&n,5,2);ep_bytes(&w,9,n.data,n.length);}(void)send_writer(c,63,&w);
 w.length=0;ep_string(&w,1,"microphone_mute");ep_fixed32(&w,2,MUTE_KEY);ep_string(&w,3,"Microphone mute");ep_string(&w,5,"mdi:microphone-off");(void)send_writer(c,17,&w);
 w.length=0;ep_string(&w,1,"cancel_request");ep_fixed32(&w,2,CANCEL_KEY);ep_string(&w,3,"Cancel request");ep_string(&w,5,"mdi:close-circle-outline");(void)send_writer(c,61,&w);
 /* Number: min 0, max 100, step 1, config category, %, slider. Follows the master volume until set; the web UI can return it to following. */
 {float lo=0,hi=100,step=1;uint32_t bits;w.length=0;ep_string(&w,1,"reply_volume");ep_fixed32(&w,2,REPLY_KEY);ep_string(&w,3,"Reply volume");ep_string(&w,5,"mdi:account-voice");
 memcpy(&bits,&lo,4);ep_fixed32(&w,6,bits);memcpy(&bits,&hi,4);ep_fixed32(&w,7,bits);memcpy(&bits,&step,4);ep_fixed32(&w,8,bits);ep_uint(&w,10,1);ep_string(&w,11,"%");ep_uint(&w,12,2);(void)send_writer(c,49,&w);}
 /* Settings (#396), config category: wake word on/off (ListEntitiesSwitchResponse) ... */
 w.length=0;ep_string(&w,1,"wake_word");ep_fixed32(&w,2,WAKE_SWITCH_KEY);ep_string(&w,3,"Wake word");ep_string(&w,5,"mdi:account-voice");ep_uint(&w,8,1);(void)send_writer(c,17,&w);
 w.length=0;ep_string(&w,1,"voice_sounds");ep_fixed32(&w,2,SOUNDS_SWITCH_KEY);ep_string(&w,3,"Voice sounds");ep_string(&w,5,"mdi:bell-ring-outline");ep_uint(&w,8,1);(void)send_writer(c,17,&w);
 w.length=0;ep_string(&w,1,"whisper_replies");ep_fixed32(&w,2,WHISPER_SWITCH_KEY);ep_string(&w,3,"Whisper replies");ep_string(&w,5,"mdi:account-voice-off");ep_uint(&w,8,1);(void)send_writer(c,17,&w);
 /* ... and the 0-100 numbers (ListEntitiesNumberResponse: min 8, max 9, step 10, unit 11). */
 for(unsigned i=0;i<NELEM(setting_numbers);i++){w.length=0;ep_string(&w,1,setting_numbers[i].id);ep_fixed32(&w,2,setting_numbers[i].key);ep_string(&w,3,setting_numbers[i].label);ep_string(&w,5,setting_numbers[i].icon);put_float(&w,6,0.0f);put_float(&w,7,100.0f);put_float(&w,8,1.0f);ep_uint(&w,10,1);if(setting_numbers[i].unit[0])ep_string(&w,11,setting_numbers[i].unit);ep_uint(&w,12,2);(void)send_writer(c,49,&w);}
 /* ListEntitiesEventResponse, one per button: the gesture is the event type. */
 for(unsigned i=0;i<BUTTON_COUNT;i++){w.length=0;ep_string(&w,1,button_ids[i]);ep_fixed32(&w,2,BUTTON_KEY_BASE+i);ep_string(&w,3,button_labels[i]);for(unsigned g=0;g<GESTURE_COUNT;g++)ep_string(&w,9,gesture_ids[g]);(void)send_writer(c,EVENT_LIST_TYPE,&w);}
 /* Activity entities (#393): one event entity each, event types listed as field 9. */
 for(unsigned i=0;i<NELEM(activity_entities);i++){w.length=0;ep_string(&w,1,activity_entities[i].id);ep_fixed32(&w,2,activity_entities[i].key);ep_string(&w,3,activity_entities[i].label);for(unsigned t=0;t<activity_entities[i].count;t++)ep_string(&w,9,activity_entities[i].types[t]);(void)send_writer(c,EVENT_LIST_TYPE,&w);}
 if(S.sound_events){w.length=0;ep_string(&w,1,"sound");ep_fixed32(&w,2,SOUND_KEY);ep_string(&w,3,"Sound");ep_string(&w,5,"mdi:waveform");for(unsigned k=0;k<NELEM(sound_events);k++)ep_string(&w,9,sound_events[k]);(void)send_writer(c,EVENT_LIST_TYPE,&w);}
 /* Knock commands: one event entity, only while knock_commands is on. */
 if(S.knock_commands){w.length=0;ep_string(&w,1,"knock");ep_fixed32(&w,2,KNOCK_KEY);ep_string(&w,3,"Knock");ep_string(&w,5,"mdi:gesture-tap");for(unsigned k=0;k<NELEM(knock_events);k++)ep_string(&w,9,knock_events[k]);(void)send_writer(c,EVENT_LIST_TYPE,&w);}
 /* ListEntitiesLightResponse (#395): the LED ring, RGB (colour mode 35) with brightness, one effect per ledd overlay kind. */
 w.length=0;ep_string(&w,1,"led_ring");ep_fixed32(&w,2,LED_RING_KEY);ep_string(&w,3,"LED ring");ep_uint(&w,12,35);for(unsigned e=0;e<NELEM(led_effects);e++)ep_string(&w,11,led_effects[e]);ep_string(&w,14,"mdi:led-strip-variant");(void)send_writer(c,15,&w);c->led_light=1;
 /* ListEntitiesSensorResponse: lx, illuminance, STATE_CLASS_MEASUREMENT; only when the board has a sensor. */
 if(S.light_path[0]){c->light=1;w.length=0;ep_string(&w,1,"illuminance");ep_fixed32(&w,2,LIGHT_KEY);ep_string(&w,3,"Illuminance");ep_string(&w,6,"lx");ep_uint(&w,7,0);ep_string(&w,9,"illuminance");ep_uint(&w,10,1);(void)send_writer(c,16,&w);}
 /* ListEntitiesSensorResponse (#399): room level in dBFS, one decimal, measurement; only when the owner opts in. */
 if(S.sound_activity_sensor){c->activity=1;w.length=0;ep_string(&w,1,"sound_activity");ep_fixed32(&w,2,SOUND_ACTIVITY_KEY);ep_string(&w,3,"Sound activity");ep_string(&w,5,"sound");ep_string(&w,8,"mdi:waveform");(void)send_writer(c,12,&w);
  w.length=0;ep_string(&w,1,"restlessness");ep_fixed32(&w,2,RESTLESSNESS_KEY);ep_string(&w,3,"Restlessness");ep_string(&w,5,"mdi:bed-clock");ep_string(&w,6,"%");ep_uint(&w,7,0);ep_uint(&w,10,1);(void)send_writer(c,16,&w);}
 if(S.room_level_sensor){c->level=1;w.length=0;ep_string(&w,1,"room_level");ep_fixed32(&w,2,LEVEL_KEY);ep_string(&w,3,"Room level");ep_string(&w,5,"mdi:ear-hearing");ep_string(&w,6,"dBFS");ep_uint(&w,7,1);ep_uint(&w,10,1);(void)send_writer(c,16,&w);}
 if(S.voice_sensor){c->voice=1;w.length=0;ep_string(&w,1,"voice_heard");ep_fixed32(&w,2,VOICE_HEARD_KEY);ep_string(&w,3,"Voice heard");ep_string(&w,5,"sound");ep_string(&w,8,"mdi:account-voice");(void)send_writer(c,12,&w);}
 /* ListEntitiesTextSensorResponse (#398): last wake word; transcript and reply only with speech text on. */
 c->text_speech=S.speech_text;w.length=0;ep_string(&w,1,"last_wake_word");ep_fixed32(&w,2,TEXT_WAKE_KEY);ep_string(&w,3,"Last wake word");ep_string(&w,5,"mdi:account-voice");(void)send_writer(c,TEXT_LIST_TYPE,&w);
 if(S.speech_text){w.length=0;ep_string(&w,1,"last_transcript");ep_fixed32(&w,2,TEXT_TRANSCRIPT_KEY);ep_string(&w,3,"Last transcript");ep_string(&w,5,"mdi:microphone-message");(void)send_writer(c,TEXT_LIST_TYPE,&w);
  w.length=0;ep_string(&w,1,"last_reply");ep_fixed32(&w,2,TEXT_REPLY_KEY);ep_string(&w,3,"Last reply");ep_string(&w,5,"mdi:message-reply-text");(void)send_writer(c,TEXT_LIST_TYPE,&w);}
 /* ListEntitiesButtonResponse: stop whatever alarm or timer is ringing. */
 w.length=0;ep_string(&w,1,"stop_ringing");ep_fixed32(&w,2,STOP_RINGING_KEY);ep_string(&w,3,"Stop alarms and timers");ep_string(&w,5,"mdi:alarm-off");(void)send_writer(c,61,&w);
 /* ListEntitiesSensorResponse: Wi-Fi signal in dBm, signal_strength, measurement, diagnostic (13=2), listed while a wireless interface is up. */
 /* ListEntitiesUpdateResponse: firmware, device class firmware, config category, only with the updater installed. */
 if(update_available()){c->update=1;w.length=0;ep_string(&w,1,"firmware");ep_fixed32(&w,2,UPDATE_KEY);ep_string(&w,3,"Firmware");ep_uint(&w,7,1);ep_string(&w,8,"firmware");(void)send_writer(c,116,&w);}
 wifi_read_now();if(S.wifi_dbm!=WIFI_NONE){c->wifi=1;w.length=0;ep_string(&w,1,"wifi_signal");ep_fixed32(&w,2,WIFI_SIGNAL_KEY);ep_string(&w,3,"Wi-Fi signal");ep_string(&w,6,"dBm");ep_uint(&w,7,0);ep_string(&w,9,"signal_strength");ep_uint(&w,10,1);ep_uint(&w,13,2);(void)send_writer(c,16,&w);}
 /* Room EQ: switch (config category) and the filter list as a diagnostic text sensor. */
 w.length=0;ep_string(&w,1,"room_eq");ep_fixed32(&w,2,ROOM_EQ_SWITCH_KEY);ep_string(&w,3,"Room EQ");ep_string(&w,5,"mdi:tune-vertical");ep_uint(&w,8,1);(void)send_writer(c,17,&w);
 w.length=0;ep_string(&w,1,"room_eq_filters");ep_fixed32(&w,2,ROOM_EQ_TEXT_KEY);ep_string(&w,3,"Room EQ filters");ep_string(&w,5,"mdi:sine-wave");ep_uint(&w,7,2);(void)send_writer(c,TEXT_LIST_TYPE,&w);
 /* ListEntitiesTextResponse: the room, config category, 0-48 bytes, plain text mode. */
 w.length=0;ep_string(&w,1,"room");ep_fixed32(&w,2,ROOM_TEXT_KEY);ep_string(&w,3,"Room");ep_string(&w,5,"mdi:floor-plan");ep_uint(&w,7,1);ep_uint(&w,8,0);ep_uint(&w,9,ROOM_TEXT_MAX);(void)send_writer(c,TEXT_ENTITY_LIST_TYPE,&w);
 /* Do not disturb: the mode is a main switch; its settings are config entities (category 1). */
 w.length=0;ep_string(&w,1,"do_not_disturb");ep_fixed32(&w,2,DND_SWITCH_KEY);ep_string(&w,3,"Do not disturb");ep_string(&w,5,"mdi:minus-circle");(void)send_writer(c,17,&w);
 w.length=0;ep_string(&w,1,"do_not_disturb_schedule");ep_fixed32(&w,2,DND_SCHEDULE_KEY);ep_string(&w,3,"Do not disturb schedule");ep_string(&w,5,"mdi:calendar-clock");ep_uint(&w,8,1);(void)send_writer(c,17,&w);
 w.length=0;ep_string(&w,1,"do_not_disturb_start");ep_fixed32(&w,2,DND_START_KEY);ep_string(&w,3,"Do not disturb start");ep_string(&w,5,"mdi:weather-night");ep_uint(&w,7,1);(void)send_writer(c,103,&w);
 w.length=0;ep_string(&w,1,"do_not_disturb_end");ep_fixed32(&w,2,DND_END_KEY);ep_string(&w,3,"Do not disturb end");ep_string(&w,5,"mdi:weather-sunny");ep_uint(&w,7,1);(void)send_writer(c,103,&w);
 w.length=0;ep_string(&w,1,"do_not_disturb_ring");ep_fixed32(&w,2,DND_RING_KEY);ep_string(&w,3,"Ring while quiet");ep_string(&w,5,"mdi:led-strip-variant");for(unsigned i=0;i<3;i++)ep_string(&w,6,dnd_ring_labels[i]);ep_uint(&w,8,1);(void)send_writer(c,52,&w);
 w.length=0;ep_string(&w,1,"do_not_disturb_brightness");ep_fixed32(&w,2,DND_BRIGHTNESS_KEY);ep_string(&w,3,"Quiet brightness");ep_string(&w,5,"mdi:brightness-4");put_float(&w,6,0.0f);put_float(&w,7,100.0f);put_float(&w,8,1.0f);ep_uint(&w,10,1);ep_string(&w,11,"%");ep_uint(&w,12,2);(void)send_writer(c,49,&w);
 /* ListEntitiesTextSensorResponse: the intercom call state, idle, calling or connected. */
 w.length=0;ep_string(&w,1,"intercom");ep_fixed32(&w,2,INTERCOM_STATE_KEY);ep_string(&w,3,"Intercom");ep_string(&w,5,"mdi:phone-in-talk");(void)send_writer(c,TEXT_LIST_TYPE,&w);
 /* Sleep timer: minutes left (sensor, min, no decimals) and the ended event. */
 w.length=0;ep_string(&w,1,"sleep_timer");ep_fixed32(&w,2,SLEEP_TIMER_SENSOR_KEY);ep_string(&w,3,"Sleep timer");ep_string(&w,5,"mdi:sleep");ep_string(&w,6,"min");ep_uint(&w,7,0);(void)send_writer(c,16,&w);
 w.length=0;ep_string(&w,1,"sleep_timer_ended");ep_fixed32(&w,2,SLEEP_TIMER_EVENT_KEY);ep_string(&w,3,"Sleep timer ended");ep_string(&w,5,"mdi:sleep");ep_string(&w,9,"finished");ep_string(&w,9,"cancelled");(void)send_writer(c,EVENT_LIST_TYPE,&w);
 /* Inbox: a short Action press asked for the waiting notifications. */
 w.length=0;ep_string(&w,1,"inbox");ep_fixed32(&w,2,INBOX_EVENT_KEY);ep_string(&w,3,"Inbox");ep_string(&w,5,"mdi:inbox-arrow-down");ep_string(&w,9,"read");(void)send_writer(c,EVENT_LIST_TYPE,&w);
 w.length=0;ep_string(&w,1,"wake_model_install");ep_fixed32(&w,2,WAKE_MODEL_EVENT_KEY);ep_string(&w,3,"Wake model install");ep_string(&w,5,"mdi:account-voice");ep_uint(&w,7,2);ep_string(&w,9,"installed");ep_string(&w,9,"failed");(void)send_writer(c,EVENT_LIST_TYPE,&w);
 /* ListEntitiesServicesResponse (#397): the user-defined actions, before ListEntitiesDone. */
 /* Household settings (keys 200-237), config category: esphomed_household.inc. */
 hs_list(c);
 /* Device name (key 242): ha-libreecho sends the name given in Home Assistant. */
 {unsigned char nb[160];struct ep_writer w={nb,sizeof nb,0,0};w.length=0;ep_string(&w,1,"device_name");ep_fixed32(&w,2,NAME_TEXT_KEY);ep_string(&w,3,"Device name");ep_string(&w,5,"mdi:rename");ep_uint(&w,7,1);ep_uint(&w,8,0);ep_uint(&w,9,NAME_TEXT_MAX);(void)send_writer(c,TEXT_ENTITY_LIST_TYPE,&w);}
 alarm_list_entities(c);
 services_list(c);
 (void)send_msg(c,19,NULL,0);
}
/* ---- Wake model selection (owner-staged models, shared with the web API) ---- */
static int config_set_string(const char *field,const char *value);
static void node_name_set(const char *hostname);
static void wake_list_add(const char *id, const char *phrase){
 if(S.wake_list_count>=WAKE_MODELS_MAX)return;
 snprintf(S.wake_list[S.wake_list_count].id,sizeof S.wake_list[0].id,"%s",id);
 snprintf(S.wake_list[S.wake_list_count].phrase,sizeof S.wake_list[0].phrase,"%s",phrase);
 ++S.wake_list_count;
}
static void wake_list_seen(const struct le_wake_model_entry *e,void *opaque){char folder[400],phrase[64],model[LE_WAKE_MODEL_NAME_MAX];(void)opaque;
 if(!e->valid)return;
 snprintf(folder,sizeof folder,"%s/%s",S.wake_paths.models,e->name);
 if(le_wake_model_label(folder,phrase,sizeof phrase,model,sizeof model)<0)return;
 wake_list_add(e->name,phrase);
}
/* Stock first, then every committed folder that still passes the graph check.
 * The scan is the same one the web API lists, so both surfaces agree. */
static void wake_list_refresh(int force){uint64_t now=now_ms();
 if(!S.wake_paths_ok)return;
 if(!force&&S.wake_list_at&&now<S.wake_list_at+WAKE_LIST_TTL_MS)return;
 S.wake_list_count=0;
 wake_list_add(LE_WAKE_MODEL_STOCK_NAME,LE_WAKE_MODEL_STOCK_PHRASE);
 (void)le_wake_model_scan(&S.wake_paths,wake_list_seen,NULL);
 S.wake_list_at=now;
}
static int wake_list_has(const char *id){
 if(!strcmp(id,LE_WAKE_MODEL_STOCK_NAME))return 1;
 for(unsigned i=0;i<S.wake_list_count;i++)if(!strcmp(S.wake_list[i].id,id))return 1;
 return 0;
}
static int wake_set_current(const char *id){char folder[400],model[LE_WAKE_MODEL_NAME_MAX];
 if(!strcmp(id,LE_WAKE_MODEL_STOCK_NAME))snprintf(S.wake_phrase,sizeof S.wake_phrase,"%s",LE_WAKE_MODEL_STOCK_PHRASE);
 else{
  snprintf(folder,sizeof folder,"%s/%s",S.wake_paths.models,id);
  if(le_wake_model_label(folder,S.wake_phrase,sizeof S.wake_phrase,model,sizeof model)<0)return -1;
 }
 snprintf(S.wake_model,sizeof S.wake_model,"%s",id);
 return 0;
}
static int wake_restart_start(void);
static void wake_restart_tick(void){
 int status;pid_t r;
 if(wake_restart_pid<=0)return;
 r=waitpid(wake_restart_pid,&status,WNOHANG);
 if(r==0){
  /* A wedged init script must not pin the guard forever. */
  if(wake_restart_deadline&&now_ms()>wake_restart_deadline){
   (void)kill(-wake_restart_pid,SIGKILL);(void)kill(wake_restart_pid,SIGKILL);
  }
  return;
 }
 wake_restart_pid=-1;wake_restart_deadline=0;
 if(wake_restart_again){wake_restart_again=0;(void)wake_restart_start();}
}
/* The init script applies the selection file at start. Its restart bounces
 * micd too: waked is micd's only stream consumer and micd offers the stream
 * once, so a waked restarted alone fails with a protocol error. */
static int wake_restart_start(void){
 const char *argv[3];pid_t child;
 if(!S.wake_init_path||!S.wake_init_path[0])return -1;
 if(wake_restart_pid>0){wake_restart_again=1;return 0;}
 child=fork();
 if(child==0){(void)setpgid(0,0);argv[0]=S.wake_init_path;argv[1]="restart";argv[2]=NULL;
  _exit(le_service_command(S.wake_init_path,argv)?1:0);}
 if(child<0)return -1;
 wake_restart_pid=child;wake_restart_deadline=now_ms()+45000;
 return 0;
}
/* Selection file first: it is what the init script and waked read, and the
 * web API writes it through the same le_wake_model_select. The config field
 * mirrors it for Home Assistant; the two surfaces never disagree on restart. */
static int wake_apply(const char *id){
 int stock=!strcmp(id,LE_WAKE_MODEL_STOCK_NAME);
 int changed;
 if(!S.wake_paths_ok)return -1;
 if(!stock&&!wake_list_has(id))return -1;
 changed=S.active_wake?strcmp(id,S.wake_model)!=0:1;
 if(le_wake_model_select(&S.wake_paths,stock?NULL:id)!=LE_WAKE_MODEL_STORE_OK)return -1;
 if(wake_set_current(id))return -1;
 if(config_set_string("esphome_active_wake_word",id)<0)return -1;
 S.active_wake=1;
 wake_list_refresh(1);
 if(changed&&wake_restart_start()<0)fprintf(stderr,"esphomed: wake service restart could not be started\n");
 return 0;
}
/* install_wake_model: one install at a time, in a child so a slow trainer never stalls the API. The child's
 * exit says how it went (0 installed, 1 already there, 2 refused or failed); its reason goes to the log. */
static void wake_install_start(const char *name,const char *manifest,const char *url,const char *sha,int select){
 pid_t child;
 if(!S.wake_paths_ok){event_send(WAKE_MODEL_EVENT_KEY,"failed");return;}
 if(S.wake_install_pid>0){fprintf(stderr,"esphomed: wake model install refused: one is already running\n");event_send(WAKE_MODEL_EVENT_KEY,"failed");return;}
 child=fork();
 if(child<0){event_send(WAKE_MODEL_EVENT_KEY,"failed");return;}
 if(child==0){char reason[200];int rc;(void)setpgid(0,0);
  rc=le_wake_model_fetch_install(&S.wake_paths,name,manifest,url,sha,getenv("LIBREECHO_WAKE_FETCH_CURL"),reason,sizeof reason);
  if(rc==LE_WAKE_MODEL_STORE_OK)_exit(0);
  if(rc==LE_WAKE_MODEL_STORE_CONFLICT)_exit(1);
  fprintf(stderr,"esphomed: wake model %s not installed: %s\n",name,reason[0]?reason:"error");_exit(2);}
 snprintf(S.wake_install_name,sizeof S.wake_install_name,"%s",name);
 S.wake_install_select=select;S.wake_install_pid=child;S.wake_install_deadline=now_ms()+WAKE_INSTALL_LIMIT_MS;
 fprintf(stderr,"esphomed: installing wake model %s from Home Assistant\n",name);}
static void wake_install_tick(void){int status,ok;pid_t r;
 if(S.wake_install_pid<=0)return;
 r=waitpid(S.wake_install_pid,&status,WNOHANG);
 if(r==0){if(now_ms()>S.wake_install_deadline){(void)kill(-S.wake_install_pid,SIGKILL);(void)kill(S.wake_install_pid,SIGKILL);}return;}
 S.wake_install_pid=-1;
 ok=r>0&&WIFEXITED(status)&&(WEXITSTATUS(status)==0||WEXITSTATUS(status)==1);
 wake_list_refresh(1);
 if(ok&&S.wake_install_select&&wake_apply(S.wake_install_name)<0){fprintf(stderr,"esphomed: wake model %s installed but could not be selected\n",S.wake_install_name);ok=0;}
 if(ok)fprintf(stderr,"esphomed: wake model %s installed%s\n",S.wake_install_name,S.wake_install_select?" and selected":"");
 event_send(WAKE_MODEL_EVENT_KEY,ok?"installed":"failed");}
static void configuration(struct client *c){unsigned char b[8192],x[256];struct ep_writer w={b,sizeof b,0,0},n={x,sizeof x,0,0};wake_list_refresh(0);
 for(unsigned i=0;i<S.wake_list_count;i++){n.length=0;ep_string(&n,1,S.wake_list[i].id);ep_string(&n,2,S.wake_list[i].phrase);ep_string(&n,3,"en");ep_bytes(&w,1,x,n.length);}
 if(S.active_wake)ep_string(&w,2,S.wake_model);ep_uint(&w,3,1);(void)send_writer(c,122,&w);}
/* Preserve all unrelated fields; only replace a validated top-level string or
 * insert before the closing brace. config_store enforces 0600 + fsync/rename. */
static char *top_field(char *json,const char *needle){int depth=0;size_t len=strlen(needle);for(char *q=json;*q;q++){
 if(*q=='{'||*q=='['){depth++;continue;}if(*q=='}'||*q==']'){depth--;continue;}if(*q!='"')continue;
 char *start=q,*end=q+1;while(*end){if(*end=='\\'){if(!end[1])return NULL;end+=2;}else if(*end=='"')break;else end++;}if(!*end)return NULL;
 char *colon=end+1;while(isspace((unsigned char)*colon))colon++;if(depth==1&&*colon==':'&&(size_t)(end-start+1)==len&&!memcmp(start,needle,len))return start;q=end;
 }return NULL;}
static int config_set_string(const char *field,const char *value){char old[16384],out[16384],needle[128],escaped[512];int n=config_read(S.config_path,old,sizeof old);if(n<0||!json_valid_object(old,(size_t)n)||json_duplicate_key(old,(size_t)n,field))return -1;
 json_escape(escaped,sizeof escaped,value);snprintf(needle,sizeof needle,"\"%s\"",field);char *start=top_field(old,needle),*end;size_t prefix;
 if(start){/* Locate exactly the top-level field, rejecting ambiguous nesting. */
 char test[512];if(json_get_string_top_level(old,field,test,sizeof test)<=0)return -1;start=strchr(start+strlen(needle),':');if(!start)return -1;start++;while(isspace((unsigned char)*start))start++;if(*start!='\"')return -1;end=start+1;while(*end){if(*end=='\\'){if(!end[1])return -1;end+=2;}else if(*end=='\"'){end++;break;}else end++;}if(end[-1]!='\"')return -1;prefix=(size_t)(start-old);
 int z=snprintf(out,sizeof out,"%.*s\"%s\"%s",(int)prefix,old,escaped,end);if(z<0||(size_t)z>=sizeof out)return -1;return config_write_atomic(S.config_path,out,(size_t)z);
 }
 end=old+n;while(end>old&&isspace((unsigned char)end[-1]))end--;if(end==old||end[-1]!='}')return -1;prefix=(size_t)(end-old-1);char *q=old+1;while(isspace((unsigned char)*q))q++;int z=snprintf(out,sizeof out,"%.*s%s\"%s\":\"%s\"}\n",(int)prefix,old,*q=='}'?"":",",field,escaped);if(z<0||(size_t)z>=sizeof out)return -1;return config_write_atomic(S.config_path,out,(size_t)z);
}
/* Integer twin of config_set_string (#396): replaces an existing top-level number or inserts one.
 * The document is validated first; only a digit run may be replaced, so a string is never overwritten. */
static int config_set_int(const char *field,int value){char old[16384],out[16384],needle[128],num[16];int n=config_read(S.config_path,old,sizeof old);if(n<0||!json_valid_object(old,(size_t)n)||json_duplicate_key(old,(size_t)n,field))return -1;
 snprintf(num,sizeof num,"%d",value);snprintf(needle,sizeof needle,"\"%s\"",field);char *start=top_field(old,needle),*end;size_t prefix;
 if(start){char *colon=strchr(start+strlen(needle),':');if(!colon)return -1;char *v=colon+1;while(isspace((unsigned char)*v))v++;end=v;while(*end&&*end!=','&&*end!='}'&&!isspace((unsigned char)*end)){if(!isdigit((unsigned char)*end)&&*end!='-')return -1;end++;}if(end==v)return -1;prefix=(size_t)(v-old);
 int z=snprintf(out,sizeof out,"%.*s%s%s",(int)prefix,old,num,end);if(z<0||(size_t)z>=sizeof out)return -1;return config_write_atomic(S.config_path,out,(size_t)z);
 }
 end=old+n;while(end>old&&isspace((unsigned char)end[-1]))end--;if(end==old||end[-1]!='}')return -1;prefix=(size_t)(end-old-1);char *q=old+1;while(isspace((unsigned char)*q))q++;
 int z=snprintf(out,sizeof out,"%.*s%s\"%s\":%s}\n",(int)prefix,old,*q=='}'?"":",",field,num);if(z<0||(size_t)z>=sizeof out)return -1;return config_write_atomic(S.config_path,out,(size_t)z);
}
/* Boolean twin (voice_sounds): replaces an existing top-level true/false or inserts one; any other value is refused. */
static int config_set_bool(const char *field,int value){char old[16384],out[16384],needle[128];const char *tok=value?"true":"false";int n=config_read(S.config_path,old,sizeof old);if(n<0||!json_valid_object(old,(size_t)n)||json_duplicate_key(old,(size_t)n,field))return -1;
 snprintf(needle,sizeof needle,"\"%s\"",field);char *start=top_field(old,needle),*end;size_t prefix;
 if(start){char *colon=strchr(start+strlen(needle),':');if(!colon)return -1;char *v=colon+1;while(isspace((unsigned char)*v))v++;if(!strncmp(v,"true",4))end=v+4;else if(!strncmp(v,"false",5))end=v+5;else return -1;prefix=(size_t)(v-old);
 int z=snprintf(out,sizeof out,"%.*s%s%s",(int)prefix,old,tok,end);if(z<0||(size_t)z>=sizeof out)return -1;return config_write_atomic(S.config_path,out,(size_t)z);}
 end=old+n;while(end>old&&isspace((unsigned char)end[-1]))end--;if(end==old||end[-1]!='}')return -1;prefix=(size_t)(end-old-1);char *q=old+1;while(isspace((unsigned char)*q))q++;
 int z=snprintf(out,sizeof out,"%.*s%s\"%s\":%s}\n",(int)prefix,old,*q=='}'?"":",",field,tok);if(z<0||(size_t)z>=sizeof out)return -1;return config_write_atomic(S.config_path,out,(size_t)z);
}
static int provision(struct client *c,const void *p,size_t n){struct ep_reader r;struct ep_field f;unsigned char key[32],b[8];char base64[45];size_t z;int found=0,ok=0;ep_reader_init(&r,p,n);while(ep_next(&r,&f)>0)if(f.number==1){if(found++||f.wire!=2||f.length!=32)return -1;memcpy(key,f.data,32);}if(!found)return -1;
 if(c->mode==1&&!mbedtls_base64_encode((unsigned char*)base64,sizeof base64,&z,key,32)&&z==44){base64[z]=0;if(config_set_string("esphome_noise_key",base64)==0){memcpy(S.psk,key,32);S.provisioned=1;ok=1;}}
 struct ep_writer w={b,sizeof b,0,0};ep_uint(&w,1,ok);int rc=send_writer(c,125,&w);mbedtls_platform_zeroize(key,sizeof key);mbedtls_platform_zeroize(base64,sizeof base64);if(ok){/* current encrypted session can read its ack; all sessions reconnect */for(unsigned i=0;i<CLIENTS;i++)if(S.clients[i].fd>=0)S.clients[i].closing=1;}return rc;
}
static int event_data(const void *p,size_t n,const char *name,char *out,size_t cap){struct ep_reader r;struct ep_field f;unsigned count=0;ep_reader_init(&r,p,n);out[0]=0;while(ep_next(&r,&f)>0)if(f.number==2&&f.wire==2){char k[64],v[1024];if(++count>32||valid_proto(f.data,f.length)||ep_get_text(f.data,f.length,1,k,sizeof k)||ep_get_text(f.data,f.length,2,v,sizeof v))return -1;if(!strcmp(k,name)){if(strlen(v)>=cap)return -1;memcpy(out,v,strlen(v)+1);return 1;}}return r.error?-1:0;}
static void voice_event(const void *p,size_t n){unsigned event=(unsigned)ep_get_uint(p,n,1,0);char v[1024];if(!S.turn)return;
 if(event_data(p,n,"url",v,sizeof v)<0){cancel_turn("bad_event");return;}if(v[0])snprintf(S.tts_url,sizeof S.tts_url,"%s",v);
 /* Speech text (#398): STT_END carries the transcript, TTS_START the reply text. Published only with the owner setting. */
 if(S.speech_text&&(event==4||event==7)){char t[TEXT_VALUE_MAX];if(event_data(p,n,"text",t,sizeof t)>0)text_set(event==4?TEXT_TRANSCRIPT_KEY:TEXT_REPLY_KEY,t);}
 /* An unanswered follow-up comes back as stt-no-text-recognized: end it quietly, no red flash or error sound. */
 if(event==0){char code[64];if(S.followup&&event_data(p,n,"code",code,sizeof code)>0&&!strcmp(code,"stt-no-text-recognized")){cancel_turn("no_reply");return;}
  if(S.server_turn&&!S.server_heard){size_t k=0;if(event_data(p,n,"code",code,sizeof code)<=0)snprintf(code,sizeof code,"unknown");for(size_t i=0;code[i]&&k+1<sizeof S.server_error;i++)if(isalnum((unsigned char)code[i])||code[i]=='-'||code[i]=='_')S.server_error[k++]=code[i];S.server_error[k]=0;
   if(++S.server_fails==SERVER_FALLBACK_FAILS)fprintf(stderr,"esphomed: Home Assistant rejected the wake word stream (%s); the device's own wake word is used until it works again\n",S.server_error);}
  cancel_turn("ha_error");return;}if(event==12)capture_end();if(event==3||event==10){S.server_heard=1;if(S.server_turn){S.server_fails=0;S.server_error[0]=0;}}
 /* Server-side wake: HA's wake engine, not the continuous stream, starts the turn (WAKE_WORD_END). */
 /* STT_VAD_START: speech began, so a follow-up keeps listening for as long as it takes. */
 if(event==11)S.followup_deadline=0;
 /* WAKE_WORD_END in server-wake mode: Home Assistant heard the wake word on the stream. */
 if(event==10&&S.server_turn){profile("listening");earcon(0);}
 if(event==6){if(event_data(p,n,"conversation_id",S.conversation,sizeof S.conversation)<0){cancel_turn("bad_event");return;}if(event_data(p,n,"continue_conversation",v,sizeof v)<0){cancel_turn("bad_event");return;}S.continue_turn=!strcmp(v,"1");}
 if(event==100){if(event_data(p,n,"tts_start_streaming",v,sizeof v)<0){cancel_turn("bad_event");return;}S.early_tts=!strcmp(v,"1");}
 if((event==100&&S.early_tts)||event==8){capture_end();if(!S.playing&&!S.tts_done&&S.tts_url[0]){event_send(ACTIVITY_VOICE_KEY,"replying");if(playback_start(S.tts_url)<0){(void)announce_done(0);cancel_turn("playback_error");return;}}}
 /* RUN_END with nothing playing ends the turn. Home Assistant names the reply URL at RUN_START, so a
  * stored URL does not mean a reply is coming: playback starts at TTS_END or the streaming hint, both
  * before RUN_END. A run with no TTS stage ("never mind") therefore ends here, not at the turn limit (#541). */
 if(event==2){S.run_end=1;if(!S.playing){capture_end();completed();}}
}
/*
 * Time zone from Home Assistant (#371). Like an ESPHome `time: platform:
 * homeassistant`, ask the client for the time (GetTimeRequest 36); HA answers
 * with GetTimeResponse 37 whose field 2 is its configured zone as a POSIX
 * string. Only when the owner chose "Follow Home Assistant" in Device
 * settings (timezone_source in web-config.json, read fresh so no reload is
 * needed) is it stored as "timezone"; the daemons that render local time
 * pick that up live and the initramfs exports it at the next boot. An empty,
 * oversized or unusable zone is ignored, never a reason to drop the client.
 */
#define TIME_REQUEST_INTERVAL_MS 3600000U
static void time_request(struct client *c){c->time_at=S.now+TIME_REQUEST_INTERVAL_MS;(void)send_msg(c,36,NULL,0);}
static void time_response(const void *p,size_t n){char raw[96],tz[64],current[64],source[24],b[16384];int len;
 if(ep_get_text(p,n,2,raw,sizeof raw)||!raw[0])return;len=config_read(S.config_path,b,sizeof b);if(len<0||!json_valid_object(b,(size_t)len))return;
 if(json_get_string_top_level(b,"timezone_source",source,sizeof source)!=1||strcmp(source,"home_assistant"))return;
 if(le_timezone_normalize(raw,tz,sizeof tz)){fprintf(stderr,"esphomed: ignoring unusable Home Assistant time zone\n");return;}
 if(json_get_string_top_level(b,"timezone",current,sizeof current)==1&&!strcmp(current,tz))return;
 if(config_set_string("timezone",tz)||config_set_string("timezone_name",""))fprintf(stderr,"esphomed: Home Assistant time zone could not be saved\n");
 else fprintf(stderr,"esphomed: time zone set from Home Assistant: %s\n",tz);}
/* Room text entity: the web UI writes web-config.json, so pick its change up on the settings poll. */
static void room_poll(void){char b[16384],room[64];int n=config_read(S.config_path,b,sizeof b);if(n<0||!json_valid_object(b,(size_t)n))return;
 if(json_get_string_top_level(b,"room",room,sizeof room)!=1)room[0]=0;if(!room_text_ok(room)||!strcmp(room,S.room))return;memcpy(S.room,room,strlen(room)+1);room_publish();}
/* TextCommandRequest for the room. A value the web API would refuse is not saved, and every client is sent
 * the room actually held so Home Assistant shows it again; a bad value is never a reason to drop the client. */
/* A name from Home Assistant ("Enrie's office echo") becomes the hostname
 * enries-office-echo: applied live, saved for the web daemon to restore at
 * boot, and taken up as the ESPHome name at once. --name pins the name. */
static int name_command(const void *p,size_t n){char raw[160],host[NAME_TEXT_MAX+1];
 if(!ep_get_text(p,n,2,raw,sizeof raw)&&!S.name_pinned&&!le_hostname_slug(raw,host,sizeof host)&&strcmp(host,S.hostname)){
  {int fd=open(S.hostname_path[0]?S.hostname_path:"/proc/sys/kernel/hostname",O_WRONLY|O_CLOEXEC);ssize_t w=fd>=0?write(fd,host,strlen(host)):-1;if(fd>=0)close(fd);if(w!=(ssize_t)strlen(host))fprintf(stderr,"esphomed: hostname not applied live; saved for next boot\n");}
  if(config_set_string("hostname",host))fprintf(stderr,"esphomed: device name could not be saved\n");
  else{(void)config_set_bool("hostname_persisted",1);node_name_set(host);fprintf(stderr,"esphomed: device name set from Home Assistant\n");}}
 for(unsigned i=0;i<CLIENTS;i++)if(S.clients[i].fd>=0&&S.clients[i].states)name_state(&S.clients[i]);return 0;}
static int room_command(const void *p,size_t n){char room[ROOM_TEXT_MAX+16];if(ep_get_uint(p,n,1,0)!=ROOM_TEXT_KEY)return -1;
 if(!ep_get_text(p,n,2,room,sizeof room)&&room_text_ok(room)&&strcmp(room,S.room)){if(config_set_string("room",room))fprintf(stderr,"esphomed: room could not be saved\n");else{memcpy(S.room,room,strlen(room)+1);/* room_text_ok: at most ROOM_TEXT_MAX (48) bytes */fprintf(stderr,"esphomed: room set from Home Assistant\n");}}
 room_publish();return 0;}
/* Wake word on/off. The model itself is the selection file's job; enabling
 * only mirrors the loaded id so Home Assistant reports the right word. */
static int wake_set_active(int active){
 if(!active){if(config_set_string("esphome_active_wake_word","")<0)return -1;S.active_wake=0;cancel_turn("wake_disabled");return 0;}
 if(config_set_string("esphome_active_wake_word",S.wake_model)<0)return -1;
 S.active_wake=1;return 0;}
/* NumberCommandRequest (#396). Integer 0-100 only, as the web API validates; each value goes to the
 * same daemon command the web API uses (set_volume, set_sensitivity, set_brightness). */
static int number_command(const void *p,size_t n){unsigned key=(unsigned)ep_get_uint(p,n,1,0);uint32_t bits=(uint32_t)ep_get_uint(p,n,2,0);float v;char args[64];int target;
 memcpy(&v,&bits,4);if(!isfinite(v)||v<0.0f||v>100.0f||v!=truncf(v))return -1;target=(int)v;
 switch(key){
 case VOLUME_NUMBER_KEY:snprintf(args,sizeof args,"{\"volume\":%d}",target);if(job(S.audio_path,"set_volume",args,4,target))return -1;
  /* Same LED idle auto-off activity as the web volume change; best effort. */
  (void)job(S.led_path,"activity","{\"source\":\"volume\"}",0,0);return 0;
 case SENSITIVITY_NUMBER_KEY:snprintf(args,sizeof args,"{\"sensitivity\":%d}",target);return job(S.wake_path,"set_sensitivity",args,12,target)?-1:0;
 case REPLY_KEY:snprintf(args,sizeof args,"{\"volume\":%d}",target);return job(S.audio_path,"set_reply_volume",args,JOB_REPLY,target)?-1:0;
 case LED_BRIGHTNESS_KEY:snprintf(args,sizeof args,"{\"brightness\":%d}",target);return job(S.led_path,"set_brightness",args,9,target)?-1:0;
 default:return -1;}
}
static int dispatch(unsigned idx,unsigned type,const unsigned char *p,size_t n){struct client *c=&S.clients[idx];unsigned char b[128];struct ep_writer w={b,sizeof b,0,0};char args[2048],url[1024],escaped[2048];if(valid_proto(p,n))return -1;
 if(type==1){if(c->hello)return -1;ep_uint(&w,1,1);ep_uint(&w,2,14);ep_string(&w,3,"LibreEcho 0.14.0");ep_string(&w,4,S.name);c->hello=1;c->deadline=S.now+120000;status_write();ha_seen_note();return send_writer(c,2,&w);}
 if(type==3)return 0;/* Legacy Auth is obsolete; pinned client does not await it. */
 if(!c->hello)return -1;
 /* Bluetooth proxy connections (BluetoothDeviceRequest and GATT, 68-88): only while the proxy is on. */
 if(S.ble_proxy){int rc=le_gatt_message(&G,(int)idx,type,p,n,S.now);if(rc)return rc<0?-1:0;}
 switch(type){case 7:return send_msg(c,8,NULL,0);case 8:return 0;case 5:if(send_msg(c,6,NULL,0))return -1;c->closing=1;return 0;case 9:device_info(c);return 0;case 11:entities(c);return 0;
 /* The lux state goes once on subscribe, then only from light_poll: all_states() runs on every adapter status change.
  * Only clients whose entity list carried the sensor get it (a late-found sensor waits for the next list). */
 case 20:c->states=1;states_send(c);reply_state(c);for(unsigned i=0;i<6;i++)setting_send(c,i);hs_states(c);if(c->light)light_state(c);if(c->level)level_state(c);if(c->wifi)wifi_state(c);if(c->update)update_state(c);if(c->activity){activity_state(c);restless_state(c);}if(c->voice)voice_state(c);if(c->led_light)led_state(c);text_states(c);room_state(c);name_state(c);intercom_state(c);sleep_state(c);alarm_states(c);room_eq_states(c);le_dnd_follow_invalidate();dnd_states(c,le_dnd_follow(NULL,NULL),dnd_on());time_request(c);return 0;
 case 37:time_response(p,n);return 0;
 /* LightCommandRequest (#395): HA sets the LED ring light; device indicators keep priority. */
 case 32:return led_command(p,n);
 /* ExecuteServiceRequest (#397): announce, play_sound, set_ring. */
 case EXECUTE_SERVICE_TYPE:return service_execute(p,n);
 /* NumberCommandRequest (#396): volume, wake sensitivity, LED brightness. */
 case 51:{int rc=hs_command(type,p,n);if(rc<=0)return rc;rc=dnd_command(type,p,n);if(rc<=0)return rc;}return number_command(p,n);
 case 89:if(!ep_get_uint(p,n,1,0)){if(S.owner==(int)idx){cancel_turn("unsubscribed");S.owner=-1;timer_owner_end();}return 0;}if(S.owner>=0&&S.owner!=(int)idx)return -1;
 /* Pinned client API_AUDIO subscription flag is 1<<2 (4), not 1. */
 if(!(ep_get_uint(p,n,2,0)&4))return -1;S.owner=(int)idx;return 0;
 case 91:if(S.owner!=(int)idx||S.turn!=1)return 0;if(ep_get_uint(p,n,2,0)||ep_get_uint(p,n,1,0)){cancel_turn("ha_rejected");return 0;}S.turn=2;if(S.server_turn)status_write();return 0;
 case 92:if(S.owner==(int)idx)voice_event(p,n);return 0;
 case 119:if(S.owner!=(int)idx)return -1;if(S.turn){(void)announce_done(0);return 0;}
 /* An open call owns the speaker and the microphones: decline quietly, like Do not disturb does. */
 if(dnd_blocks_announcements()||S.ic_phase>=2){(void)announce_done(1);return 0;}
 if(ep_get_text(p,n,1,url,sizeof url)||ep_get_text(p,n,3,S.next_url,sizeof S.next_url))return -1;S.turn=3;S.announcement=1;S.voice_open=1;S.turn_deadline=S.now+S.turn_limit;S.continue_turn=!!ep_get_uint(p,n,4,0);snprintf(S.tts_url,sizeof S.tts_url,"%s",url);
 /* Field 3 is HA's preannounce chime (an ffmpeg_proxy WAV), field 1 the announcement: the chime plays first while
  * next_url holds the announcement. A chime that cannot play is skipped, never the announcement. */
 {char pre[1024];snprintf(pre,sizeof pre,"%s",S.next_url);snprintf(S.next_url,sizeof S.next_url,"%s",url);if(!pre[0]||playback_start(pre)<0){S.next_url[0]=0;if(playback_start(url)<0)turn_clear("playback_error",1);}}status_write();return 0;
 case 121:configuration(c);return 0;
 case 123:{struct ep_reader r;struct ep_field f;unsigned count=0;int active=0;char word[LE_WAKE_MODEL_NAME_MAX];word[0]=0;ep_reader_init(&r,p,n);while(ep_next(&r,&f)>0)if(f.number==1){if(++count>1||ep_text(&f,word,sizeof word))return -1;active=1;}
 if(count==1&&!word[0])active=0;
 if(active){wake_list_refresh(1);if(!wake_list_has(word)||wake_apply(word))return -1;}
 else if(wake_set_active(0))return -1;
 configuration(c);return 0;}
 case LE_BLE_PROXY_MSG_SUBSCRIBE:if(!S.ble_proxy)return 0;if(le_ble_proxy_subscribe(&B,(int)idx,p,n))return -1;ble_state_flush();return 0;
 case LE_BLE_PROXY_MSG_SET_MODE:if(!S.ble_proxy)return 0;le_ble_proxy_set_mode(&B,(int)idx,(int)ep_get_uint(p,n,1,0));ble_state_flush();return 0;
 case 124:return provision(c,p,n);
 case TEXT_ENTITY_COMMAND_TYPE:return ep_get_uint(p,n,1,0)==NAME_TEXT_KEY?name_command(p,n):room_command(p,n);
 case 33:case 54:case 105:{int rc=type==105?1:hs_command(type,p,n);if(rc<=0)return rc;rc=dnd_command(type,p,n);if(rc<=0)return rc;if(type!=33)return -1;}
 if(ep_get_uint(p,n,1,0)==ROOM_EQ_SWITCH_KEY)return room_eq_set(!!ep_get_uint(p,n,2,0),NULL);if(ep_get_uint(p,n,1,0)==WAKE_SWITCH_KEY){if(wake_set_active(!!ep_get_uint(p,n,2,0)))return -1;all_states();settings_sync();return 0;}
  if(ep_get_uint(p,n,1,0)==SOUNDS_SWITCH_KEY){int on=!!ep_get_uint(p,n,2,0);if(config_set_bool("voice_sounds",on))return -1;S.sounds=on;settings_sync();return 0;}
  if(ep_get_uint(p,n,1,0)==WHISPER_SWITCH_KEY){int on=!!ep_get_uint(p,n,2,0);if(config_set_bool("voice_whisper_replies",on))return -1;S.whisper_on=on;if(!on)S.whispered=0;settings_sync();return 0;}if(ep_get_uint(p,n,1,0)!=MUTE_KEY)return -1;{int mute=!!ep_get_uint(p,n,2,0);if(!mute&&S.privacy!=0){all_states();return 0;}if(mute){S.local_mute_gate=1;S.muted=1;if(S.turn==1)cancel_turn("muted");else if(S.turn==2)stop_capture("muted");all_states();}snprintf(args,sizeof args,"{\"muted\":%s}",mute?"true":"false");return job(S.audio_path,"set_mute",args,3,mute);}
 case 118:if(ep_get_uint(p,n,1,0)!=UPDATE_KEY)return -1;update_command(p,n);return 0;
 case 62:if(ep_get_uint(p,n,1,0)==ALARM_SNOOZE_KEY){if(job(S.timer_path,"snooze","{}",0,0))fprintf(stderr,"esphomed: snooze could not be queued\n");return 0;}
  if(ep_get_uint(p,n,1,0)==STOP_RINGING_KEY){if(job(S.timer_path,"dismiss_all","{}",0,0))fprintf(stderr,"esphomed: stop alarms and timers could not be queued\n");return 0;}if(ep_get_uint(p,n,1,0)!=CANCEL_KEY)return -1;user_cancel("Home Assistant");return 0;
 case 65:if(ep_get_uint(p,n,1,0)!=MEDIA_KEY)return -1;
 if(ep_get_uint(p,n,4,0)){uint32_t bits=(uint32_t)ep_get_uint(p,n,5,0);float volume;memcpy(&volume,&bits,4);if(!isfinite(volume)||volume<0||volume>1)return -1;media_volume((int)lroundf(volume*100));}
 if(ep_get_uint(p,n,6,0)){if(ep_get_text(p,n,7,url,sizeof url)||strlen(url)>900)return -1;json_escape(escaped,sizeof escaped,url);snprintf(args,sizeof args,"{\"url\":\"%.1900s\"}",escaped);
 /* Finite announcement completion (type120) belongs to the voice owner.
 * Other clients retain ordinary radio/media controls, never this channel. */
 if(ep_get_uint(p,n,8,0)&&ep_get_uint(p,n,9,0)){if(S.owner!=(int)idx||S.turn||S.ic_phase>=2)return 0;S.turn=3;S.turn_deadline=S.now+S.turn_limit;if(playback_start(url)<0)turn_clear("playback_error",1);}else if(job(S.radio_path,"play",args,0,0))return -1;}
 if(ep_get_uint(p,n,2,0)){unsigned command=(unsigned)ep_get_uint(p,n,3,0);const char *cmd=NULL,*transport=NULL;if(command==0)cmd="resume";else if(command==1)cmd="pause";else if(command==2)cmd="stop";else if(command==5)cmd=S.radio_state==2?"pause":"resume";
 if(cmd)transport=media_transport(command);
 if(transport){snprintf(args,sizeof args,"{\"action\":\"%s\"}",transport);if(job(S.sendspin_path,"transport",args,0,0))return -1;}
 else if(cmd){if(job(S.radio_path,cmd,"{}",0,0))return -1;}else if(command==3||command==4){int target=command==3?0:S.restore_volume;if(command==3&&!S.output_muted)S.restore_volume=S.volume;snprintf(args,sizeof args,"{\"volume\":%d}",target);if(job(S.audio_path,"set_volume",args,6,command==3))return -1;}
 else if(command==6||command==7){int target=S.volume+(command==6?MEDIA_VOLUME_STEP:-MEDIA_VOLUME_STEP);if(!S.last_audio_status)return 0;media_volume(target<0?0:target>100?100:target);}
 /* Commands this speaker has no meaning for (enqueue, repeat, clear playlist, turn on/off, or ones a newer Home Assistant adds) are ignored. Refusing them here would drop the whole API connection. */
 }return 0;
 case 115:if(S.owner!=(int)idx)return -1;{char id[128],name[128],ei[256],en[256];unsigned event=(unsigned)ep_get_uint(p,n,1,0);uint64_t total=ep_get_uint(p,n,4,0),left=ep_get_uint(p,n,5,0);if(event>3||total>604800||left>604800||ep_get_text(p,n,2,id,sizeof id)||!id[0]||ep_get_text(p,n,3,name,sizeof name))return -1;json_escape(ei,sizeof ei,id);json_escape(en,sizeof en,name);snprintf(args,sizeof args,"{\"event_type\":%u,\"timer_id\":\"%s\",\"name\":\"%s\",\"total_seconds\":%llu,\"seconds_left\":%llu,\"is_active\":%s}",event,ei,en,(unsigned long long)total,(unsigned long long)left,ep_get_uint(p,n,6,0)?"true":"false");if(job(S.timer_path,"remote_event",args,JOB_TIMER,0))return -1;event_send(ACTIVITY_TIMER_KEY,timer_events[event]);return 0;}
 default:return 0;}
}
static int process_rx(unsigned idx){struct client *c=&S.clients[idx];unsigned packets=0;
 while(c->rx_n&&packets++<32){size_t used,len;unsigned type;int rc;if(c->mode<0){if(c->rx[0]==1){c->mode=1;c->phase=0;}else if(c->rx[0]==0&&S.plaintext&&!S.provisioned){c->mode=0;c->phase=2;}
 /* Real ESPHome answers a plaintext hello on an encrypted API with a Noise-framed
  * "\1Bad indicator byte"; clients map the 0x01 preamble to "requires encryption"
  * and Home Assistant then asks for the key instead of claiming the YAML lacks api:. */
 else if(c->rx[0]==0){static const unsigned char reject[]="\1Bad indicator byte";c->mode=1;c->phase=0;c->rx_n=0;if(outer(c,reject,sizeof reject-1))return -1;c->closing=1;return 0;}else return -1;}
 rc=ef_parse(c->rx,c->rx_n,c->mode==1,&used,&type,&len);if(rc<=0)return rc;
 const unsigned char *p=c->rx+used-len;if(c->mode==1&&c->phase<2){unsigned char reply[128];size_t z;
 if(c->phase==0){if(len)return -1;reply[0]=1;z=1;size_t n=strlen(S.name)+1;memcpy(reply+z,S.name,n);z+=n;/* ESPHome sends the bare 12-digit lowercase MAC here; aioesphomeapi caps this field at 16
    characters, so the colon form would arrive truncated and Home Assistant would treat a key
    change as a different device instead of asking for the new key. */
 {char hello_mac[13];size_t m=0;for(size_t i=0;S.mac[i]&&m<12;i++)if(S.mac[i]!=':')hello_mac[m++]=(char)tolower((unsigned char)S.mac[i]);hello_mac[m]=0;n=m+1;memcpy(reply+z,hello_mac,n);z+=n;}if(outer(c,reply,z))return -1;c->phase=1;}
 else{if(en_handshake(&c->noise,S.psk,p,len,reply,&z)){static const unsigned char err[]="\1Handshake MAC failure";if(outer(c,err,sizeof err-1))return -1;c->closing=1;}else{if(outer(c,reply,z))return -1;c->phase=2;}}
 }else if(c->mode==1){unsigned char plain[RX_CAP];size_t z;if(en_decrypt(&c->noise,p,len,plain,sizeof plain,&z)||z<4||(((size_t)plain[2]<<8)|plain[3])!=z-4)return -1;type=((unsigned)plain[0]<<8)|plain[1];int result=dispatch(idx,type,plain+4,z-4);mbedtls_platform_zeroize(plain,z);if(result)return -1;}
 else if(dispatch(idx,type,p,len))return -1;
 memmove(c->rx,c->rx+used,c->rx_n-used);c->rx_n-=used;if(c->closing)return 0;
 }return 0;
}
static void client_tick(unsigned idx,short events){struct client *c=&S.clients[idx];if(c->fd<0)return;if(S.now>c->deadline){client_close(idx);return;}
 /* aioesphomeapi only pings after hearing nothing, and our state stream keeps
  * it quiet, so probe a silent peer ourselves well inside the idle deadline. */
 if(c->hello&&!c->closing&&S.now>=c->last_seen+60000&&S.now>=c->ping_at+30000){c->ping_at=S.now;(void)send_msg(c,7,NULL,0);}
 if(c->hello&&!c->closing&&c->time_at&&S.now>=c->time_at)time_request(c);
 if((events&POLLIN)&&!c->closing){ssize_t n=recv(c->fd,c->rx+c->rx_n,sizeof c->rx-c->rx_n,MSG_DONTWAIT);if(n<0&&(errno==EAGAIN||errno==EWOULDBLOCK))n=-2;if(n==-2){}else if(n<=0){client_close(idx);return;}else{c->rx_n+=(size_t)n;c->last_seen=S.now;if(c->hello)c->deadline=S.now+120000;if(process_rx(idx)<0||c->rx_n==sizeof c->rx){client_close(idx);return;}}}
 if(c->tx_sent<c->tx_n){ssize_t n=send(c->fd,c->tx+c->tx_sent,c->tx_n-c->tx_sent,MSG_DONTWAIT|MSG_NOSIGNAL);if(n<0&&errno!=EAGAIN&&errno!=EWOULDBLOCK&&errno!=EINTR){client_close(idx);return;}if(n>0)c->tx_sent+=(size_t)n;if(c->tx_sent==c->tx_n)c->tx_sent=c->tx_n=0;}
 if((c->closing&&!c->tx_n)||(events&(POLLERR|POLLNVAL))){client_close(idx);return;}
 /* A complete buffered burst is consumed on later ticks even without POLLIN. */
 if(c->rx_n&&!c->closing&&process_rx(idx)<0)client_close(idx);
}
static uint32_t le32(const unsigned char *p){return (uint32_t)p[0]|((uint32_t)p[1]<<8)|((uint32_t)p[2]<<16)|((uint32_t)p[3]<<24);}
static void ring_frame(const unsigned char *p){uint64_t first=le32(p+8)|((uint64_t)le32(p+12)<<32);unsigned count=le32(p+16);if(first>UINT64_MAX-count){cancel_turn("stream_error");return;}
 if(S.ring_end&&first!=S.ring_end){S.ring_first=S.ring_end=first;le_voice_ns_reset(&S.ns);if(S.turn==2)cancel_turn("stream_gap");}
 if(!S.ring_end)S.ring_first=first;{int16_t pcm[1280];for(unsigned i=0;i<count;i++){unsigned char const *a=p+24+2*i;pcm[i]=(int16_t)((unsigned)a[0]|((unsigned)a[1]<<8));}if(S.noise_suppression)le_voice_ns_process(&S.ns,pcm,count);for(unsigned i=0;i<count;i++)S.ring[(first+i)%RING_SAMPLES]=pcm[i];}S.ring_end=first+count;if(S.ring_end-S.ring_first>RING_SAMPLES)S.ring_first=S.ring_end-RING_SAMPLES;
 {unsigned flags=(unsigned)p[6]|((unsigned)p[7]<<8);level_frame(p+24,count,flags);voice_frame(count,flags);activity_frame(p+24,count,flags);}
}
static void stream_loss(struct io *j){io_close(j);if(j==&S.mic){S.mic_ack=0;S.mic_n=0;S.ring_first=S.ring_end=0;le_voice_ns_reset(&S.ns);}if(S.turn==1||S.turn==2)cancel_turn("stream_error");S.wake_retry=S.now+1000;}
static void stream_tick(struct io *j,int audio){if(j->fd<0)return;
 if(j->stage<3){int rc=io_tick(j);if(rc<0){stream_loss(j);return;}if(!rc)return;char *end=memchr(j->rx,'\n',j->rx_n);*end=0;int ok=0;if(json_get_bool(j->rx,"ok",&ok)<=0||!ok){stream_loss(j);return;}
 if(audio){char format[32];int rate,channels,header,indexed;if(json_get_string(j->rx,"format",format,sizeof format)<=0||strcmp(format,"pcm_s16_le")||json_get_int(j->rx,"sample_rate",&rate)<=0||rate!=16000||json_get_int(j->rx,"channels",&channels)<=0||channels!=1||json_get_int(j->rx,"frame_header_bytes",&header)<=0||header!=24||json_get_bool(j->rx,"sample_indexed",&indexed)<=0||!indexed){stream_loss(j);return;}}
 size_t used=(size_t)(end-j->rx)+1;memmove(j->rx,j->rx+used,j->rx_n-used);j->rx_n-=used;j->stage=3;j->deadline=UINT64_MAX;}
 if(!audio){/* Bounded event lines, including fragmented/coalesced reads. */
 for(unsigned loop=0;loop<8;loop++){char *end=memchr(j->rx,'\n',j->rx_n);if(!end)break;*end=0;long long sample;char event[64];if(json_get_string(j->rx,"event",event,sizeof event)>0&&!strcmp(event,"wake_detected")){char model[TEXT_VALUE_MAX];if(json_get_string(j->rx,"model",model,sizeof model)>0)text_set(TEXT_WAKE_KEY,model);}
 if(json_get_string(j->rx,"event",event,sizeof event)>0&&!strcmp(event,"stop_detected"))stop_heard();
 if(json_get_string(j->rx,"event",event,sizeof event)>0&&!strcmp(event,"wake_yielded"))voice_yielded();
 if(json_get_string(j->rx,"event",event,sizeof event)>0&&!strcmp(event,"wake_detected")&&json_get_int64(j->rx,"detection_sample",&sample)>0&&sample>=0&&(!S.server_wake||server_fallback())){if(S.server_turn&&!S.server_heard)cancel_turn("fallback");wake_detected((uint64_t)sample);}size_t z=(size_t)(end-j->rx)+1;memmove(j->rx,j->rx+z,j->rx_n-z);j->rx_n-=z;}
 if(j->rx_n==sizeof j->rx-1){stream_loss(j);return;}ssize_t n=recv(j->fd,j->rx+j->rx_n,sizeof j->rx-1-j->rx_n,MSG_DONTWAIT);if(n>0){j->rx_n+=(size_t)n;j->rx[j->rx_n]=0;}else if(!n||(errno!=EAGAIN&&errno!=EWOULDBLOCK&&errno!=EINTR))stream_loss(j);return;
 }
 /* First consume bytes coalesced with the JSON stream handshake. */
 for(unsigned loop=0;loop<16;loop++){size_t need=24;if(S.mic_n>=24){unsigned count=le32(S.mic_rx+16);if(memcmp(S.mic_rx,"LVS1",4)||S.mic_rx[4]!=1||S.mic_rx[5]||le32(S.mic_rx+20)||!count||count>1280){stream_loss(j);return;}need+=count*2;}
 if(S.mic_n==need&&need>24){ring_frame(S.mic_rx);S.mic_n=0;continue;}
 size_t want=need-S.mic_n;if(j->rx_n){size_t z=j->rx_n<want?j->rx_n:want;memcpy(S.mic_rx+S.mic_n,j->rx,z);S.mic_n+=z;memmove(j->rx,j->rx+z,j->rx_n-z);j->rx_n-=z;continue;}
 ssize_t n=recv(j->fd,S.mic_rx+S.mic_n,want,MSG_DONTWAIT);if(n>0){S.mic_n+=(size_t)n;continue;}if(!n||(errno!=EAGAIN&&errno!=EWOULDBLOCK&&errno!=EINTR))stream_loss(j);break;}
}
/* Whisper replies: keep the request (after the preroll) for the classifier, then decide once per reply. */
static void whisper_keep(uint64_t first){if(!S.whisper_on)return;for(unsigned k=0;k<320;k++){if(S.whisper_skip){S.whisper_skip--;continue;}if(S.whisper_n>=WHISPER_PCM_MAX)return;S.whisper_pcm[S.whisper_n++]=S.ring[(first+k)%RING_SAMPLES];}}
static unsigned whisper_gain(void){struct le_voice_whisper_result r={0};if(!S.whisper_on){S.whispered=0;return 1000;}
 if(le_voice_whisper_classify(S.whisper_pcm,S.whisper_n,&r)==0)S.whispered=r.whispered;else if(!S.followup)S.whispered=0;
 if(S.whisper_n)fprintf(stderr,"esphomed: whisper %s (active=%u unvoiced=%u harmonicity=%u)\n",S.whispered?"yes":"no",r.active_frames,r.unvoiced_frames,r.harmonicity_permille);
 S.whisper_n=0;return S.whispered?(unsigned)S.whisper_volume*10U:1000U;}
static void capture_tick(void){if(S.turn!=2||S.owner<0)return;if(mic_muted()){stop_capture("muted");return;}if(S.capture_next<S.ring_first){cancel_turn("capture_overrun");return;}
 /* 20 ms PCM frames, at most four per tick, retaining indexed 200 ms preroll. */
 for(unsigned i=0;i<4&&S.ring_end-S.capture_next>=320;i++){unsigned char pcm[640],b[660];struct ep_writer w={b,sizeof b,0,0};for(unsigned k=0;k<320;k++){uint16_t v=(uint16_t)S.ring[(S.capture_next+k)%RING_SAMPLES];pcm[2*k]=(unsigned char)v;pcm[2*k+1]=(unsigned char)(v>>8);}ep_bytes(&w,1,pcm,sizeof pcm);
 if(send_writer(&S.clients[S.owner],106,&w)){cancel_turn("backpressure");return;}whisper_keep(S.capture_next);S.capture_next+=320;}
}
/* ---- Echo intercom ----
 * Home Assistant sets a call up (ha-libreecho's "call the kitchen") by calling intercom_start on both Echos;
 * from then on the audio goes straight between them (intercom.h). The caller's own reply ("Calling the
 * kitchen") plays first: a call waits (phase 1) until this Echo's turn is over. Once open, the echo-
 * cancelled speech HA would get goes to the peer in 20 ms frames, and the peer's audio plays on the system
 * bus, so the canceller removes it from this Echo's microphones. Both Echos always play the call tones and
 * light the ring while the call is open, so a drop-in call never opens a microphone unannounced. "Stop", the
 * action button or HA's intercom_end hang up; the transport ends it when the peer goes quiet or away. */
#define INTERCOM_ANSWER_MS 45000U   /* the peer may still be finishing its own reply (up to INTERCOM_SETUP_MS) before it sends */
#define INTERCOM_SETUP_MS 30000U    /* longest this Echo's own turn may hold a call back */
#define INTERCOM_OWNER "intercom"
#define INTERCOM_RING_MS 3000U      /* the ring is asserted again this often while a call is open */
#define INTERCOM_ORPHAN_MS 15000U   /* a call ends when Home Assistant has been gone this long */
static void intercom_state(struct client *c){unsigned char b[48];struct ep_writer w={b,sizeof b,0,0};
 ep_fixed32(&w,1,INTERCOM_STATE_KEY);ep_string(&w,2,S.ic_phase==3?"connected":S.ic_phase?"calling":"idle");(void)send_writer(c,TEXT_STATE_TYPE,&w);}
static void intercom_publish(void){int st=S.ic_phase==3?2:S.ic_phase?1:0;if(st==S.ic_sent)return;S.ic_sent=st;
 /* buttond reads "in_progress" from the status file to decide whether an Action press is a hang-up. */
 status_write();
 for(unsigned i=0;i<CLIENTS;i++)if(S.clients[i].fd>=0&&S.clients[i].states)intercom_state(&S.clients[i]);}
static void intercom_bus_close(void){if(S.ic_bus>=0)close(S.ic_bus);S.ic_bus=-1;S.ic_tone_n=S.ic_tone_pos=0;}
static int intercom_bus_open(void){
 if(S.ic_bus<0){S.ic_bus=open(S.bus_path,O_WRONLY|O_NONBLOCK|O_CLOEXEC|O_NOFOLLOW);if(S.ic_bus<0)return -1;le_radio_resample_reset(&S.ic_rs);S.ic_play_at=S.now;}return 0;}
static void intercom_tone(enum le_intercom_tone t){
 if(intercom_bus_open())return;
 S.ic_tone_n=le_intercom_tone(t,S.ic_tone,LE_INTERCOM_TONE_MAX);S.ic_tone_pos=0;}
static void intercom_ring(int on){S.ic_ring_at=S.now;(void)job(S.led_path,"pattern",on?"{\"name\":\"solid\",\"r\":40,\"g\":210,\"b\":120,\"brightness\":100,\"repeats\":0,\"owner\":\"" INTERCOM_OWNER "\"}":"{\"name\":\"stop\",\"owner\":\"" INTERCOM_OWNER "\"}",0,0);}
static int intercom_request(const char *peer,const char *token,int caller,const char *room){
 if(S.ic_phase){fprintf(stderr,"esphomed: intercom call ignored: already on a call\n");return 0;}
 /* Room audio never leaves the local network, whoever asks. */
 if(!le_intercom_peer_allowed(peer)){fprintf(stderr,"esphomed: intercom call ignored: the peer is not a local address\n");return 0;}
 /* Do not disturb is enforced here too, not only by Home Assistant: nobody drops in on a quiet room. */
 if(!caller&&dnd_on()){fprintf(stderr,"esphomed: intercom call ignored: Do not disturb is on\n");return 0;}
 snprintf(S.ic_peer,sizeof S.ic_peer,"%s",peer);snprintf(S.ic_token,sizeof S.ic_token,"%s",token);snprintf(S.ic_room,sizeof S.ic_room,"%s",room);
 S.ic_caller=caller;S.ic_phase=1;S.ic_setup_at=S.ic_ha_at=S.now;fprintf(stderr,"esphomed: intercom call %s %s\n",caller?"to":"from",room[0]?room:peer);intercom_publish();return 0;}
static void intercom_hang_up(const char *why,int bye){int open_call=S.ic_phase>=2;if(!S.ic_phase)return;
 le_intercom_stop(&S.ic,bye&&open_call);S.ic_phase=0;mbedtls_platform_zeroize(S.ic_token,sizeof S.ic_token);
 fprintf(stderr,"esphomed: intercom call ended (%s)\n",why);if(open_call){intercom_ring(0);S.ic_ring_off=2;intercom_tone(LE_INTERCOM_TONE_END);}intercom_publish();}
static void intercom_begin(void){
 /* No call without its announcement: if the speaker bus cannot be opened the start tone cannot play, so the
  * call is refused rather than opened silently. */
 if(intercom_bus_open()){fprintf(stderr,"esphomed: intercom call refused: the speaker bus is not available\n");S.ic_phase=0;mbedtls_platform_zeroize(S.ic_token,sizeof S.ic_token);intercom_publish();return;}
 if(le_intercom_start(&S.ic,S.ic_peer,S.ic_peer_port,S.ic_port,S.ic_token,S.ic_caller,S.now)){fprintf(stderr,"esphomed: intercom call could not open its socket\n");S.ic_phase=0;mbedtls_platform_zeroize(S.ic_token,sizeof S.ic_token);intercom_bus_close();intercom_publish();return;}
 S.ic_phase=2;S.ic_send=S.ring_end;S.ic_last_send=S.now;intercom_tone(LE_INTERCOM_TONE_START);intercom_ring(1);intercom_publish();}
/* Local speech to the peer. Muted or without a mic stream it sends silence, which also keeps the call alive
 * until the silence limit ends it. It also sends silence until the start tone has been written to the
 * speaker, so the room is told before it is heard. */
static void intercom_send_tick(void){int16_t f[LE_INTERCOM_FRAME];if(S.ic_phase<2)return;
 if(S.ic_send<S.ring_first||S.ic_send>S.ring_end)S.ic_send=S.ring_end;
 for(unsigned i=0;i<4&&S.ring_end-S.ic_send>=LE_INTERCOM_FRAME;i++){int quiet=mic_muted()||S.ic_bus<0||S.ic_tone_pos<S.ic_tone_n;for(unsigned k=0;k<LE_INTERCOM_FRAME;k++)f[k]=quiet?0:S.ring[(S.ic_send+k)%RING_SAMPLES];
  (void)le_intercom_send(&S.ic,f,S.now);S.ic_send+=LE_INTERCOM_FRAME;S.ic_last_send=S.now;}
 if(S.now-S.ic_last_send>=200){memset(f,0,sizeof f);(void)le_intercom_send(&S.ic,f,S.now);S.ic_last_send=S.now;}}
/* The peer's audio, with the call tones mixed in, at real time with a 40 ms lead; the bus closes once the
 * end tone has played. */
static void intercom_play_tick(void){if(S.ic_bus<0)return;if(S.now>S.ic_play_at+200)S.ic_play_at=S.now;
 for(unsigned i=0;i<4&&S.ic_play_at<=S.now+40;i++){int16_t f[LE_INTERCOM_FRAME],out[2*1024];int have=0,m;
  if(S.ic_phase>=2)have=le_intercom_pull(&S.ic,f);if(!have)memset(f,0,sizeof f);
  for(unsigned k=0;k<LE_INTERCOM_FRAME&&S.ic_tone_pos<S.ic_tone_n;k++){int v=f[k]+S.ic_tone[S.ic_tone_pos++];f[k]=(int16_t)(v>32767?32767:v<-32768?-32768:v);have=1;}
  if(!have&&S.ic_phase<2){intercom_bus_close();return;}
  S.ic_play_at+=LE_INTERCOM_FRAME/16U;if(!have)continue;
  m=le_radio_resample(&S.ic_rs,f,(int)LE_INTERCOM_FRAME,1,16000,out,1024);if(m>0&&write(S.ic_bus,out,(size_t)m*4)<0){/* a full bus drops the frame */}}}
static void intercom_tick(void){
 /* One dropped LED job must not leave an open call without its ring, or the ring lit after it. */
 if(S.ic_phase>=2&&S.now-S.ic_ring_at>=INTERCOM_RING_MS)intercom_ring(1);
 if(!S.ic_phase&&S.ic_ring_off&&S.now-S.ic_ring_at>=1000){S.ic_ring_off--;intercom_ring(0);}
 /* Home Assistant set the call up and is the only remote way to end it. */
 if(S.ic_phase){int ha=0;for(unsigned i=0;i<CLIENTS;i++)if(S.clients[i].fd>=0&&S.clients[i].hello)ha=1;if(ha)S.ic_ha_at=S.now;else if(S.now-S.ic_ha_at>=INTERCOM_ORPHAN_MS)intercom_hang_up("Home Assistant went away",1);}
 if(S.ic_phase==1){if(!S.turn&&!S.playing)intercom_begin();else if(S.now-S.ic_setup_at>=INTERCOM_SETUP_MS)intercom_hang_up("this Echo stayed busy",0);}
 if(S.ic_phase>=2){enum le_intercom_end e;if(le_intercom_receive(&S.ic,S.now)>0&&S.ic_phase==2){S.ic_phase=3;intercom_publish();}
  e=le_intercom_check(&S.ic,S.now);if(e==LE_INTERCOM_END_PEER_LOST&&S.ic_phase==2&&S.now-S.ic.started_ms<INTERCOM_ANSWER_MS)e=LE_INTERCOM_RUNNING;
  if(e!=LE_INTERCOM_RUNNING)intercom_hang_up(le_intercom_end_name(e),e!=LE_INTERCOM_END_PEER_LOST&&e!=LE_INTERCOM_END_PEER_HUNG_UP);}
 intercom_send_tick();intercom_play_tick();}
static int gatt_send(void *ctx,int client,unsigned type,const unsigned char *p,size_t n){(void)ctx;if(client<0||client>=CLIENTS||S.clients[client].fd<0||!S.clients[client].hello)return -1;return send_msg(&S.clients[client],type,p,n);}
static void ble_state_flush(void){unsigned char out[16];size_t m;if(B.owner<0)return;m=le_ble_proxy_state_message(&B,out,sizeof out);if(m)(void)send_msg(&S.clients[B.owner],LE_BLE_PROXY_MSG_STATE,out,m);}
static void ble_job_done(struct io *j,int rc){int ok=0;if(j->kind==LE_BLE_JOB_LEASE&&j->target){char mode[16]="";if(rc>0){char *end=memchr(j->rx,'\n',j->rx_n);*end=0;(void)json_get_bool(j->rx,"ok",&ok);if(json_get_string(j->rx,"mode",mode,sizeof mode)<=0)mode[0]=0;}le_ble_proxy_lease_result(&B,ok,!strcmp(mode,"active"));ble_state_flush();ok=0;}if(rc>0&&j->kind==LE_BLE_JOB_POLL){char *end=memchr(j->rx,'\n',j->rx_n);*end=0;(void)json_get_bool(j->rx,"ok",&ok);if(ok){unsigned char out[2048];size_t m=le_ble_proxy_poll_result(&B,j->rx,j->rx_n,out,sizeof out);if(m&&B.owner>=0)(void)send_msg(&S.clients[B.owner],LE_BLE_PROXY_MSG_RAW_ADVS,out,m);}}io_close(j);}
static void ble_tick(void){char args[160];for(unsigned n=0;n<3;n++){int k=le_ble_proxy_due(&B,S.now,args,sizeof args);if(!k)break;int start=k==LE_BLE_JOB_LEASE&&!strncmp(args,"{\"enabled\":true",15);if(job(LE_ADAPTER_BLUETOOTH_SOCK,k==LE_BLE_JOB_LEASE?"proxy_scan":"adverts",args,k,start)<0&&start){le_ble_proxy_lease_result(&B,0,0);ble_state_flush();}}}
#include "esphomed_household.inc"
#include "esphomed_auto_restart.inc"
static void jobs_tick(void){for(unsigned i=0;i<JOBS;i++){struct io *j=&S.jobs[i];if(j->stage==3&&j->kind==JOB_TIMER){if(S.timer_pending)continue;if(io_connect(j,S.timer_path)<0){io_close(j);continue;}j->stage=1;j->deadline=S.now+500;}if(j->fd<0)continue;int rc=io_tick(j);if(!rc)continue;if(j->kind==LE_BLE_JOB_POLL||j->kind==LE_BLE_JOB_LEASE){ble_job_done(j,rc);continue;}int ok=0;if(rc>0){char *end=memchr(j->rx,'\n',j->rx_n);*end=0;(void)json_get_bool(j->rx,"ok",&ok);}
 if(j->kind==AR_TIMER_JOB){ar_timer_done(j,ok);io_close(j);continue;}
 if(j->kind==HS_JOB||j->kind==HS_SUNRISE_JOB){if(j->kind==HS_JOB)hs_job_done(j,ok);else if(ok)hs_timer_status(j->rx);io_close(j);continue;}if(ok){
 if(j->kind==1){room_eq_status(j->rx);hs_audio_status(j->rx);}if(j->kind==1){int muted,volume;if(json_get_bool(j->rx,"muted",&muted)>0&&json_get_int(j->rx,"volume",&volume)>0&&volume>=0&&volume<=100){S.muted=muted;S.volume=volume;S.last_audio_status=S.now;
  /* Output mute is volume 0 here. Once something else (buttons, the web UI, Music Assistant) raises the volume, the speaker is no longer muted. The grace covers a status reply that was already in flight when the mute landed. */
  if(S.output_muted&&volume>0&&S.now>=S.output_mute_at+1000)S.output_muted=0;int reply;S.reply_volume=json_get_int(j->rx,"reply_volume",&reply)>0&&reply>=0&&reply<=100?reply:volume;}}
 if(j->kind==2){int playing=0,paused=0;(void)json_get_bool(j->rx,"playing",&playing);(void)json_get_bool(j->rx,"paused",&paused);S.radio_state=paused?3:playing?2:1;}
 if(j->kind==9){S.led_master=j->target;S.led_master_known=1;}
 if(j->kind==HISTORY_GENERATION_KIND){long long generation=-1;if(json_get_int64(j->rx,"history_generation",&generation)>0&&generation>=0)history_generation_seen(generation);}
 if(j->kind==12){S.sensitivity=j->target;S.sensitivity_known=1;(void)config_set_int("wake_sensitivity",j->target);}
 /* ledd status is flat: the first "brightness" is the global ring brightness (set_brightness). */
 if(j->kind==10){hs_led_status(j->rx);}if(j->kind==10){int v;if(json_get_int(j->rx,"brightness",&v)>0&&v>=0&&v<=100){S.led_master=v;S.led_master_known=1;}if(json_get_bool(j->rx,"speech_reactive",&v)>0)S.speech_reactive=v;if(json_get_bool(j->rx,"ring_aim",&v)>0)S.ring_aim=v;}
 if(j->kind==11){hs_wake_status(j->rx);}if(j->kind==11){int v;if(json_get_int(j->rx,"sensitivity",&v)>0&&v>=0&&v<=100){S.sensitivity=v;S.sensitivity_known=1;}}
 if(j->kind==3){S.muted=j->target;S.local_mute_gate=j->target;}if(j->kind==4)S.volume=j->target;if(j->kind==JOB_REPLY)S.reply_volume=j->target;if(j->kind==6){S.output_muted=j->target;S.output_mute_at=S.now;S.volume=j->target?0:S.restore_volume;}
 if(j->kind==JOB_SENDSPIN){int connected=0;char playback[16];S.sendspin_misses=0;S.sendspin_connected=json_get_bool(j->rx,"connected",&connected)>0&&connected;S.sendspin_playing=S.sendspin_connected&&json_get_string(j->rx,"playback",playback,sizeof playback)>0&&!strcmp(playback,"playing");}
 }else if(j->kind==JOB_SENDSPIN){S.sendspin_connected=S.sendspin_playing=0;}else if(j->kind>=3&&j->kind<=6&&S.turn)cancel_turn("adapter_error");io_close(j);all_states();settings_sync();}timer_cleanup_tick();}
/* ---- Sleep timer ----
 * Timing is sleep_timer.c. Here: the master volume during the fade (sent only when the whole percent
 * changes), the dim "sleep" glow (at most every 2 s), the pause at the end (Music Assistant through
 * Sendspin, so it keeps the position, or this speaker's radio; Bluetooth cannot be paused from here),
 * the minutes-left sensor and the ended event. The ambient glance carries its own expiry, so a crash
 * cannot leave the ring lit. */
static void sleep_state(struct client *c){unsigned char b[16];struct ep_writer w={b,sizeof b,0,0};ep_fixed32(&w,1,SLEEP_TIMER_SENSOR_KEY);put_float(&w,2,(float)le_sleep_minutes_left(&S.sleep,S.now));(void)send_writer(c,25,&w);}
static void sleep_sync(void){int m=le_sleep_minutes_left(&S.sleep,S.now);if(m==S.sleep_minutes_sent)return;S.sleep_minutes_sent=m;for(unsigned i=0;i<CLIENTS;i++)if(S.clients[i].fd>=0&&S.clients[i].states)sleep_state(&S.clients[i]);}
static void sleep_glow_clear(void){if(!S.sleep_glow_sent)return;S.sleep_glow_sent=0;(void)job(S.led_path,"ambient","{\"action\":\"clear\",\"id\":\"" SLEEP_GLOW_ID "\"}",0,0);}
static void sleep_restore(int volume){S.sleep_volume_sent=-1;sleep_glow_clear();if(volume>=0)media_volume(volume);}
static void sleep_timer_set(int minutes,int fade_seconds){int back=-1;if(le_sleep_start(&S.sleep,S.now,minutes,fade_seconds,&back))return;sleep_restore(back);
 fprintf(stderr,"esphomed: sleep timer %d min, fade %d s\n",minutes,fade_seconds);sleep_sync();}
static void sleep_timer_stop(const char *why){int was=S.sleep.state;if(was==LE_SLEEP_IDLE)return;sleep_restore(le_sleep_cancel(&S.sleep));fprintf(stderr,"esphomed: sleep timer cancelled (%s)\n",why);event_send(SLEEP_TIMER_EVENT_KEY,"cancelled");sleep_sync();}
static void sleep_pause(void){const char *transport=media_transport(1);char args[48];
 if(transport){snprintf(args,sizeof args,"{\"action\":\"%s\"}",transport);(void)job(S.sendspin_path,"transport",args,0,0);}
 else if(S.radio_state==2)(void)job(S.radio_path,"pause","{}",0,0);}
static void sleep_tick(void){int back=-1;enum le_sleep_step step;if(S.sleep.state==LE_SLEEP_IDLE)return;
 step=le_sleep_tick(&S.sleep,S.now,S.volume,S.media_active||S.sendspin_playing||S.radio_state==2,&back);
 if(step==LE_SLEEP_FADE_BEGIN){S.sleep_volume_sent=-1;S.sleep_glow_sent=0;S.sleep_glow_at=0;fprintf(stderr,"esphomed: sleep timer fading from volume %d\n",S.sleep.start_volume);}
 if(step==LE_SLEEP_FINISH){media_volume(0);S.sleep_volume_sent=0;sleep_glow_clear();sleep_pause();fprintf(stderr,"esphomed: sleep timer finished\n");event_send(SLEEP_TIMER_EVENT_KEY,"finished");}
 if(step==LE_SLEEP_RELEASE){sleep_restore(back);sleep_sync();return;}
 if(S.sleep.state==LE_SLEEP_FADING){int want=le_sleep_volume(&S.sleep,S.now),glow=le_sleep_glow(&S.sleep,S.now);
  if(want>=0&&want!=S.sleep_volume_sent){media_volume_send(want);if(S.volume_want<0)S.sleep_volume_sent=want;}
  if(glow!=S.sleep_glow_sent&&S.now>=S.sleep_glow_at){char args[160];uint64_t left=S.sleep.end_ms>S.now?(S.sleep.end_ms-S.now)/1000U:0;
   snprintf(args,sizeof args,"{\"action\":\"set\",\"id\":\"" SLEEP_GLOW_ID "\"," SLEEP_GLOW_RGB ",\"brightness\":%d,\"effect\":\"solid\",\"seconds\":%llu}",glow,(unsigned long long)(left+30U));
   if(!job(S.led_path,"ambient",args,0,0)){S.sleep_glow_sent=glow;S.sleep_glow_at=S.now+2000;}}}
 sleep_sync();}
/* Local cancel (#404): buttond sends one "cancel" datagram on an Action press
 * while a request is in progress. Root-only 0600 socket; nothing else is read. */
static void control_open(void){struct sockaddr_un a;struct stat st;size_t len=S.control_path?strlen(S.control_path):0;if(S.control_fd>=0||S.now<S.control_retry)return;S.control_retry=S.now+1000;if(!len||len>=sizeof a.sun_path)return;
 if(!lstat(S.control_path,&st)){if(!S_ISSOCK(st.st_mode))return;(void)unlink(S.control_path);}
 int fd=socket(AF_UNIX,SOCK_DGRAM|SOCK_NONBLOCK|SOCK_CLOEXEC,0);if(fd<0)return;memset(&a,0,sizeof a);a.sun_family=AF_UNIX;memcpy(a.sun_path,S.control_path,len+1);mode_t old=umask(077);int rc=bind(fd,(struct sockaddr*)&a,sizeof a);umask(old);if(rc){close(fd);return;}S.control_fd=fd;}
static void control_tick(void){control_open();if(S.control_fd<0)return;for(unsigned i=0;i<4;i++){char m[16];ssize_t n=recv(S.control_fd,m,sizeof m,MSG_DONTWAIT);if(n<0)return;if(n==5&&!memcmp(m,"inbox",5)){if(S.inbox_count>0){fprintf(stderr,"esphomed: action button reads the inbox\n");event_send(INBOX_EVENT_KEY,"read");}continue;}if(n==6&&!memcmp(m,"cancel",6)){if(S.sleep.state==LE_SLEEP_FADING||S.sleep.state==LE_SLEEP_HOLDING)sleep_timer_stop("action button");else if(S.ic_phase)intercom_hang_up("action button",1);else user_cancel("action button");}}}
static int light_read(const char *path){char b[32],*end;long v;if(config_read(path,b,sizeof b)<1)return -1;v=strtol(b,&end,10);if(end==b||v<0||v>1000000)return -1;return (int)v;}
static void light_poll(void){static const char *const probe[]={"/sys/bus/i2c/devices/0-0039/als_lux","/sys/bus/i2c/devices/1-0039/als_lux"};int lux,big;
 if(S.now<S.light_poll)return;S.light_poll=S.now+LIGHT_POLL_MS;
 /* Like backend_linux: only a successful discovery is kept, the driver may create its node late. */
 if(!S.light_path[0]){for(unsigned i=0;i<2;i++)if(access(probe[i],R_OK)==0){snprintf(S.light_path,sizeof S.light_path,"%s",probe[i]);break;}if(!S.light_path[0])return;}
 lux=light_read(S.light_path);S.lux=lux;if(lux==S.lux_sent)return;
 big=lux<0||S.lux_sent<0||abs(lux-S.lux_sent)*20>=(S.lux_sent>20?S.lux_sent:20);
 if(!big&&S.now<S.light_sent_at+LIGHT_REFRESH_MS)return;
 S.lux_sent=lux;S.light_sent_at=S.now;for(unsigned i=0;i<CLIENTS;i++)if(S.clients[i].fd>=0&&S.clients[i].states&&S.clients[i].light)light_state(&S.clients[i]);}
/* First interface line of /proc/net/wireless: "wlan0: 0000   54.  -56.  -256 ...", the level is the third number (some drivers report it as 0-255). */
static int wifi_read(const char *path){char b[1024],*line;int n=config_read(path,b,sizeof b);if(n<1)return WIFI_NONE;line=strchr(b,'\n');if(!line||!(line=strchr(line+1,'\n')))return WIFI_NONE;line++;
 char *colon=strchr(line,':');if(!colon)return WIFI_NONE;char *end;long status=strtol(colon+1,&end,16);(void)status;if(end==colon+1)return WIFI_NONE;
 strtod(end,&end);double level=strtod(end,&colon);if(colon==end)return WIFI_NONE;if(level>0&&level<=255)level-=256;if(level<-120||level>=0)return WIFI_NONE;return (int)(level<0?level-0.5:level+0.5);}
static void wifi_read_now(void){S.wifi_dbm=wifi_read(S.wireless_path);}
static void wifi_poll(void){int dbm,big;if(S.now<S.wifi_poll)return;S.wifi_poll=S.now+WIFI_POLL_MS;dbm=wifi_read(S.wireless_path);S.wifi_dbm=dbm;if(dbm==S.wifi_sent)return;
 big=dbm==WIFI_NONE||S.wifi_sent==WIFI_NONE||abs(dbm-S.wifi_sent)>=2;if(!big&&S.now<S.wifi_sent_at+WIFI_REFRESH_MS)return;
 S.wifi_sent=dbm;S.wifi_sent_at=S.now;for(unsigned i=0;i<CLIENTS;i++)if(S.clients[i].fd>=0&&S.clients[i].states&&S.clients[i].wifi)wifi_state(&S.clients[i]);}
/* Runs the updater helper detached (its own session, stdio on /dev/null); one at a time. The helper keeps its own lock and records. */
static int update_run(const char *action){pid_t pid;if(S.update_pid>0||!update_available())return -1;pid=fork();if(pid<0)return -1;
 if(!pid){int fd=open("/dev/null",O_RDWR);if(fd>=0){dup2(fd,0);dup2(fd,1);dup2(fd,2);}for(int i=3;i<1024;i++)close(i);setsid();signal(SIGPIPE,SIG_DFL);execl(S.update_helper,S.update_helper,action,(char *)NULL);_exit(127);}
 S.update_pid=pid;S.update_installing=!strcmp(action,"install");S.update_poll=0;return 0;}
static void update_poll(void){unsigned char b[512];size_t n;if(S.update_pid>0){int st;pid_t r=waitpid(S.update_pid,&st,WNOHANG);if(r==S.update_pid||(r<0&&errno==ECHILD)){S.update_pid=0;S.update_installing=0;S.update_poll=0;}}
 if(S.now<S.update_poll||!update_available())return;S.update_poll=S.now+UPDATE_POLL_MS;n=update_state_msg(b,sizeof b);if(n==S.update_sig_len&&!memcmp(S.update_sig,b,n))return;
 memcpy(S.update_sig,b,n);S.update_sig_len=n;for(unsigned i=0;i<CLIENTS;i++)if(S.clients[i].fd>=0&&S.clients[i].states&&S.clients[i].update)(void)send_msg(&S.clients[i],117,b,n);}
static void update_command(const unsigned char *p,size_t n){unsigned cmd=(unsigned)ep_get_uint(p,n,2,0);char status[48];
 if(cmd==2){if(update_run("check"))fprintf(stderr,"esphomed: firmware check could not start\n");return;}
 if(cmd!=1)return;update_field("check-status","status",status,sizeof status);if(strcmp(status,"update-available")){fprintf(stderr,"esphomed: no checked firmware update to install\n");return;}
 if(update_run("install"))fprintf(stderr,"esphomed: firmware install could not start\n");}
static void privacy_poll(void){char b[32];int n=config_read(S.privacy_path,b,sizeof b),old=S.privacy;if(n<0)S.privacy=-1;else if(b[0]=='0')S.privacy=0;else if(b[0]=='1')S.privacy=1;else S.privacy=-1;if(old!=S.privacy){if(mic_muted()&&(S.turn==1||S.turn==2))stop_capture("privacy");all_states();}}
static int normalize_mac(const char *input,char *out){unsigned char b[6];unsigned n=0,high=0;int hi=-1;for(size_t i=0;input[i];i++){int x=input[i];if(x==':'||isspace((unsigned char)x))continue;if(x>='0'&&x<='9')x-='0';else if(x>='a'&&x<='f')x=x-'a'+10;else if(x>='A'&&x<='F')x=x-'A'+10;else return -1;if(hi<0)hi=x;else{if(n>=6)return -1;b[n++]=(unsigned char)(hi*16+x);high|=b[n-1];hi=-1;}}if(n!=6||hi>=0||!high||(b[0]&1))return -1;snprintf(out,18,"%02x:%02x:%02x:%02x:%02x:%02x",b[0],b[1],b[2],b[3],b[4],b[5]);return 0;}
/* Voice sounds: on unless voice_sounds is false. Listen, follow-up and error sound by default; end is opt-in.
 * voice_followup_seconds (2-15, default 6) is how long a follow-up waits for speech to start. Read at start,
 * on reload and on every settings poll, so a web change applies within seconds and reaches HA's switch. */
static void voice_sounds_load(const char *b,size_t n){static const int defaults[4]={1,1,0,1};int on=1,secs=6;if(json_get_top_level_bool(b,n,"voice_sounds",&on)!=1)on=1;S.sounds=on!=0;
 for(unsigned i=0;i<4;i++){char k[32];int v=defaults[i];snprintf(k,sizeof k,"voice_sound_%s",earcon_names[i]);if(json_get_top_level_bool(b,n,k,&v)!=1)v=defaults[i];S.sound_on[i]=v!=0;}
 if(json_get_int(b,"voice_followup_seconds",&secs)<=0||secs<2||secs>15)secs=6;S.followup_ms=(uint64_t)secs*1000U;
 {int w=1,vol=25;if(json_get_top_level_bool(b,n,"voice_whisper_replies",&w)!=1)w=1;S.whisper_on=w!=0;if(!S.whisper_on)S.whispered=0;
  if(json_get_int(b,"voice_whisper_volume",&vol)<=0||vol<10||vol>100)vol=25;S.whisper_volume=vol;}}
static void voice_sounds_poll(void){char b[16384];int n=config_read(S.config_path,b,sizeof b);if(n>0&&json_valid_object(b,(size_t)n)){voice_sounds_load(b,(size_t)n);settings_sync();}}
/* The Echo's hostname (up to 63 bytes, the "Device name" text entity) and the
 * ESPHome node name derived from it (cut to 31 bytes). A new name needs a new
 * mDNS record, or Home Assistant keeps finding the old one. */
static void node_name_set(const char *hostname){char was[sizeof S.name],name[sizeof S.hostname];size_t len;snprintf(was,sizeof was,"%s",S.name);snprintf(name,sizeof name,"%s",hostname);
 snprintf(S.hostname,sizeof S.hostname,"%s",name);len=strlen(name);if(len>31)len=31;while(len&&name[len-1]=='-')len--;name[len]=0;if(!name[0])snprintf(name,sizeof name,"libreecho");
 snprintf(S.name,sizeof S.name,"%.31s",name);snprintf(S.friendly,sizeof S.friendly,"%s",S.name);
 if(was[0]&&strcmp(was,S.name)){fprintf(stderr,"esphomed: name %s -> %s\n",was,S.name);if(S.mdns_fd>=0){close(S.mdns_fd);S.mdns_fd=-1;}S.mdns_retry=0;}}
static int load_configuration(void){char b[16384],key[45],mac[64],name[64],wake[64];int n=config_read(S.config_path,b,sizeof b);struct le_esphome_config cfg;size_t z;if(n<0||config_esphome_read(S.config_path,&cfg))return -1;
 /* The selection file is the model truth: waked and the init script read it.
  * A staged model that vanished falls back to stock and drops the stale file,
  * the same fallback libreecho-waked.init performs at start. */
 {char selection[LE_WAKE_MODEL_NAME_MAX];S.wake_model[0]=0;
  S.wake_paths_ok=S.config_path[0]&&!le_wake_model_paths_from_config(S.config_path,&S.wake_paths);
  if(S.wake_paths_ok){int sel=le_wake_model_selection_read(&S.wake_paths,selection,sizeof selection),valid=0;
   if(sel==1){char folder[400],reason[160];valid=snprintf(folder,sizeof folder,"%s/%s",S.wake_paths.models,selection)<(int)sizeof folder&&!le_wake_model_validate_directory(folder,reason,sizeof reason);}
   if(sel==1&&valid)snprintf(S.wake_model,sizeof S.wake_model,"%s",selection);
   else if(sel!=0){fprintf(stderr,"esphomed: wake model selection unavailable, using %s\n",LE_WAKE_MODEL_STOCK_NAME);(void)le_wake_model_select(&S.wake_paths,NULL);}
  }
  if(S.wake_model[0]){
   char folder[400],model[LE_WAKE_MODEL_NAME_MAX];
   snprintf(folder,sizeof folder,"%s/%s",S.wake_paths.models,S.wake_model);
   if(le_wake_model_label(folder,S.wake_phrase,sizeof S.wake_phrase,model,sizeof model)<0)S.wake_model[0]=0;
  }
  if(!S.wake_model[0]){
   snprintf(S.wake_model,sizeof S.wake_model,"%s",LE_WAKE_MODEL_STOCK_NAME);
   snprintf(S.wake_phrase,sizeof S.wake_phrase,"%s",LE_WAKE_MODEL_STOCK_PHRASE);
  }
 }
 int selected=json_get_string_top_level(b,"esphome_active_wake_word",wake,sizeof wake);if(selected<0||json_duplicate_key(b,(size_t)n,"esphome_active_wake_word"))return -1;S.active_wake=selected<=0||!!wake[0];
 if(selected>0&&wake[0]&&strcmp(wake,S.wake_model)&&config_set_string("esphome_active_wake_word",S.wake_model)<0)fprintf(stderr,"esphomed: wake model mirror could not be saved\n");
 /* Speech text sensors (#398) are off unless the owner sets esphome_speech_text_sensors; turning them off drops what was held. */
 {int speech=0;(void)json_get_bool(b,"esphome_speech_text_sensors",&speech);S.speech_text=speech!=0;if(!S.speech_text){text_set(TEXT_TRANSCRIPT_KEY,"");text_set(TEXT_REPLY_KEY,"");}}
 /* Bluetooth proxy (#496) is experimental and off unless the owner sets esphome_bluetooth_proxy: no advertised feature flags, no subscription, no btd scan. */
 {int ble=0;(void)json_get_bool(b,"esphome_bluetooth_proxy",&ble);S.ble_proxy=ble>0;if(!S.ble_proxy)le_gatt_close_all(&G);if(!S.ble_proxy)for(unsigned i=0;i<(unsigned)(sizeof S.clients/sizeof S.clients[0]);i++)le_ble_proxy_close(&B,(int)i);}
 /* Room level sensor (#399) is off unless the owner sets esphome_room_level_sensor; a reload restarts the window. */
 {int knock=0;(void)json_get_bool(b,"knock_commands",&knock);S.knock_commands=knock!=0;}
 {int room=0;(void)json_get_bool(b,"esphome_room_level_sensor",&room);S.room_level_sensor=room!=0;S.level_known=S.level_sent_ok=0;S.level_n=0;S.level_sum=0;}
 {int act=0;(void)json_get_bool(b,"esphome_sound_activity_sensor",&act);if((act!=0)!=S.sound_activity_sensor){S.sound_activity_sensor=act!=0;le_sound_activity_reset(&S.act);S.act_sent=-2;}}
 /* Voice heard is off unless esphome_voice_heard_sensor is set; min/hold are clamped, a reload forgets the last one. */
 {int on=0,min=VOICE_MIN_MS_DEFAULT,hold=VOICE_HOLD_S_DEFAULT;(void)json_get_bool(b,"esphome_voice_heard_sensor",&on);(void)json_get_int(b,"esphome_voice_heard_min_ms",&min);(void)json_get_int(b,"esphome_voice_heard_hold_seconds",&hold);
  if(min<100)min=100;if(min>1000)min=1000;if(hold<10)hold=10;if(hold>600)hold=600;S.voice_sensor=on!=0;S.voice_min_ms=min;S.voice_hold_s=hold;S.voice_at=S.voice_yield_until=0;S.voice_n=S.voice_active_n=0;S.voice_sent_known=0;}
 {int sound=0;(void)json_get_bool(b,"sound_events",&sound);S.sound_events=sound!=0;}
 /* esphome_server_wake: Home Assistant runs wake detection on a continuous stream. Absent or invalid means off. */
 {int server=0;S.server_wake=json_get_bool(b,"esphome_server_wake",&server)>0&&server;S.server_fails=0;S.server_error[0]=0;}
 voice_sounds_load(b,(size_t)n);
 /* Home Assistant is the only voice pipeline, so it owns the device unless
  * the owner turned the integration off: the web API then persists
  * voice_pipeline_mode "off". Any other saved mode, or none, is Home
  * Assistant (api.c and watchdogd apply the same rule). */
 {char pipeline[32];
  S.ha_selected=!(json_get_string_top_level(b,"voice_pipeline_mode",pipeline,sizeof pipeline)>0&&!strcmp(pipeline,"off"));}memcpy(key,cfg.esphome_noise_key,sizeof key);
 /* Like an ESPHome YAML `api: encryption: key:`, the satellite always owns a
  * key. Generate one on first start so the owner can copy it from the web UI
  * into Home Assistant; a key Home Assistant later pushes replaces it. */
 if(!key[0]&&!S.plaintext){unsigned char fresh[32];size_t fz;int fd=open("/dev/urandom",O_RDONLY|O_CLOEXEC),got=fd>=0&&read(fd,fresh,32)==32;if(fd>=0)close(fd);
  if(!got||mbedtls_base64_encode((unsigned char*)key,sizeof key,&fz,fresh,32)||fz!=44||config_set_string("esphome_noise_key",key)){mbedtls_platform_zeroize(fresh,32);mbedtls_platform_zeroize(key,sizeof key);return -1;}
  key[44]=0;mbedtls_platform_zeroize(fresh,32);n=config_read(S.config_path,b,sizeof b);if(n<0)return -1;}
 S.provisioned=!!key[0];memset(S.psk,0,32);if(S.provisioned&&(mbedtls_base64_decode(S.psk,32,&z,(unsigned char*)key,44)||z!=32)){mbedtls_platform_zeroize(key,sizeof key);return -1;}mbedtls_platform_zeroize(key,sizeof key);mbedtls_platform_zeroize(&cfg,sizeof cfg);
 {int on=0,was=S.noise_suppression;S.noise_suppression=json_get_top_level_bool(b,(size_t)n,"voice_noise_suppression",&on)==1&&on;if(S.noise_suppression&&!was)le_voice_ns_reset(&S.ns);if(S.noise_suppression!=was)fprintf(stderr,"esphomed: noise suppression %s\n",S.noise_suppression?"on":"off");}
 {char room[64];S.room[0]=0;if(json_get_string(b,"room",room,sizeof room)==1&&strlen(room)<=48){size_t i;for(i=0;room[i]&&(unsigned char)room[i]>=0x20&&room[i]!=0x7f&&room[i]!='"'&&room[i]!='\\';i++){}if(!room[i]&&i<sizeof S.room)memcpy(S.room,room,i+1);}}
 if(!S.mac[0]){if(json_get_string(b,"wifi_mac",mac,sizeof mac)>0&&mac[0]){if(normalize_mac(mac,S.mac))return -1;}else{static const char *fields[]={"mac_addr","macaddr","wifi_mac","wifi_mac_addr","mac"};int found=0;for(unsigned i=0;i<5;i++){char path[512];if(snprintf(path,sizeof path,"%s/%s/value",S.idme_path,fields[i])>=(int)sizeof path)return -1;if(config_read(path,mac,sizeof mac)>0&&!normalize_mac(mac,S.mac)){found=1;break;}}if(!found)return -1;}}
 /* The node name follows the saved hostname, re-read on every reload so a
  * rename in the web UI reaches Home Assistant without a reboot (--name pins
  * it). An Echo never named, or saved as the old shared "libreecho", is
  * libreecho-<last 4 MAC hex digits>, the same name the web daemon gives the
  * kernel hostname (esphome_name.h). Over-long names are cut to 31 bytes. */
 if(!S.name_pinned){
  if(json_get_string(b,"hostname",name,sizeof name)<=0||le_hostname_is_generic(name)||!le_name_valid(name)){if(le_default_hostname(S.mac,name,sizeof name))snprintf(name,sizeof name,"libreecho");}
  node_name_set(name);}
 else if(!S.friendly[0])snprintf(S.friendly,sizeof S.friendly,"%s",S.name);
 return 0;
}
static void mdns_tick(unsigned port){if(!S.ha_selected){if(S.mdns_fd>=0){close(S.mdns_fd);S.mdns_fd=-1;}return;}if(S.mdns_fd>=0){if(le_mdns_receive(S.mdns_fd)<0){close(S.mdns_fd);S.mdns_fd=-1;S.mdns_retry=S.now+1000;}return;}if(S.now<S.mdns_retry)return;struct le_mdns_esphome_metadata m;memset(&m,0,sizeof m);snprintf(m.version,sizeof m.version,"2026.9.0");snprintf(m.mac,sizeof m.mac,"%s",S.mac);snprintf(m.platform,sizeof m.platform,"LibreEcho");snprintf(m.board,sizeof m.board,"radar-puffin");snprintf(m.network,sizeof m.network,"wifi");snprintf(m.friendly_name,sizeof m.friendly_name,"%s",S.friendly);snprintf(m.api_encryption,sizeof m.api_encryption,"%s",LE_MDNS_ESPHOME_NOISE);snprintf(m.project_name,sizeof m.project_name,"libreecho.satellite");snprintf(m.project_version,sizeof m.project_version,"0.14.0");S.mdns_fd=le_mdns_register_esphome(S.mdns_path,port,&m);S.mdns_retry=S.now+1000;}
int main(int argc,char **argv){const char *bind_addr="0.0.0.0";unsigned port=6053;struct sockaddr_in a;int listener;
 if(argc==7&&(!strcmp(argv[1],"--health-check")||!strcmp(argv[1],"--process-check"))){
  char *end;unsigned long p;if(!le_eh_decimal(argv[4]))return 2;p=strtoul(argv[4],&end,10);if(*end||p<1||p>65535)return 2;
  return le_esphome_health(argv[2],argv[3],argv[5],(unsigned)p,argv[6],!strcmp(argv[1],"--process-check"))?0:1;
 }
 memset(&S,0,sizeof S);le_ble_proxy_init(&B);S.owner=-1;S.mdns_fd=-1;S.muted=1;S.privacy=-1;S.radio_state=1;S.active_wake=1;S.restore_volume=66;S.volume_want=-1;le_sleep_init(&S.sleep);S.sleep_volume_sent=-1;S.turn_limit=120000;S.lux=S.lux_sent=-1;S.stop_armed=-1;S.spoken_sent=-1;S.wifi_dbm=S.wifi_sent=WIFI_NONE;snprintf(S.wireless_path,sizeof S.wireless_path,"/proc/net/wireless");snprintf(S.update_root,sizeof S.update_root,"/data/libreecho/update");snprintf(S.update_helper,sizeof S.update_helper,"/usr/local/sbin/libreecho-update-fetch");S.led_r=S.led_g=S.led_b=255;S.led_brightness=100;
 S.config_path=getenv("LE_CONFIG_PATH");if(!S.config_path||!S.config_path[0])S.config_path="/etc/libreecho/web-config.json";S.status_path="/run/libreecho/esphome-status.json";snprintf(S.ha_seen_path,sizeof S.ha_seen_path,"/data/libreecho/config/esphome-ha-last-seen");S.control_path="/run/libreecho/esphome-control.sock";S.agent_path=LE_ADAPTER_AGENT_SOCK;S.control_fd=-1;S.audio_path="/run/libreecho/audio.sock";S.wake_path="/run/libreecho/wakeword.sock";S.radio_path="/run/libreecho/radio.sock";S.timer_path="/run/libreecho/timer.sock";S.led_path="/run/libreecho/led.sock";S.mic_path=LE_ADAPTER_MIC_SOCK;S.mdns_path=LE_MDNS_SOCKET;S.bus_path="/run/libreecho-audio/system.pcm";S.privacy_path="/sys/devices/platform/amz_privacy/privacy_state";S.sendspin_path="/run/libreecho/sendspin.sock";S.media_status_path="/run/libreecho-audio/status.json";S.idme_path="/sys/firmware/devicetree/base/idme";S.wake_init_path=WAKE_INIT_DEFAULT;
 for(unsigned i=0;i<CLIENTS;i++)S.clients[i].fd=-1;for(unsigned i=0;i<JOBS;i++)S.jobs[i].fd=-1;S.wake.fd=S.mic.fd=S.timer_cleanup.fd=S.speech.fd=S.aimq.fd=-1;S.speech_reactive=1;S.ring_aim=1;S.button_fd=-1;esp_playback_init(&S.playback);le_intercom_init(&S.ic);S.ic_bus=-1;S.ic_port=LE_INTERCOM_PORT;
 snprintf(S.button_path,sizeof S.button_path,"%s",LE_ADAPTER_BUTTON_EVENT_SOCK);
 for(int i=1;i<argc;i++){const char *v=i+1<argc?argv[i+1]:NULL;if(!strcmp(argv[i],"--plaintext")){S.plaintext=1;continue;}if(!v)return 2;
 if(!strcmp(argv[i],"--port")){char *end;unsigned long p=strtoul(v,&end,10);if(*end||p<1||p>65535)return 2;port=(unsigned)p;}
 else if(!strcmp(argv[i],"--bind")||!strcmp(argv[i],"--listen"))bind_addr=v;else if(!strcmp(argv[i],"--config"))S.config_path=v;else if(!strcmp(argv[i],"--status-file"))S.status_path=v;else if(!strcmp(argv[i],"--ha-seen-file")){if(strlen(v)>=sizeof S.ha_seen_path)return 2;snprintf(S.ha_seen_path,sizeof S.ha_seen_path,"%s",v);}else if(!strcmp(argv[i],"--control-socket"))S.control_path=v;
 else if(!strcmp(argv[i],"--audio-socket"))S.audio_path=v;else if(!strcmp(argv[i],"--agent-socket"))S.agent_path=v;else if(!strcmp(argv[i],"--wake-socket"))S.wake_path=v;else if(!strcmp(argv[i],"--radio-socket"))S.radio_path=v;else if(!strcmp(argv[i],"--timer-socket"))S.timer_path=v;else if(!strcmp(argv[i],"--led-socket"))S.led_path=v;else if(!strcmp(argv[i],"--mic-socket"))S.mic_path=v;else if(!strcmp(argv[i],"--mdns-socket"))S.mdns_path=v;else if(!strcmp(argv[i],"--button-socket")){if(strlen(v)>=sizeof S.button_path)return 2;snprintf(S.button_path,sizeof S.button_path,"%s",v);}else if(!strcmp(argv[i],"--audio-bus"))S.bus_path=v;else if(!strcmp(argv[i],"--intercom-port"))S.ic_port=(unsigned)atoi(v);else if(!strcmp(argv[i],"--intercom-peer-port"))S.ic_peer_port=(unsigned)atoi(v);else if(!strcmp(argv[i],"--privacy-state"))S.privacy_path=v;else if(!strcmp(argv[i],"--bluetooth-address"))S.bt_address_path=v;else if(!strcmp(argv[i],"--ble-gatt-socket"))S.ble_gatt_socket=v;else if(!strcmp(argv[i],"--sendspin-socket"))S.sendspin_path=v;else if(!strcmp(argv[i],"--media-status"))S.media_status_path=v;else if(!strcmp(argv[i],"--tls-ca"))S.ca_path=v;else if(!strcmp(argv[i],"--idme-root"))S.idme_path=v;else if(!strcmp(argv[i],"--waked-init"))S.wake_init_path=v;
 else if(!strcmp(argv[i],"--light-sensor")){if(!v[0]||strlen(v)>=sizeof S.light_path)return 2;snprintf(S.light_path,sizeof S.light_path,"%s",v);}
 else if(!strcmp(argv[i],"--update-root")){if(!v[0]||strlen(v)>=sizeof S.update_root)return 2;snprintf(S.update_root,sizeof S.update_root,"%s",v);}
 else if(!strcmp(argv[i],"--update-helper")){if(!v[0]||strlen(v)>=sizeof S.update_helper)return 2;snprintf(S.update_helper,sizeof S.update_helper,"%s",v);}
 else if(!strcmp(argv[i],"--wireless")){if(!v[0]||strlen(v)>=sizeof S.wireless_path)return 2;snprintf(S.wireless_path,sizeof S.wireless_path,"%s",v);}
 else if(!strcmp(argv[i],"--name")){if(strlen(v)>=sizeof S.name)return 2;snprintf(S.name,sizeof S.name,"%s",v);S.name_pinned=1;}else if(!strcmp(argv[i],"--hostname-file")){if(!v[0]||strlen(v)>=sizeof S.hostname_path)return 2;snprintf(S.hostname_path,sizeof S.hostname_path,"%s",v);}else if(!strcmp(argv[i],"--mac")){if(normalize_mac(v,S.mac))return 2;}
 else if(!strcmp(argv[i],"--turn-timeout-ms")){char *end;unsigned long p=strtoul(v,&end,10);if(*end||p<100||p>120000)return 2;S.turn_limit=p;}else return 2;i++;}
 if(!S.ic_port||S.ic_port>65535||S.ic_peer_port>65535)return 2;if(!S.ic_peer_port)S.ic_peer_port=S.ic_port;
 /* --ble-gatt-socket: a fake peripheral on an AF_UNIX socket stands in for the radio (tests). */
 le_gatt_init(&G,gatt_send,S.ble_gatt_socket?le_gatt_open_unix:le_gatt_open_l2cap,(void*)S.ble_gatt_socket);
 ha_seen_load();if(le_voice_ns_init(&S.ns,LE_VOICE_NS_DEFAULT_ATTENUATION_DB))return 1;
 /* A hold left by a crashed predecessor goes at once (the engine also ages it out). */
 duck_paths();if(S.duck_hold_path[0])(void)unlink(S.duck_hold_path);
 if(load_configuration()){fprintf(stderr,"esphomed: invalid config or missing stable MAC\n");return 1;}
 /* Explicit diagnostics never overrides a provisioned key. */
 memset(&a,0,sizeof a);a.sin_family=AF_INET;a.sin_port=htons((uint16_t)port);if(inet_pton(AF_INET,bind_addr,&a.sin_addr)!=1)return 2;
 listener=socket(AF_INET,SOCK_STREAM|SOCK_NONBLOCK|SOCK_CLOEXEC,0);int yes=1;if(listener<0)return 1;(void)setsockopt(listener,SOL_SOCKET,SO_REUSEADDR,&yes,sizeof yes);if(bind(listener,(struct sockaddr*)&a,sizeof a)||listen(listener,CLIENTS)){close(listener);return 1;}
 {struct stat st;if(fstat(listener,&st)||!le_eh_start((int)getpid(),S.process_start)||!le_eh_boot(S.boot_id)){close(listener);return 1;}snprintf(S.listener_inode,sizeof S.listener_inode,"%llu",(unsigned long long)st.st_ino);S.listener_port=port;}
 signal(SIGINT,sigstop);signal(SIGTERM,sigstop);signal(SIGHUP,sigstop);signal(SIGPIPE,SIG_IGN);S.now=now_ms();
 /* Without the button socket the satellite still runs; only button events are lost. */
 S.button_fd=button_socket_open(S.button_path);if(S.button_fd<0)fprintf(stderr,"esphomed: button event socket unavailable; hardware button events disabled\n");
 /* timerd outlives this process. Fence replacement events until a retried
  * reserved clear is ACKed, including recovery after SIGKILL/power loss. */
 timer_owner_end();S.ready=1;status_write();
 /* A previous process may have left its light overlay on the ring; HA starts from off. */
 led_apply();
 /* A set_ring overlay from before a restart must not run on: HA starts from off. */
 (void)job(S.led_path,"pattern","{\"name\":\"stop\",\"owner\":\"" SERVICE_RING_OWNER "\"}",0,0);
 while(running){struct pollfd fds[2+CLIENTS];fds[0]=(struct pollfd){listener,POLLIN,0};for(unsigned i=0;i<CLIENTS;i++)fds[i+1]=(struct pollfd){S.clients[i].fd,(short)(POLLIN|(S.clients[i].tx_n?POLLOUT:0)),0};fds[1+CLIENTS]=(struct pollfd){S.button_fd,POLLIN,0};int ready=poll(fds,2+CLIENTS,10);S.now=now_ms();if(ready<0&&errno!=EINTR)break;
 if(reload_config){reload_config=0;for(unsigned i=0;i<CLIENTS;i++)client_close(i);if(load_configuration())break;}
 if(fds[0].revents&POLLIN){for(unsigned n=0;n<4;n++){int fd=accept(listener,NULL,NULL);if(fd<0)break;int flags=fcntl(fd,F_GETFL,0);if(flags<0||fcntl(fd,F_SETFL,flags|O_NONBLOCK)<0){close(fd);continue;}unsigned idx;for(idx=0;idx<CLIENTS;idx++)if(S.clients[idx].fd<0)break;if(idx==CLIENTS){close(fd);continue;}struct client *c=&S.clients[idx];memset(c,0,sizeof *c);c->fd=fd;c->mode=-1;c->deadline=S.now+15000;c->last_seen=S.now;en_init(&c->noise);}}
 for(unsigned i=0;i<CLIENTS;i++)client_tick(i,fds[i+1].revents);
 if(S.button_fd>=0&&(fds[1+CLIENTS].revents&POLLIN))button_tick();
 if(S.now>=S.settings_poll+SETTINGS_POLL_MS){S.settings_poll=S.now;voice_sounds_poll();hs_poll();(void)job(S.led_path,"status","{}",10,0);(void)job(S.wake_path,"status","{}",11,0);(void)job(S.agent_path,"voice_history_generation","{}",HISTORY_GENERATION_KIND,0);room_poll();}
 if(S.now>=S.last_status_poll+250){S.last_status_poll=S.now;privacy_poll();light_poll();media_poll();wifi_poll();update_poll();hs_sunrise_tick();alarm_poll();(void)job(S.audio_path,"status","{}",1,0);(void)job(S.radio_path,"status","{}",2,0);}
 if(S.now>=S.sendspin_poll+SENDSPIN_POLL_MS){S.sendspin_poll=S.now;if(job(S.sendspin_path,"status","{}",JOB_SENDSPIN,0)&&++S.sendspin_misses>=3)S.sendspin_connected=S.sendspin_playing=0;}
 jobs_tick();media_volume_tick();wake_restart_tick();wake_install_tick();ble_tick();le_gatt_tick(&G,S.now);led_tick();dnd_sync();action_ring_tick();spoken_audio_tick();stop_arm_tick();level_tick();activity_tick();
voice_tick();if(S.now>=S.wake_retry){if(S.wake.fd<0)(void)io_open(&S.wake,S.wake_path,"subscribe","{}",0);if(S.mic.fd<0)(void)io_open(&S.mic,S.wake_path,"stream_audio","{}",0);S.wake_retry=S.now+1000;}
 stream_tick(&S.mic,1);stream_tick(&S.wake,0);control_tick();capture_tick();intercom_tick();sleep_tick();
 if(!S.turn&&S.owner>=0)(void)server_listen_start();
 duck_hold_tick();
 if(S.turn&&S.now>S.turn_deadline)cancel_turn("timeout");
 if(S.followup_deadline&&S.now>S.followup_deadline&&(S.turn==1||S.turn==2)){fprintf(stderr,"esphomed: follow-up heard no speech\n");cancel_turn("no_reply");}
 /* next_url is set only while a preannounce plays: the announcement follows whether the chime finished or failed. */
 if(S.playing){int rc=esp_playback_tick(&S.playback,S.now);if(rc){playback_stopped();if(S.next_url[0]){char next[1024];snprintf(next,sizeof next,"%s",S.next_url);S.next_url[0]=0;if(playback_start(next)<0)turn_clear("playback_error",1);}else if(rc<0)turn_clear("playback_error",1);else completed();}}
 speech_tick();aim_tick();auto_restart_tick();
 /* Thinking: the reply is coming, so power the speaker output up now (about
  * 1.2 s) behind STT and the LLM instead of after the reply's first byte.
  * A turn that started while music played keeps the system bus fed for its
  * whole length, so the engine ducks media from wake through the reply. */
 if(!S.playing&&S.turn==3)esp_playback_warm(&S.playback,S.bus_path,S.now);
 mdns_tick(port);
 }
 S.ready=0;{int back=le_sleep_cancel(&S.sleep);if(back>=0){uint64_t limit=S.now+500;media_volume_send(back);while(S.now<limit){jobs_tick();(void)poll(NULL,0,10);S.now=now_ms();}}}
 le_gatt_close_all(&G);for(unsigned i=0;i<CLIENTS;i++)client_close(i);
 close(listener);if(S.button_fd>=0){close(S.button_fd);unlink(S.button_path);S.button_fd=-1;}intercom_hang_up("exit",1);intercom_bus_close();io_close(&S.wake);io_close(&S.mic);esp_playback_close(&S.playback);duck_release();if(S.mdns_fd>=0)close(S.mdns_fd);if(S.control_fd>=0){close(S.control_fd);(void)unlink(S.control_path);}
 /* No new owners/events during shutdown. Retire unsent jobs, settle sent
  * ones, then clear via the reserved slot. Adapter outage must not hang exit;
  * the next startup keeps its cleanup fence until it receives an ACK. */
 S.now=now_ms();timer_owner_end();
 for(unsigned i=0;i<JOBS;i++)if(S.jobs[i].kind!=JOB_TIMER_RETIRED)io_close(&S.jobs[i]);
 uint64_t cleanup_limit=S.now+1500;
 while(S.timer_pending&&S.now<cleanup_limit){jobs_tick();if(S.timer_pending)(void)poll(NULL,0,10);S.now=now_ms();}
 for(unsigned i=0;i<JOBS;i++)io_close(&S.jobs[i]);io_close(&S.timer_cleanup);io_close(&S.speech);io_close(&S.aimq);mbedtls_platform_zeroize(S.psk,sizeof S.psk);return 0;
}
