#ifndef LE_BACKEND_H
#define LE_BACKEND_H

#include <stddef.h>
#include <stdint.h>
#include "room_eq.h"
/* Do not disturb settings, src/dnd.h. */
struct le_dnd; struct le_backend;
int le_get_dnd(struct le_backend*,struct le_dnd*,int*); int le_set_dnd(struct le_backend*,const struct le_dnd*);

#define LE_TEXT 64
#define LE_MAX_WIFI 12
#define LE_MAX_LOGS 128
#define LE_MAX_CPUS 8
#define LE_MAX_BLUETOOTH_DEVICES 24
#define LE_LED_PIXELS 12
#define LE_MEDIA_TEXT 192

enum le_result { LE_OK=0, LE_INVALID=-1, LE_NOT_SUPPORTED=-2, LE_IO=-3, LE_BUSY=-4, LE_AUTH=-5 };

struct le_cpu_state { int online, utilization, frequency_khz; };
struct le_system_status { double uptime; int cpu, memory, storage, temperature; /* Ambient light in lux, or -1 when the board has no usable sensor. */ int light_lux; int memory_used_mb, memory_total_mb; int storage_used_mb, storage_total_mb, storage_available; char storage_state[32], device_state[24]; size_t cpu_count; struct le_cpu_state cpus[LE_MAX_CPUS]; };
/* factory_mac is the MAC recorded in idme, empty when it could not be read.
   mac_source names where it came from, so an image whose idme spells the
   field differently can be identified from the API rather than guessed at. */
struct le_device_info { char name[LE_TEXT], hostname[LE_TEXT], model[LE_TEXT], serial[LE_TEXT], os_version[32], kernel[64], hardware_revision[32], backend[16], factory_mac[24], mac_source[32]; };
struct le_audio_state { int volume, microphone_gain, notification_volume, muted, startup_sound, amplifier_on, output_available; char tts_voice[32];
 /* Music volume leveling (audio engine AVL); 1 = on, the stock default. */
 int volume_leveling;
 /* Separate assistant-reply volume (#409). reply_volume_custom 0: replies
    follow the master and reply_volume equals volume; 1: their own level. */
 int reply_volume, reply_volume_custom;
 /* Residual media level while ducked under higher-priority audio (voice
    turns, announcements), percent 0-100. duck_percent_custom 0: the audio
    engine's compiled default applies; 1: the owner's level. */
 int duck_percent, duck_percent_custom;
 /* Mic array mixing mode for the voice stream: beamformer (default), average or single. */
 char microphone_mix[16];
 /* Array lane (0-6) used by the single mode; -1 is automatic (lowest selected lane). */
 int microphone_lane;
 /* Learned null toward steady noise (mic_beamformer.h le_beamformer_null); off by default. */
 int microphone_null;
 /* Dev settings kept by micd: echo cancelling on each microphone before the
    beamformer (waked does it, see mic_lanes.h), and the ring following
    voice without a wake (ledd). Off by default. */
 int microphone_lane_aec;
 int ring_follow_voice;
 /* Dev setting kept by micd: microphones feeding the beams (and the
    per-microphone cancelling), 4 (stock speech set), 6 (ring) or 7. */
 int microphone_beam_mics;
 /* Owner four-band equaliser (owner_eq.h): band gains in half-decibels
    (bass, low_mid, high_mid, treble; -12..12 = -6..+6 dB) and the display
    preset name ("" means flat). boost_db is the speaker boost: 0, 3 or 6. */
 int eq_halves[4]; char eq_preset[16]; int boost_db;
 /* Room equaliser (room_eq.h): measured peaking filters and whether they
    apply; room_sweep_playing while the calibration sweep plays. */
 struct le_room_eq room; int room_sweep_playing; };
struct le_light_state { int available, lux, calibrated_lux, ch0, ch1, gain, integration_us, auto_gain, powered; char bus[32]; };
struct le_led_profile { uint8_t r,g,b; int brightness, animation_speed; };
struct le_led_pixel { uint8_t r,g,b; };
/* Sleep/nursery lighting and the portable output stage. idle_mode is the
   dark/idle policy; sleep_light is the light the sleep timer drives. output
   and music mirror what ledd reports so the API never invents values. */
struct le_led_sleep {
    char mode[8];
    int active, brightness, period_ms, timer_minutes, remaining_ms, restore_on_boot;
};
struct le_led_output {
    int effective_brightness, frame_load, max_load, limited, slew_limited;
};
struct le_led_music {
    char grammar[24], effect[24];
    int active;
    unsigned session;
};
/* A sleep-light update. `mode` is mandatory; a negative numeric field means
   "not supplied", which is distinct from a supplied-but-invalid value. */
struct le_led_sleep_request {
    char mode[8];
    int brightness, period_ms, timer_minutes, restore_on_boot;
};
struct le_led_state {
    struct le_led_profile current, boot, listening, thinking, error, dnd;
    /* Night is a cap applied on a local-time schedule, not an animation the
       daemon switches to, so it carries its window alongside the colour. */
    struct le_led_profile night;
    int night_enabled, night_active, night_start_minute, night_end_minute;
    int animation_active, animation_profile, pattern_active;
    int visualizer_enabled, visualizer_active;
    /* The ring follows the assistant's voice while a reply plays; on by default. */
    int speech_reactive;
    /* Its look: "glow" (default), "bloom" or "drift". */
    char speech_style[8];
    /* Listening and speaking light leans towards the talker (micd beam direction); on by default. */
    int ring_aim;
    /* Music visualizer look: "lively" (default), or the calm album-coloured "tide", "breathe", "drift" or "bands". */
    char music_style[8];
    /* The ring follows the room light (light sensor); off by default. The last lux read (-1 none)
       and the share of the brightness drawn now, 25-100 %. */
    int auto_brightness, room_lux, room_scale_percent;
    char pattern[16], visualizer_owner[32], visualizer_mood[16];
    uint8_t visualizer_levels[LE_LED_PIXELS];
    struct le_led_pixel pixels[LE_LED_PIXELS];
    int idle_mode;
    /* Idle auto-off (UI #323): 0 (off), 5, 10, 30 or 60 minutes; whether the
       base idle ring is currently dark because of it. */
    int idle_auto_off_minutes, idle_asleep;
    struct le_led_sleep sleep_light;
    struct le_led_output output;
    struct le_led_music music;
};
struct le_wifi_network {
    char ssid[LE_TEXT], security[32], capabilities[128], band[16];
    int signal, rssi_dbm, frequency_mhz, channel, wpa2_attempt;
};
struct le_wifi_scan { struct le_wifi_network networks[LE_MAX_WIFI]; size_t count; };
struct le_wifi_credentials { char ssid[LE_TEXT], password[128], security[16]; };
/* Recovery AP status mirrored from networkd. psk_path is deliberately absent:
   it is an internal path and must never reach public status, and the PSK
   itself is never stored here. */
struct le_recovery_status {
    char mode[24], trigger[24], ssid[LE_TEXT], reason[64], error[64], led_owner[32];
    /* Portal IPv4 of the recovery AP. Not a secret: the address captive clients
       are leased and resolved to; the web layer builds its redirect from it. */
    char ap_address[32];
    int available, secret_available, enabled, net_configured;
    int auto_enabled, auto_pending, rate_count, children;
    long long auto_timeout_ms, auto_countdown_ms;
};
struct le_network_state {
    char state[24], connectivity[24], recovery_stage[24];
    /* factory_* is what idme records for this board; the plain field is what
       the interface is using now. They differ whenever the driver invents an
       address instead of taking the board's, which is what makes the device
       land on a new DHCP lease after most reboots. */
    char wifi_mac[24], wifi_mac_factory[24], bt_mac[24], bt_mac_factory[24];
    char ssid[LE_TEXT], ip[48], gateway[48], dns[96], hostname[LE_TEXT];
    int signal, rssi_dbm, internet, dhcp, ssh, api_lan;
    int gateway_reachable, liveness_failures;
    char mode[24];
    struct le_recovery_status recovery;
};
struct le_wake_word_state { char wake_word[LE_TEXT], model_status[24]; int enabled, sensitivity, cooldown_ms, detected_count, cpu_cost, memory_cost_mb; int health_available, model_loaded, capture_active, capture_age_ms, inference_active, inference_age_ms; unsigned long long processed_frames; int stop_sensitivity; };
struct le_bluetooth_device { char address[18], name[LE_TEXT]; int type, rssi, rssi_valid, paired, connected; };
struct le_bluetooth_pairing { char address[18], method[24]; int type; unsigned int value; };
struct le_bluetooth_state {
    /* address is the adapter's current one, factory what idme records for the
       board; they differ when the controller was never given the board's. */
    char address[24], address_factory[24];
    char state[32], transport[32], hci[32], local_name[LE_TEXT], last_error[96];
    char last_disconnect_reason[48], last_connect_failed_status[48];
    char profile_state[24], profile_error[96];
    int available, enabled, activation_attempted, scanning, pairing, pairing_mode;
    int classic, le, ssp, secure_connection, connectable, discoverable, bondable;
    int profile_sdp, profile_a2dp_sink, profile_avrcp, profile_rfcomm;
    int profile_bnep, profile_hidp;
    size_t discovered_count, known_count;
    struct le_bluetooth_device discovered[LE_MAX_BLUETOOTH_DEVICES];
    struct le_bluetooth_device known[LE_MAX_BLUETOOTH_DEVICES];
    struct le_bluetooth_pairing pending_pairing;
};
struct le_airplay_state {
    int available, enabled, nqptp_running, shairport_running, playing;
    char playback_state[24], source[32];
    char title[LE_MEDIA_TEXT+1], artist[LE_MEDIA_TEXT+1], album[LE_MEDIA_TEXT+1];
};
/* Sendspin player (Music Assistant multiroom). installed/enabled/running come
   from the audio controller; the rest from the player itself and are false
   or empty when it is not running. Pairing secrets are never part of this. */
struct le_sendspin_state {
    int installed, enabled, running;
    int listening, discoverable, connected, paired, streaming, time_synced;
    int volume, muted;
    /* Owner's "play without pairing" choice (off by default). */
    int unpaired_access;
    char server[64];
};
/* What radiod is doing. title and station are whatever the stream said about
   itself over ICY; both are empty when it said nothing, and nothing here
   invents a substitute. */
struct le_radio_status {
    int playing;
    /* True only when radiod was built with the Opus decoder. The API gates an
       Opus launch on this; a status that omits it reads as false. */
    int opus;
    char url[512];
    char title[LE_MEDIA_TEXT+1], station[LE_MEDIA_TEXT+1];
};
struct le_playback_state {
    char state[24], source[32];
    int media_active, system_active, announcement_active, alarm_active;
    int metadata_available;
    char title[LE_MEDIA_TEXT+1], artist[LE_MEDIA_TEXT+1], album[LE_MEDIA_TEXT+1];
    /* Music Assistant (Sendspin) only: track length and position in ms (a
       duration of 0 is unknown or a live stream), the album cover counter (0 none;
       it changes with every new cover), and which transport requests the
       server says it serves. */
    int duration_ms, position_ms;
    unsigned artwork;
    int can_play, can_pause, can_next, can_previous;
};
/* One entry from the timer daemon's schedule. */
struct le_timer_entry {
    unsigned id;
    char kind[16];
    char state[16];
    long seconds_remaining;
    char label[48];
    /* Alarms and reminders: the repeat mask (bit 0 Sunday, zero for one-off)
       and the local time they are set for. Hour and minute are -1 for
       countdowns. */
    unsigned repeat_days;
    int hour;
    int minute;
};
struct le_timer_list {
    struct le_timer_entry items[16];
    int count, ringing, missed, available;
};
struct le_backend;
struct le_timer_list;

int le_backend_init(struct le_backend **out, const char *mode, const char *mock_path, const char *config_path, unsigned seed);
void le_backend_destroy(struct le_backend *b);
const char *le_backend_mode(struct le_backend *b);
const char *le_result_code(int rc);
int le_get_system_status(struct le_backend*,struct le_system_status*); int le_get_device_info(struct le_backend*,struct le_device_info*);
int le_get_audio_state(struct le_backend*,struct le_audio_state*); int le_set_volume(struct le_backend*,int); int le_set_microphone_gain(struct le_backend*,int); int le_set_microphone_muted(struct le_backend*,int); int le_play_test_tone(struct le_backend*); int le_set_tts_voice(struct le_backend*,const char*); int le_set_volume_leveling(struct le_backend*,int); int le_set_reply_volume(struct le_backend*,int,int); int le_set_duck_percent(struct le_backend*,int,int); int le_set_microphone_mix(struct le_backend*,const char*); int le_set_microphone_lane(struct le_backend*,int); int le_set_microphone_null(struct le_backend*,int); int le_set_microphone_dev(struct le_backend*,const char*,int); int le_announce(struct le_backend*,const char*); int le_stop_speech(struct le_backend*); int le_simulate_audio(struct le_backend*,const char*); int le_radio_play(struct le_backend*,const char*); int le_radio_stop(struct le_backend*); int le_radio_playing(struct le_backend*,struct le_radio_status*); int le_set_do_not_disturb(struct le_backend*,int);
/* Owner equaliser: preset is a canonical name from owner_eq.h ("custom"
   included), halves the four band gains; LE_INVALID outside the rules. */
int le_set_owner_eq(struct le_backend*,const char*preset,const int halves[4]); int le_set_speaker_boost(struct le_backend*,int db);
/* Room equaliser: LE_INVALID outside room_eq.h's limits. le_room_sweep plays
   the calibration sweep `repeats` (1-16) times; repeats 0 stops it. */
int le_set_room_eq(struct le_backend*,const struct le_room_eq*); int le_room_sweep(struct le_backend*,int repeats);
/* Identifying chord for slot of slots (room_eq.h LE_ROOM_IDENT_*). */
int le_room_ident(struct le_backend*,int slot,int slots);
int le_get_led_state(struct le_backend*,struct le_led_state*); int le_set_led_colour(struct le_backend*,uint8_t,uint8_t,uint8_t); int le_set_led_brightness(struct le_backend*,int); int le_set_led_visualizer_enabled(struct le_backend*,int); int le_set_boot_led(struct le_backend*,const struct le_led_profile*); int le_set_led_profile(struct le_backend*,const char*,const struct le_led_profile*); int le_set_led_night(struct le_backend*,int,int,int); int le_run_led_test(struct le_backend*); int le_get_light_state(struct le_backend*,struct le_light_state*);
/* auto_off_minutes: 0, 5, 10, 30 or 60; -1 leaves the stored value unchanged. */
int le_set_led_idle_mode(struct le_backend*,const char*,int auto_off_minutes);
int le_set_led_sleep(struct le_backend*,const struct le_led_sleep_request*);
int le_set_led_speech_reactive(struct le_backend*,int enabled);
/* style: "glow", "bloom" or "drift". */
int le_set_led_speech_style(struct le_backend*,const char*style);
int le_set_led_ring_aim(struct le_backend*,int enabled);
/* style: "lively", "tide", "breathe", "drift" or "bands". */
int le_set_led_music_style(struct le_backend*,const char*style);
int le_set_led_auto_brightness(struct le_backend*,int enabled);
 int le_play_sound_sample(struct le_backend*,const char*);int le_get_network_state(struct le_backend*,struct le_network_state*); int le_scan_wifi(struct le_backend*,struct le_wifi_scan*); int le_connect_wifi(struct le_backend*,const struct le_wifi_credentials*); int le_disconnect_wifi(struct le_backend*); int le_set_hostname(struct le_backend*,const char*);
/* Portal probe with a bounded adapter I/O timeout (falls back to the normal
   network op on a backend that does not implement it). */
int le_network_portal(struct le_backend*,struct le_network_state*);
int le_recovery_configure(struct le_backend*,int,int,int);
int le_recovery_prepare(struct le_backend*,char*,size_t);
int le_recovery_stop(struct le_backend*);
int le_get_wake_word_state(struct le_backend*,struct le_wake_word_state*); int le_set_wake_word(struct le_backend*,const char*); int le_set_wake_word_sensitivity(struct le_backend*,int); /* Threshold tuner commands for waked: tuner_watch, tuner_forget, set_stop_sensitivity ({"sensitivity":N}). */ int le_tuner_command(struct le_backend*,const char*,const char*); int le_test_wake_word(struct le_backend*);
int le_get_bluetooth_state(struct le_backend*,struct le_bluetooth_state*); int le_set_bluetooth_enabled(struct le_backend*,int);
int le_bluetooth_scan(struct le_backend*,int); int le_bluetooth_pair(struct le_backend*,const char*,int,int); int le_bluetooth_unpair(struct le_backend*,const char*,int); int le_bluetooth_disconnect(struct le_backend*,const char*,int); int le_bluetooth_pairing_response(struct le_backend*,const char*,int,const char*,unsigned int,const char*); int le_bluetooth_set_discoverable(struct le_backend*,int); int le_bluetooth_set_connectable(struct le_backend*,int); int le_bluetooth_set_pairing_mode(struct le_backend*,int);
int le_get_airplay_state(struct le_backend*,struct le_airplay_state*); int le_set_airplay_enabled(struct le_backend*,int);
int le_get_sendspin_state(struct le_backend*,struct le_sendspin_state*); int le_set_sendspin_enabled(struct le_backend*,int);
/* The player's pairing token, for the authenticated pairing flow only. */
int le_sendspin_pairing_token(struct le_backend*,char*,size_t);
/* Forget every paired server; the player restarts with a new pairing token. */
int le_sendspin_reset_pairing(struct le_backend*);
/* Owner's "play without pairing" choice; the player restarts to apply it. */
int le_set_sendspin_unpaired(struct le_backend*,int);
int le_get_playback_state(struct le_backend*,struct le_playback_state*);
/* Ask the source that is playing to play, pause, go to the next or the previous track (Music Assistant). */
int le_playback_transport(struct le_backend*,const char*);
int le_get_timers(struct le_backend*,struct le_timer_list*); int le_add_timer(struct le_backend*,int,const char*,unsigned*); int le_cancel_timer(struct le_backend*,unsigned); int le_dismiss_timers(struct le_backend*,int*); int le_add_alarm(struct le_backend*,long long,const char*,unsigned*); int le_add_repeat_alarm(struct le_backend*,int,int,unsigned,const char*,unsigned*); int le_snooze_timers(struct le_backend*,int*); int le_add_reminder(struct le_backend*,int,int,unsigned,const char*,unsigned*); int le_get_alarm_sunrise(struct le_backend*,int*); int le_set_alarm_sunrise(struct le_backend*,int); int le_alarm_settings(struct le_backend*,int,int,int,int*);
int le_reboot(struct le_backend*); int le_reboot_bootloader(struct le_backend*); int le_shutdown(struct le_backend*); int le_factory_reset(struct le_backend*);
int le_backend_tick(struct le_backend*); int le_backend_mock_control(struct le_backend*,const char*,const char*);

#endif
