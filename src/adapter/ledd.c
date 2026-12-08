/*
 * LibreEcho LED companion daemon.
 *
 * The protocol is deliberately implemented here rather than depending on a
 * JSON library: this daemon is also intended to run on the small musl-based
 * userspace shipped by the Echo Linux port.
 */
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include "adapter.h"
#include "led_output.h"
#include "led_music_director.h"
#include "led_music_render.h"
#include "log.h"
#include "music_visualizer_protocol.h"
#include "../timezone.h"
#include "../dnd.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#ifndef I2C_SLAVE
/* Linux i2c-dev UAPI value; avoid requiring linux/i2c-dev.h on musl SDKs. */
#define I2C_SLAVE 0x0703
#endif

#define MAX_CLIENTS 4
/* Queue depth for the visualiser producer's nonblocking connects: a full
   queue drops a music frame, so keep headroom over the client slots. */
#define LED_LISTEN_BACKLOG 16
/*
 * The ring colour, brightness and the four state themes are persisted here.
 *
 * This used to be /etc/libreecho/led-state.json, which lives in the ramdisk
 * and is recreated from the boot image on every boot, so every reboot -- and
 * certainly every OTA -- silently reset the settings to their defaults.  A
 * brightness saved minutes earlier came back at 100%.  /data is the volume
 * that survives, and is where the web and assistant configuration already
 * live.
 */
#ifndef STATE_PATH
#define STATE_PATH "/data/libreecho/config/led-state.json"
#endif
#define LEGACY_STATE_PATH "/etc/libreecho/led-state.json"
#define SYSFS_LED_DIR "/sys/class/leds"
#define SYSFS_I2C_DIR "/sys/bus/i2c/devices"
#define MAX_PATH 512
/* Render and write the ring at 60 fps.  With the kernel's one-message frame
   write (LibreEcho-Linux #9) a frame costs about 1 ms on the bus; on an
   older kernel the write pacing below still backs off to its real cost. */
#define FRAME_MS 16
#define IS31_CHANNELS 36
#define RING_PIXELS 12
#define METER_DEFAULT_HOLD_MS 1500U
#define METER_MAX_HOLD_MS 10000U
/* Unlit gauge pixels keep a faint trace of the colour so the ring reads as a
   dial with an empty section rather than as a few disconnected pixels. */
#define METER_TRACK_PERCENT 6U
/*
 * Timer layer (owner "timer", sent by timerd): a running timer shows the time
 * left as an arc that shrinks around the ring, and a ringing timer pulses the
 * whole ring until it is dismissed. Warm amber, so it is not mistaken for
 * listening (blue), thinking (purple) or an error (red). The arc is drawn at
 * a fixed level rather than the idle brightness, so it stays visible when the
 * idle ring is dimmed or off; do not disturb still caps it to the quiet
 * brightness in the output stage.  Layer order: see timer_layer().
 */
#define TIMER_R 255U
#define TIMER_G 150U
#define TIMER_B 40U
#define TIMER_BRIGHTNESS 55U
#define TIMER_RING_BRIGHTNESS 100U
#define TIMER_TRACK_PERCENT 5U
/* The last stretch of a countdown breathes, so "almost done" is visible. */
#define TIMER_FINAL_SECONDS 10.0
#define TIMER_MAX_SECONDS 604800.0
#define VISUALIZER_TIMEOUT_SECONDS 0.42
/* v1 decays and the rhythm cooldown run on elapsed time so a faster producer
   frame rate does not speed them up.  The reference step matches the old
   once-per-render decay (33 ms tick plus ~11.7 fps frames, ~24 ms apart);
   the cooldown blocks the next ~11.7 fps frame as the old 2-frame counter
   did, at any frame rate. */
#define VISUALIZER_DECAY_STEP_MS 24.0
#define VISUALIZER_RHYTHM_COOLDOWN_SECONDS 0.13
#define VISUALIZER_BASS_FLOOR_SECONDS 1.28
#define STARTUP_READY_PATH "/run/libreecho/startup-ready"
/* Boot comet: one soft segment rolls round the ring.  The head position is
   continuous in time, so each frame blends the segment across neighbouring
   pixels instead of jumping a whole pixel per frame. */
#define STARTUP_FRAME_MS FRAME_MS
#define STARTUP_REVOLUTION_S 1.2
#define STARTUP_HEAD_PIXELS 1.0
#define STARTUP_TAIL_PIXELS 4.0
#define STARTUP_FLOOR 64U
#define STARTUP_PEAK 255U
/* How often the do-not-disturb settings and schedule are re-checked; the web
   daemon and esphomed also send "dnd_changed" after a write. */
#define DND_POLL_MS 5000
/* The night light's slow pulse while do not disturb is on. */
#define DND_NIGHT_LIGHT_PERIOD_MS 6000U
/* Auto brightness from the room light (TSL2540 lux).  All of these are first
   guesses until tuned on a real Echo; see room_light_tick(). */
#define ROOM_LIGHT_READ_MS 2000
#define ROOM_LIGHT_FLOOR 0.25       /* fraction kept in a dark room (3 lux or less) */
#define ROOM_LIGHT_RISE 0.5         /* share of the gap closed per read, brighter */
#define ROOM_LIGHT_FALL 0.2         /* and darker (slower, so a passing shadow does little) */
#define ROOM_LIGHT_STEP 0.02        /* smallest change that redraws the ring */
/* The sensor sits under the ring, so a bright ring lights it.  While the
   ring's average brightest channel is above this code, reads are skipped
   and the level holds. */
#define ROOM_LIGHT_LEAK_CODE 64U
/*
 * Speech-reactive ring.  While a spoken reply plays, its owner sends the
 * loudness of the audio (0..255, already normalised to the voice) and the
 * whole ring follows it: a quick rise and a slower fall, so syllables read
 * without flicker.  The ring keeps a floor between words rather than going
 * dark, and falls back to that floor if the levels stop arriving.  A start
 * from another pattern of the same owner fades in over SPEECH_BLEND_S.
 */
#define SPEECH_FLOOR 0.22
#define SPEECH_ATTACK_S 0.045
#define SPEECH_RELEASE_S 0.22
#define SPEECH_STALE_S 0.30
#define SPEECH_BLEND_S 0.25
/*
 * The look is the owner's choice.  Glow moves the whole ring.  Bloom is an
 * arc centred on the front of the device (between pixels 10 and 11) that
 * widens and brightens with the voice and leaves the back dark.  Drift is a
 * dim ring with one soft highlight that circles every SPEECH_DRIFT_TURN_S and
 * flares with the voice.
 */
#define SPEECH_STYLE_GLOW  0
#define SPEECH_STYLE_BLOOM 1
#define SPEECH_STYLE_DRIFT 2
#define SPEECH_STYLE_COUNT 3
/* Music style: lively is the grammar renderer; the rest are calm looks
   (led_music_render.h) coloured by the album palette. */
enum music_style {
    MUSIC_STYLE_LIVELY = 0,
    MUSIC_STYLE_TIDE,
    MUSIC_STYLE_BREATHE,
    MUSIC_STYLE_DRIFT,
    MUSIC_STYLE_BANDS,
    MUSIC_STYLE_COUNT
};
#define SPEECH_DRIFT_TURN_S 5.0
/*
 * Pointing at the talker.  The voice owner (esphomed) sends the direction
 * the speech came from, in degrees clockwise from the front viewed from
 * above (micd's frame, docs/MICROPHONE_ARCHITECTURE.md).  While that owner's
 * pulse or speech pattern holds the ring, the light gathers towards that
 * side: the pulse and Glow brighten an arc there over a dimmer ring, Bloom
 * opens from there instead of the front, and Drift sways about it instead of
 * circling.  The aim glides to a new direction over AIM_GLIDE_S and fades in
 * over AIM_FADE_S; it ends when the owner's pattern ends.
 *
 * Pixel 10.5 is the front (the two front-centre pixels were found on
 * hardware).  Which way the index runs round the ring has not been checked
 * on a device yet: RING_INDEX_CLOCKWISE flips it if the light points to the
 * mirror side of the talker.
 */
#define RING_FRONT_PIXEL 10.5
#define RING_PIXEL_STEP_DEG 30.0
#ifndef RING_INDEX_CLOCKWISE
#define RING_INDEX_CLOCKWISE 1
#endif
#define AIM_GLIDE_S 0.25
#define AIM_FADE_S 0.30
#define AIM_WIDTH_PX 3.0
#define AIM_PULSE_BASE 0.25
#define AIM_GLOW_BASE 0.45
#define AIM_DRIFT_SWAY_PX 1.2
#define AIM_DRIFT_SWAY_S 4.0

/* Idle base ring modes (#110).  The indicator is the default: a resting
   device shows two dim green front-centre pixels, so "powered and listening for the
   wake word" is distinguishable from a dead device without lighting a room.
   Events still light the ring and it returns to the base. */
#define IDLE_MODE_OFF       0
#define IDLE_MODE_INDICATOR 1
#define IDLE_MODE_ALWAYS    2
/* The two pixels either side of the ring's front centre, green at 20%
   brightness.  Pixel 0 sits one step off centre; pixels 10 and 11 were
   identified on hardware as the front-centre pair. */
#define IDLE_INDICATOR_BRIGHTNESS 20U
#define IDLE_INDICATOR_PIXEL_A 10U
/* Ambient ring: glanceable colours Home Assistant sets for its own states (rain
   coming, a door unlocked, trash day). A resting-ring base, so everything else
   -- voice, timers, patterns, meters, music, sunrise, the sleep light and do
   not disturb -- hides it. Up to AMBIENT_SLOTS at once share the ring in equal
   arcs. Kept in memory only: Home Assistant re-sends what it wants shown. */
#define AMBIENT_SLOTS 4U
#define AMBIENT_ID_MAX 16U
#define AMBIENT_BRIGHTNESS_DEFAULT 25U
#define AMBIENT_SECONDS_MAX 86400U
#define AMBIENT_BREATHE_PERIOD_S 4.0
#define AMBIENT_BREATHE_FLOOR 0.35
#define IDLE_INDICATOR_PIXEL_B 11U
#define IDLE_INDICATOR_GREEN 255U
/* Version of the idle-ring policy recorded beside the persisted idle mode.
   A state file without it (0.13, or a 0.14 pre-release that defaulted to a
   dark ring) predates the single-green-indicator default: the upgrade resets
   its idle mode to the indicator once and records this version, so every
   device starts 0.14 the same way and later owner choices are kept. */
#define IDLE_POLICY_VERSION 2U

static int idle_auto_off_minutes_valid(unsigned int minutes)
{
    return minutes == 0U || minutes == 5U || minutes == 10U ||
           minutes == 30U || minutes == 60U;
}

/* Sleep-light bounds (#101).  Server-side, not advisory. */
#define SLEEP_MODE_OFF   0
#define SLEEP_MODE_SOLID 1
#define SLEEP_MODE_PULSE 2
#define SLEEP_BRIGHTNESS_MAX 20U
#define SLEEP_PERIOD_MIN_MS 3000U
#define SLEEP_PERIOD_MAX_MS 15000U
#define SLEEP_TIMER_MAX_MINUTES 720
#define SLEEP_PULSE_FLOOR_PERCENT 15U
/* Sunrise wake light (UI #447). A warm fade-up from dark red to warm white over
   the owner's lead time, then a hold until timerd ends it. The hold is also
   capped: if timerd restarts mid-alarm the fade still ends on its own. */
#define SUNRISE_SECONDS_MIN 60U
#define SUNRISE_SECONDS_MAX 1800U
#define SUNRISE_HOLD_MAX_SECONDS 360.0
#define SUNRISE_START_R 64U
#define SUNRISE_BRIGHTNESS_START 2U
#define SUNRISE_BRIGHTNESS_PEAK 60U
/* A timed sleep light that expires while the state write fails must retry that
   write; it is owed to disk or a restart restores the sleep light from the
   stale file.  Retried on a bounded cadence, not once a frame. */
#define SLEEP_PERSIST_RETRY_S 1.0

struct colour {
    unsigned int r;
    unsigned int g;
    unsigned int b;
    unsigned int brightness;
};

struct pixel {
    unsigned int r;
    unsigned int g;
    unsigned int b;
};

enum profile_id {
    PROFILE_LISTENING = 0,
    PROFILE_THINKING,
    PROFILE_ERROR,
    PROFILE_DND,
    /* Night is a theme like the others -- colour and brightness, edited the
       same way -- rather than separate machinery.  It is not selected as an
       animation; it caps what every other state may draw while active. */
    PROFILE_NIGHT,
    PROFILE_COUNT
};

struct led_state {
    struct colour current;
    struct colour boot;
    struct colour profiles[PROFILE_COUNT];
    /* The old light-only night mode.  Do not disturb (src/dnd.h) replaced it;
       the fields are still loaded so the first start can migrate them. */
    int night_enabled;
    int night_start_minute;
    int night_end_minute;
    /* Idle base ring mode (#110). */
    int idle_mode;
    /* Not persisted: set by load_state() when a state file predating
       IDLE_POLICY_VERSION was upgraded and must be written back. */
    int idle_policy_upgraded;
    /* Idle auto-off (UI #323): minutes of inactivity after which the base idle
       ring goes dark; 0 disables it.  One of 0, 5, 10, 30 or 60. */
    int idle_auto_off_minutes;
    /* Sleep light settings (#101); persisted but not automatically active. */
    int sleep_mode;
    unsigned int sleep_brightness;
    unsigned int sleep_period_ms;
    int sleep_timer_minutes;
    int sleep_restore_on_boot;
    /* The ring follows the assistant's voice while it replies; on by
       default.  Off leaves the turn's own pattern running instead. */
    int speech_reactive;
    int speech_style;
    /* Point the voice ring at the talker; on by default. */
    int ring_aim;
    int music_style;
    /* Scale the ring with the room light; off by default until tuned. */
    int auto_brightness;
};

static const char *const speech_style_names[SPEECH_STYLE_COUNT] = {
    "glow", "bloom", "drift"
};

static const char *const music_style_names[MUSIC_STYLE_COUNT] = {
    "lively", "tide", "breathe", "drift", "bands"
};


static const char *const profile_names[PROFILE_COUNT] = {
    "listening", "thinking", "error", "dnd", "night"
};

enum hardware_kind {
    HW_STUB = 0,
    HW_SYSFS,
    HW_I2C_STUB,
    HW_IS31FL3236
};

struct hardware {
    enum hardware_kind kind;
    int has_multi;
    char multi_path[MAX_PATH];
    char red_path[MAX_PATH];
    char green_path[MAX_PATH];
    char blue_path[MAX_PATH];
    char brightness_path[MAX_PATH];
    char is31_frame_path[MAX_PATH];
    char is31_scaled_path[MAX_PATH]; /* empty: kernel lacks scaled_frame */
    char is31_boot_animation_path[MAX_PATH];
};

struct client {
    int fd;
    size_t length;
    char input[LE_ADAPTER_MSG_MAX + 1];
};

struct json_span {
    const char *start;
    const char *end;
};

struct request {
    unsigned long id;
    int version;
    char command[32];
    struct json_span args;
    int have_args;
};

struct daemon_context {
    int listen_fd;
    char socket_path[LE_ADAPTER_PATH_MAX];
    struct hardware hw;
    struct led_state state;
    struct client clients[MAX_CLIENTS];
    int foreground;
    int test_active;
    double test_started;
    struct colour test_saved;
    int test_saved_animation;
    int animation_active;
    int animation_profile;
    double animation_started;
    int startup_animation_active;
    /* Idle auto-off (UI #323), runtime only. */
    double idle_last_activity;
    int idle_base_asleep;
    char startup_ready_path[MAX_PATH];
    double startup_animation_started;
    double startup_animation_next_frame;
    int pattern_active;
    int pattern_kind;
    struct colour pattern_colour;
    unsigned int pattern_repeats;
    double pattern_started;
    int mute_pattern_active;
    struct colour mute_pattern_colour;
    int pattern_previous_kind;
    struct colour pattern_previous_colour;
    unsigned int pattern_previous_repeats;
    char pattern_owner[32];
    char pattern_previous_owner[32];
    struct colour pattern_saved;
    int pattern_saved_animation;
    /* PATTERN_SPEECH: the last level received, the smoothed envelope shown,
       and the brightness fraction the fade-in starts from. */
    double speech_target;
    double speech_env;
    double speech_level_at;
    double speech_rendered_at;
    double speech_from;
    /* Aim at the talker: the owner it belongs to, the target and shown
       positions in pixels (0..12, see RING_FRONT_PIXEL), and the fade. */
    char aim_owner[32];
    int aim_active;
    unsigned int aim_deg;
    double aim_target_px;
    double aim_shown_px;
    double aim_weight;
    double aim_rendered_at;
    /*
     * Dev: the ring follows voice without a wake (micd's ring_follow_voice).
     * ledd asks micd for its beams; while one stands out from the room, a
     * dim lobe sits at that direction.  Empty mic_socket: never asks.
     */
    char mic_socket[LE_ADAPTER_PATH_MAX];
    int follow_on;
    double follow_next_poll;
    double follow_target;
    double follow_level;
    double follow_target_px;
    double follow_shown_px;
    double follow_heard_at;
    double follow_rendered_at;
    int follow_drawn;
    int visualizer_enabled;
    /* Home Assistant says the player is reading an audiobook or podcast:
       music frames are dropped like a disabled visualiser, but the saved
       setting is left alone.  Never persisted; esphomed clears it when Home
       Assistant goes away. */
    int visualizer_held;
    int visualizer_active;
    char visualizer_owner[32];
    unsigned int visualizer_brightness;
    unsigned int visualizer_levels[RING_PIXELS];
    unsigned int visualizer_smoothed[RING_PIXELS];
    unsigned int visualizer_bass_floor;
    unsigned int visualizer_beat;
    unsigned int visualizer_impact;
    unsigned int visualizer_rhythm_step;
    unsigned int visualizer_rhythm_pulse;
    double visualizer_rhythm_ready_at;   /* rhythm trigger cooldown */
    double visualizer_decay_at;          /* last beat/pulse/impact decay */
    /*
     * Legacy v1 major music FX is disabled (UI#65).  These stay zero because
     * the compatibility path may never select a timer- or transient-driven
     * overlay; only the v2 director/render path owns major transitions.  They
     * are retained so the regression harness can assert the invariant.
     */
    unsigned int visualizer_fx_kind;
    unsigned int visualizer_fx_frames;
    unsigned int visualizer_fx_phase;
    unsigned int visualizer_energy_ema;
    unsigned int visualizer_flux_ema;
    int visualizer_mood;
    int visualizer_mood_candidate;
    unsigned int visualizer_mood_candidate_frames;
    double visualizer_last_frame;
    double visualizer_started;
    int meter_active;
    unsigned int meter_value;
    struct colour meter_colour;
    double meter_expires;
    char meter_owner[32];
    /* Timer layer: timer_end is when the shown timer runs out (monotonic
       seconds), or the frozen time left while paused. */
    int timer_active;
    int timer_ringing;
    int timer_paused;
    double timer_end;
    double timer_total;
    double timer_paused_left;
    double timer_ring_started;
    struct pixel rendered_pixels[RING_PIXELS];
    /* Do not disturb (src/dnd.h): the followed settings and whether the mode
       is on now.  While on, the ring is capped to the quiet brightness and
       the resting ring follows dnd.ring. */
    struct le_dnd dnd;
    int dnd_active;
    int dnd_initialized;
    double dnd_next_check;
    double dnd_light_started;
    /* Auto brightness: the light sensor file (found on first read), the last
       lux read (-1 none), the smoothed scale (0 = not started) and when to
       read next. */
    char room_light_path[160];
    int room_light_probed;
    int room_light_lux;
    double room_light_scale;
    double room_light_next_read;
    /* Common output stage diagnostics (#66). */
    struct led_output_state output_state;
    struct led_output_diag output_diag;
    /* Hardware write pacing.  The IS31FL3236 sits on the I2C bus shared with
       the four audio codecs and light sensors; one frame is 37 register
       writes and was measured at 30..120 ms on Radar.  Writing every 33 ms
       frame kept ledd blocked in the I2C driver for up to half of each
       second, so it could not service the visualiser socket and the ring
       froze.  Identical frames are skipped and writes are paced to at most
       half the bus time; the newest frame is always written eventually. */
    /* What the hardware layer writes, in twelfths of a full-current PWM code
       (see FINE_UNITS): output_quantize()'s levels, whole codes at the
       ring's current scale ring_scale. */
    struct pixel rendered_fine[RING_PIXELS];
    struct pixel hw_written[RING_PIXELS];
    unsigned int hw_written_scale;
    int hw_written_valid;
    /* Precise drive targets (see output_quantize()): each channel's level in
       1/TARGET_UNITS of a full-current PWM code, before it is quantised. */
    unsigned int out_target[RING_PIXELS][3];
    unsigned int out_prev_target[RING_PIXELS][3];
    int out_target_valid;
    double out_err[RING_PIXELS][3];  /* temporal dither error, in codes */
    double out_changed_at;           /* when the targets last moved */
    int out_settle_pending;          /* a dithered frame still needs settling */
    unsigned int ring_scale;         /* IS31 current scale of the whole ring */
    int hw_pending;
    double hw_next_write;
    double hw_write_cost;      /* smoothed seconds per hardware write */
    /* Sleep light runtime (#101). */
    int sleep_active;
    double sleep_started;
    /* Sunrise wake light (UI #447): a base-layer owner that outranks the idle
       and sleep bases but not voice, playback, meters or the visualiser. */
    struct {
        char id[AMBIENT_ID_MAX];       /* empty: slot free */
        struct led_rgb colour;
        unsigned int brightness;       /* 1..100 */
        int breathe;
        double expires;                /* monotonic seconds, 0 = until cleared */
    } ambient[AMBIENT_SLOTS];
    double ambient_started;            /* breathe phase origin */
    int sunrise_active;
    double sunrise_started;   /* monotonic seconds */
    double sunrise_seconds;   /* fade length */
    int sunrise_settled;      /* ramp finished and held: nothing left to draw */
    double sleep_expires;      /* absolute monotonic seconds, 0 = no timer */
    int sleep_persist_pending; /* expiry applied in memory; disk write owed */
    int sleep_persist_logged;  /* one warning per failure streak */
    double sleep_persist_next; /* earliest retry, monotonic seconds */
    /* Music director and renderer state (#64, #65). */
    int music_active;
    unsigned int music_session;
    unsigned int music_brightness;
    struct le_music_features music_features;
    struct le_music_director music_director;
    struct le_music_render_state music_render;
    /* Calm music looks and the album palette.  The palette is not saved:
       its sender (sendspind) repeats it on every track and reconnect. */
    struct le_calm_state calm;
    unsigned int music_palette_count;
    struct led_rgb music_palette[LE_CALM_MAX_COLOURS];
    struct le_music_stream music_stream;
};

/* PATTERN_SOLID holds a steady colour until its owner stops it. The mute
   indicator needs a state you can read at a glance, which neither the pulse
   nor the 1.5s meter can express. */
enum pattern_kind { PATTERN_NONE = 0, PATTERN_PULSE, PATTERN_FLASH,
                    PATTERN_SOLID, PATTERN_SPEECH };
enum visualizer_mood {
    VISUALIZER_MOOD_CALM = 0,
    VISUALIZER_MOOD_BALANCED,
    VISUALIZER_MOOD_ENERGETIC,
    VISUALIZER_MOOD_INTENSE,
    VISUALIZER_MOOD_COUNT
};

static const char *const visualizer_mood_names[VISUALIZER_MOOD_COUNT] = {
    "calm", "balanced", "energetic", "intense"
};

static volatile sig_atomic_t stop_requested;

/* logging provided by le_log (src/log.h) */

static void on_signal(int signo)
{
    (void)signo;
    stop_requested = 1;
}

static double monotonic_seconds(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
        return 0.0;
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1000000000.0;
}

/* A small sine approximation avoids pulling libm into the ARM32 binary. */
static double sine_approx(double x)
{
    const double pi = 3.14159265358979323846;
    const double two_pi = 6.28318530717958647692;
    double y;

    while (x > pi)
        x -= two_pi;
    while (x < -pi)
        x += two_pi;
    y = (4.0 / pi) * x - (4.0 / (pi * pi)) * x * (x < 0.0 ? -x : x);
    /* A correction term improves the shape around the zero crossings. */
    return 0.225 * (y * (y < 0.0 ? -y : y) - y) + y;
}

static int path_is_file(const char *path)
{
    struct stat st;
    return stat(path, &st) == 0 && S_ISREG(st.st_mode);
}

static int append_path(char *out, size_t out_size, const char *dir,
                       const char *name)
{
    int n = snprintf(out, out_size, "%s/%s", dir, name);
    return n >= 0 && (size_t)n < out_size;
}

static int write_all_fd(int fd, const char *data, size_t length)
{
    size_t done = 0;
    while (done < length) {
        ssize_t n = write(fd, data + done, length - done);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            return -1;
        done += (size_t)n;
    }
    return 0;
}

static int write_text_file(const char *path, const char *text)
{
    int fd = open(path, O_WRONLY | O_CLOEXEC);
    int rc;
    if (fd < 0)
        return -1;
    rc = write_all_fd(fd, text, strlen(text));
    if (close(fd) != 0)
        rc = -1;
    return rc;
}

static int write_number_file(const char *path, unsigned int value)
{
    char text[32];
    int n = snprintf(text, sizeof(text), "%u\n", value);
    if (n < 0 || (size_t)n >= sizeof(text))
        return -1;
    return write_text_file(path, text);
}

static unsigned int scale_channel(unsigned int channel, unsigned int brightness);

static void apply_base_state(struct daemon_context *ctx, double now);
static int ambient_breathing(const struct daemon_context *ctx);
static void apply_base_layer(struct daemon_context *ctx, double now);
static void sleep_tick(struct daemon_context *ctx, double now);
static void output_logical_rgb(struct daemon_context *ctx,
                               const struct led_rgb logical[RING_PIXELS],
                               unsigned int brightness);
static void apply_music_v2(struct daemon_context *ctx, double now);
static void start_music_v2(struct daemon_context *ctx,
                           const struct le_music_features *features,
                           unsigned int brightness, const char *owner,
                           double now);

static int write_is31_pixels(const struct hardware *hw,
                             const struct pixel pixels[RING_PIXELS])
{
    char frame[IS31_CHANNELS * 2 + 2];
    size_t i;
    int used = 0;

    for (i = 0; i < RING_PIXELS; i++) {
        int added = snprintf(frame + used, sizeof(frame) - (size_t)used,
                             "%02x%02x%02x", pixels[i].r, pixels[i].g,
                             pixels[i].b);
        if (added < 0 || (size_t)added >= sizeof(frame) - (size_t)used)
            return -1;
        used += added;
    }
    frame[used++] = '\n';
    frame[used] = '\0';
    return write_text_file(hw->is31_frame_path, frame);
}

/*
 * Fine output levels (#364).  The IS31FL3236 drives each channel at PWM code
 * c (0..255) and one of four currents, Imax/(s+1) for s = 0..3, latched
 * together.  The emitted level is c/(s+1) codes, so twelfths of a code (the
 * LCM of 1..4) represent every reachable level exactly.
 *
 * ledd picks one current for the whole ring (output_quantize()), not one per
 * channel per frame: neighbouring levels used to alternate between currents,
 * and since an LED's light and colour do not scale exactly with current,
 * fades shimmered and drifted in hue.
 */
#define FINE_UNITS 12U
#define IS31_SCALE_MAX 3U
/* Precise targets carry 1/1024 of a full-current code (output_quantize()). */
#define TARGET_UNITS 1024U

static unsigned int fine_to_code(unsigned int fine)
{
    unsigned int code = (fine + FINE_UNITS / 2U) / FINE_UNITS;
    return code > 255U ? 255U : code;
}

/* The whole ring is drawn at one current scale: fine levels are always
   whole codes at Imax/(scale+1), and 12/(scale+1) fine units is one code. */
static int write_is31_scaled(const struct hardware *hw,
                             const struct pixel fine[RING_PIXELS],
                             unsigned int scale)
{
    unsigned int code[IS31_CHANNELS];
    char text[IS31_CHANNELS * 4 + 2];
    size_t i;
    int used = 0;

    if (scale > IS31_SCALE_MAX)
        scale = IS31_SCALE_MAX;
    for (i = 0; i < RING_PIXELS; i++) {
        unsigned int v[3] = {fine[i].r, fine[i].g, fine[i].b};
        size_t k;

        for (k = 0; k < 3U; k++) {
            unsigned int c = (v[k] * (scale + 1U) + FINE_UNITS / 2U) / FINE_UNITS;
            code[i * 3U + k] = c > 255U ? 255U : c;
        }
    }
    for (i = 0; i < IS31_CHANNELS * 2U; i++) {
        unsigned int v = i < IS31_CHANNELS ? code[i] : scale;
        int added = snprintf(text + used, sizeof(text) - (size_t)used, "%02x", v);

        if (added < 0 || (size_t)added >= sizeof(text) - (size_t)used)
            return -1;
        used += added;
    }
    text[used++] = '\n';
    text[used] = '\0';
    return write_text_file(hw->is31_scaled_path, text);
}

/* ---------------------------- Hardware layer --------------------------- */

static unsigned int scale_channel(unsigned int channel, unsigned int brightness)
{
    return (channel * brightness + 50U) / 100U;
}

static int hardware_write_rgb(const struct hardware *hw, unsigned int r,
                              unsigned int g, unsigned int b,
                              unsigned int brightness)
{
    char text[80];
    int errors = 0;

    if (hw->kind == HW_IS31FL3236) {
        struct pixel pixels[RING_PIXELS];
        size_t i;
        for (i = 0; i < RING_PIXELS; i++) {
            pixels[i].r = scale_channel(r, brightness);
            pixels[i].g = scale_channel(g, brightness);
            pixels[i].b = scale_channel(b, brightness);
        }
        return write_is31_pixels(hw, pixels);
    }
    if (hw->kind != HW_SYSFS)
        return 0;

    if (hw->has_multi) {
        int n = snprintf(text, sizeof(text), "%u %u %u\n", r, g, b);
        if (n < 0 || (size_t)n >= sizeof(text) ||
            write_text_file(hw->multi_path, text) != 0) {
            le_log_warn( "unable to write %s", hw->multi_path);
            errors++;
        }
        if (hw->brightness_path[0] != '\0' &&
            write_number_file(hw->brightness_path,
                              (brightness * 255U + 50U) / 100U) != 0) {
            le_log_warn( "unable to write %s", hw->brightness_path);
            errors++;
        }
    } else {
        if (hw->red_path[0] != '\0' &&
            write_number_file(hw->red_path, scale_channel(r, brightness)) != 0)
            errors++;
        if (hw->green_path[0] != '\0' &&
            write_number_file(hw->green_path, scale_channel(g, brightness)) != 0)
            errors++;
        if (hw->blue_path[0] != '\0' &&
            write_number_file(hw->blue_path, scale_channel(b, brightness)) != 0)
            errors++;
        /* Individual colour LEDs have already received the scaled value. */
        if (hw->brightness_path[0] != '\0' &&
            write_number_file(hw->brightness_path, 255U) != 0)
            errors++;
    }
    return errors ? -1 : 0;
}

static int hardware_write_pixels(const struct hardware *hw,
                                 const struct pixel fine[RING_PIXELS],
                                 unsigned int scale)
{
    struct pixel pixels[RING_PIXELS];
    unsigned int r = 0, g = 0, b = 0;
    size_t i;

    if (hw->kind == HW_IS31FL3236 && hw->is31_scaled_path[0] != '\0')
        return write_is31_scaled(hw, fine, scale);
    for (i = 0; i < RING_PIXELS; i++)
        pixels[i] = (struct pixel){fine_to_code(fine[i].r),
                                   fine_to_code(fine[i].g),
                                   fine_to_code(fine[i].b)};
    if (hw->kind == HW_IS31FL3236)
        return write_is31_pixels(hw, pixels);
    for (i = 0; i < RING_PIXELS; i++) {
        r += pixels[i].r;
        g += pixels[i].g;
        b += pixels[i].b;
    }
    return hardware_write_rgb(hw, (r + RING_PIXELS / 2) / RING_PIXELS,
                              (g + RING_PIXELS / 2) / RING_PIXELS,
                              (b + RING_PIXELS / 2) / RING_PIXELS, 100);
}

/*
 * Do not disturb caps what the ring may draw while it is on.
 *
 * It is a cap rather than a replacement so the device stays informative:
 * listening, thinking and error still show their own colours, just dimmed
 * to the quiet brightness.  Replacing them outright would make a bedside
 * speaker silent about what it is doing, which is worse than a faint glow.
 * (The function names are the old night mode's; per-pixel renderers call
 * night_capped().)
 */
/* Lowest brightness (percent) the intercom call ring is drawn at. */
#define INTERCOM_RING_FLOOR 15

static int quiet_cap_active(const struct daemon_context *ctx)
{
    return ctx->dnd_active;
}

static unsigned int quiet_cap(const struct daemon_context *ctx)
{
    int cap = ctx->dnd.quiet_brightness;

    /* An open intercom call means a microphone is streaming to another room.
     * Its ring is the only sign of that on this Echo, so Do not disturb may
     * dim it but never to nothing (a quiet brightness of 0 otherwise would). */
    if (ctx->pattern_active && !strcmp(ctx->pattern_owner, "intercom") &&
        cap < INTERCOM_RING_FLOOR)
        cap = INTERCOM_RING_FLOOR;
    return cap < 0 ? 0U : cap > 100 ? 100U : (unsigned int)cap;
}

/* Auto brightness: the share of the requested brightness to draw, from the
   room light.  Do not disturb has its own explicit quiet brightness, so the
   room light does not dim the ring further while it is on. */
static double room_light_factor(const struct daemon_context *ctx)
{
    if (!ctx->state.auto_brightness || ctx->dnd_active ||
        ctx->room_light_scale <= 0.0)
        return 1.0;
    return ctx->room_light_scale;
}

static struct colour night_capped(const struct daemon_context *ctx,
                                  struct colour c)
{
    unsigned int cap;

    if (!quiet_cap_active(ctx))
        return c;
    cap = quiet_cap(ctx);
    if ((unsigned int)c.brightness > cap)
        c.brightness = (int)cap;
    return c;
}

/* One choke point for the whole output pipeline (#66).  Every steady colour,
   pattern, meter, visualizer/music scene, transition and test frame ends up
   here, so the perceptual transfer, calibration and aggregate budget apply
   uniformly and exactly once. */
/* A little under one frame, so a frame rendered on the tick is not held back
   to the next one by timer slop. */
#define HW_WRITE_MIN_INTERVAL (FRAME_MS * 0.75 / 1000.0)
#define HW_WRITE_MAX_INTERVAL 0.125
#define HW_WRITE_BUS_SHARE 2.0 /* spend at most 1/2 of the time writing */

/* Write the newest rendered frame if it differs from the hardware and the
   pacing interval has elapsed.  Returns 1 when a write was attempted. */
static int output_flush(struct daemon_context *ctx, double now, int force)
{
    double started, cost, interval;

    if (!ctx->hw_pending)
        return 0;
    if (ctx->hw_written_valid && ctx->hw_written_scale == ctx->ring_scale &&
        memcmp(ctx->hw_written, ctx->rendered_fine,
               sizeof(ctx->hw_written)) == 0) {
        ctx->hw_pending = 0;
        return 0;
    }
    if (!force && now < ctx->hw_next_write)
        return 0;
    started = monotonic_seconds();
    if (hardware_write_pixels(&ctx->hw, ctx->rendered_fine,
                              ctx->ring_scale) != 0) {
        le_log_warn("LED hardware write failed; retaining state in memory");
        ctx->hw_written_valid = 0;
    } else {
        memcpy(ctx->hw_written, ctx->rendered_fine, sizeof(ctx->hw_written));
        ctx->hw_written_scale = ctx->ring_scale;
        ctx->hw_written_valid = 1;
    }
    ctx->hw_pending = 0;
    cost = monotonic_seconds() - started;
    if (cost < 0.0)
        cost = 0.0;
    ctx->hw_write_cost = ctx->hw_write_cost <= 0.0
                       ? cost : (ctx->hw_write_cost * 3.0 + cost) / 4.0;
    interval = ctx->hw_write_cost * HW_WRITE_BUS_SHARE;
    if (interval < HW_WRITE_MIN_INTERVAL)
        interval = HW_WRITE_MIN_INTERVAL;
    if (interval > HW_WRITE_MAX_INTERVAL)
        interval = HW_WRITE_MAX_INTERVAL;
    ctx->hw_next_write = started + interval;
    return 1;
}

/* Milliseconds until a paced pending write is due, or -1 when none. */
static int output_flush_timeout(const struct daemon_context *ctx, double now)
{
    double remaining;

    if (!ctx->hw_pending)
        return -1;
    remaining = (ctx->hw_next_write - now) * 1000.0;
    return remaining <= 1.0 ? 1 : (int)remaining + 1;
}

/* Render a logical frame into rendered_pixels/rendered_fine without
   writing it; output_commit_transfer() also flushes. */
static void output_render_transfer(struct daemon_context *ctx,
                                   const struct led_rgb logical[RING_PIXELS],
                                   unsigned int brightness,
                                   enum led_output_transfer transfer)
{
    struct led_rgb out[RING_PIXELS];
    size_t i;

    led_output_process_transfer(led_output_default_calibration(),
                                &ctx->output_state, logical, brightness,
                                transfer, out, &ctx->output_diag);
    for (i = 0; i < RING_PIXELS; i++) {
        ctx->rendered_pixels[i] = (struct pixel){out[i].r, out[i].g, out[i].b};
        ctx->rendered_fine[i] = (struct pixel){out[i].r * FINE_UNITS,
                                               out[i].g * FINE_UNITS,
                                               out[i].b * FINE_UNITS};
        ctx->out_target[i][0] = out[i].r * TARGET_UNITS;
        ctx->out_target[i][1] = out[i].g * TARGET_UNITS;
        ctx->out_target[i][2] = out[i].b * TARGET_UNITS;
    }
    ctx->hw_pending = 1;
}

/*
 * Precise drive levels for every gamma- and linear-transfer frame (#364
 * follow-up; music frames use the linear transfer).
 *
 * The integer path rounds each channel to a whole PWM code after the gamma-2
 * transfer, so anything that fades or pulses at low brightness steps visibly.
 * Instead each channel's exact level is kept as a target (TARGET_UNITS per
 * code), and output_quantize() turns the targets into what the chip shows.
 *
 * The integer frame is still rendered first and remains what status reports.
 * The precise targets replace it only when that frame came straight from the
 * transfer (no budget or slew scaling); a scaled frame keeps whole codes
 * rather than bypass the limits.  Non-boosting: no target exceeds its whole
 * code.
 */
static double smooth_fine_target(unsigned int channel, double brightness,
                                 unsigned int gain,
                                 enum led_output_transfer transfer)
{
    double v;

    if (brightness > 100.0)
        brightness = 100.0;
    if (brightness < 0.0)
        brightness = 0.0;
    v = (double)(channel > 255U ? 255U : channel) * brightness / 100.0;
    if (gain < 255U)
        v = v * (double)gain / 255.0;
    if (v > 255.0)
        v = 255.0;
    if (transfer == LE_OUTPUT_TRANSFER_LINEAR)
        return v * (double)FINE_UNITS;
    return v * v / 255.0 * (double)FINE_UNITS;
}

static void output_precise_targets(struct daemon_context *ctx,
                                   const struct led_rgb logical[RING_PIXELS],
                                   double brightness,
                                   enum led_output_transfer transfer)
{
    const struct led_output_calibration *cal = led_output_default_calibration();
    unsigned int gains[3];
    size_t i, k;

    /* Without the kernel's current scale, keep the integer frame's whole
       codes: rounding the exact level there would merge the dimmest steps. */
    if (ctx->hw.kind != HW_IS31FL3236 || ctx->hw.is31_scaled_path[0] == '\0')
        return;
    if (ctx->output_diag.limited || ctx->output_diag.slew_limited)
        return;
    gains[0] = cal->gain_r;
    gains[1] = cal->gain_g;
    gains[2] = cal->gain_b;
    for (i = 0; i < RING_PIXELS; i++) {
        for (k = 0; k < 3U; k++) {
            unsigned int channel = k == 0U ? logical[i].r
                                 : k == 1U ? logical[i].g : logical[i].b;
            unsigned int code = k == 0U ? ctx->rendered_pixels[i].r
                              : k == 1U ? ctx->rendered_pixels[i].g
                                        : ctx->rendered_pixels[i].b;
            double fine = smooth_fine_target(channel, brightness, gains[k],
                                             transfer);
            double target = fine / (double)FINE_UNITS * (double)TARGET_UNITS;
            unsigned int ceiling = code * TARGET_UNITS;

            ctx->out_target[i][k] = target >= (double)ceiling
                                  ? ceiling : (unsigned int)(target + 0.5);
            /* A lit whole code keeps a lit target. */
            if (code > 0U && ctx->out_target[i][k] == 0U)
                ctx->out_target[i][k] = 1U;
        }
    }
}

/*
 * Quantise the precise targets into what the chip shows.
 *
 * 1. One current scale for the whole ring.  The dimmest current the
 *    brightest channel still fits under gives the finest steps (a quarter of
 *    a full-current code at Imax/4).  Raising the current happens as soon as
 *    the peak needs it, so nothing clips; lowering it needs RING_SCALE_HEADROOM
 *    to spare, so a level resting near a boundary does not flip the whole
 *    ring between currents.
 *
 * 2. Temporal dithering while the picture moves.  Each channel carries its
 *    rounding error into the next frame (first-order sigma-delta), so over a
 *    few frames a fade shows its true in-between levels instead of stepping.
 *    Every pixel starts at a different error, so neighbours do not step in
 *    the same frame.  This replaces the spatial dither, which lit a changing
 *    subset of pixels one level higher and made a fading ring sparkle.  When
 *    the targets have held still for OUT_DITHER_HOLD_S the frame settles to
 *    the nearest level, so a steady ring never flickers.  Levels under
 *    OUT_DITHER_MIN_CODES are rounded instead, since a one-code step there is
 *    a large relative change, and so is a slow bus (an older kernel without
 *    the one-message frame write), where dithering would be visible.
 *
 * A lit pixel never goes dark: its brightest channel keeps at least one code.
 */
#define OUT_DITHER_HOLD_S 0.25
#define OUT_DITHER_MIN_CODES 3.0
#define OUT_DITHER_MAX_WRITE_COST 0.006
#define RING_SCALE_HEADROOM 0.85

/* Starting error per pixel, spread round the ring. */
static const unsigned char out_dither_phase[RING_PIXELS] = {
    0, 6, 3, 9, 1, 7, 4, 10, 2, 8, 5, 11
};

static double out_dither_start(size_t pixel)
{
    return ((double)out_dither_phase[pixel] + 0.5) / RING_PIXELS - 0.5;
}

/* The highest scale (lowest current) at which `peak` fits under `headroom`
   of the PWM range. */
static unsigned int ring_scale_fit(unsigned int peak, double headroom)
{
    unsigned int s;

    for (s = IS31_SCALE_MAX; s > 0U; s--)
        if ((double)peak * (double)(s + 1U) <=
            headroom * 255.0 * (double)TARGET_UNITS)
            return s;
    return 0U;
}

static unsigned int ring_scale_pick(const struct daemon_context *ctx,
                                    unsigned int peak)
{
    unsigned int current = ctx->ring_scale, wanted;

    if (ctx->hw.kind != HW_IS31FL3236 || ctx->hw.is31_scaled_path[0] == '\0')
        return 0U;
    if (peak == 0U)
        return current;          /* nothing lit: keep the current */
    if (ring_scale_fit(peak, 1.0) < current)
        return ring_scale_fit(peak, 1.0); /* needs more current: now */
    wanted = ring_scale_fit(peak, RING_SCALE_HEADROOM);
    return wanted > current ? wanted : current;
}

static void output_quantize(struct daemon_context *ctx, double now)
{
    unsigned int peak = 0U, scale;
    int dither;
    size_t i, k;

    for (i = 0; i < RING_PIXELS; i++)
        for (k = 0; k < 3U; k++)
            if (ctx->out_target[i][k] > peak)
                peak = ctx->out_target[i][k];
    if (!ctx->out_target_valid ||
        memcmp(ctx->out_target, ctx->out_prev_target,
               sizeof(ctx->out_target)) != 0) {
        memcpy(ctx->out_prev_target, ctx->out_target,
               sizeof(ctx->out_prev_target));
        ctx->out_changed_at = now;
        ctx->out_target_valid = 1;
    }
    dither = now - ctx->out_changed_at < OUT_DITHER_HOLD_S &&
             ctx->hw_write_cost <= OUT_DITHER_MAX_WRITE_COST;
    ctx->out_settle_pending = dither;

    scale = ring_scale_pick(ctx, peak);
    if (scale != ctx->ring_scale) {
        /* Errors were in codes of the old current; start afresh. */
        ctx->ring_scale = scale;
        for (i = 0; i < RING_PIXELS; i++)
            for (k = 0; k < 3U; k++)
                ctx->out_err[i][k] = out_dither_start(i);
    }

    for (i = 0; i < RING_PIXELS; i++) {
        unsigned int q[3], lead = 0U;
        size_t brightest = 0U;

        for (k = 0; k < 3U; k++) {
            double d = (double)ctx->out_target[i][k] * (double)(scale + 1U) /
                       (double)TARGET_UNITS;
            double v;

            if (ctx->out_target[i][k] > lead) {
                lead = ctx->out_target[i][k];
                brightest = k;
            }
            if (d > 255.0)
                d = 255.0;
            if (dither && d >= OUT_DITHER_MIN_CODES) {
                double e = ctx->out_err[i][k];

                if (e < -0.5 || e >= 0.5)
                    e = out_dither_start(i);
                v = d + e;
                q[k] = (unsigned int)(v + 0.5);
                if (q[k] > 255U)
                    q[k] = 255U;
                ctx->out_err[i][k] = v - (double)q[k];
            } else {
                q[k] = (unsigned int)(d + 0.5);
                ctx->out_err[i][k] = out_dither_start(i);
            }
        }
        if (lead > 0U && q[0] == 0U && q[1] == 0U && q[2] == 0U)
            q[brightest] = 1U;
        ctx->rendered_fine[i] = (struct pixel){
            q[0] * FINE_UNITS / (scale + 1U),
            q[1] * FINE_UNITS / (scale + 1U),
            q[2] * FINE_UNITS / (scale + 1U)};
    }
    ctx->hw_pending = 1;
}

/* Milliseconds until a dithered frame should settle, or -1. */
static int output_settle_timeout(const struct daemon_context *ctx, double now)
{
    double remaining;

    if (!ctx->out_settle_pending)
        return -1;
    remaining = (ctx->out_changed_at + OUT_DITHER_HOLD_S - now) * 1000.0;
    return remaining <= 1.0 ? 1 : (int)remaining + 1;
}

/* Once the targets have held still, show the nearest levels steadily. */
static void output_settle_tick(struct daemon_context *ctx, double now)
{
    if (!ctx->out_settle_pending ||
        now - ctx->out_changed_at < OUT_DITHER_HOLD_S)
        return;
    output_quantize(ctx, now);
    (void)output_flush(ctx, now, 0);
}

static void output_commit_level(struct daemon_context *ctx,
                                const struct led_rgb logical[RING_PIXELS],
                                double brightness)
{
    unsigned int whole;

    brightness *= room_light_factor(ctx);
    if (brightness < 0.0)
        brightness = 0.0;
    if (brightness > 100.0)
        brightness = 100.0;
    whole = (unsigned int)(brightness + 0.5);
    output_render_transfer(ctx, logical, whole, LE_OUTPUT_TRANSFER_GAMMA);
    output_precise_targets(ctx, logical, brightness, LE_OUTPUT_TRANSFER_GAMMA);
    output_quantize(ctx, monotonic_seconds());
    (void)output_flush(ctx, monotonic_seconds(), 0);
}

/* Kept for the output-pacing test harness, which drives a whole-number
   frame through the same gamma route as the daemon. */
static void output_commit(struct daemon_context *ctx,
                          const struct led_rgb logical[RING_PIXELS],
                          unsigned int brightness) __attribute__((unused));
static void output_commit(struct daemon_context *ctx,
                          const struct led_rgb logical[RING_PIXELS],
                          unsigned int brightness)
{
    output_commit_level(ctx, logical, (double)brightness);
}

static void output_commit_transfer(struct daemon_context *ctx,
                                   const struct led_rgb logical[RING_PIXELS],
                                   unsigned int brightness,
                                   enum led_output_transfer transfer)
{
    if (transfer == LE_OUTPUT_TRANSFER_GAMMA) {
        output_commit_level(ctx, logical, (double)brightness);
        return;
    }
    /* Linear (music) frames: same precise route, following the exact
       linear target instead of the gamma-2 curve. */
    {
        double level = (double)(brightness > 100U ? 100U : brightness) *
                       room_light_factor(ctx);

        output_render_transfer(ctx, logical, (unsigned int)(level + 0.5),
                               transfer);
        output_precise_targets(ctx, logical, level, transfer);
        output_quantize(ctx, monotonic_seconds());
    }
    (void)output_flush(ctx, monotonic_seconds(), 0);
}

static void night_cap_pixels(const struct daemon_context *ctx,
                             struct pixel pixels[RING_PIXELS])
{
    unsigned int cap;
    unsigned int maximum;
    size_t i;

    if (!quiet_cap_active(ctx))
        return;
    cap = quiet_cap(ctx);
    cap = (cap * 255U + 50U) / 100U;
    for (i = 0; i < RING_PIXELS; i++) {
        maximum = pixels[i].r;
        if (pixels[i].g > maximum)
            maximum = pixels[i].g;
        if (pixels[i].b > maximum)
            maximum = pixels[i].b;
        if (maximum > cap && maximum > 0U) {
            pixels[i].r = (pixels[i].r * cap + maximum / 2U) / maximum;
            pixels[i].g = (pixels[i].g * cap + maximum / 2U) / maximum;
            pixels[i].b = (pixels[i].b * cap + maximum / 2U) / maximum;
        }
    }
}

/* A solid colour across the ring: brightness is the colour's own master cap,
   further capped by night mode, then applied by the output stage. */
static void hardware_apply_level(struct daemon_context *ctx,
                                 const struct colour *c, double brightness)
{
    struct colour capped = night_capped(ctx, *c);
    struct led_rgb logical[RING_PIXELS];
    size_t i;

    /* night_capped() only lowers the whole-number cap; keep the fraction. */
    if (brightness > (double)capped.brightness)
        brightness = (double)capped.brightness;
    for (i = 0; i < RING_PIXELS; i++)
        logical[i] = (struct led_rgb){capped.r, capped.g, capped.b};
    output_commit_level(ctx, logical, brightness);
}

static void hardware_apply(struct daemon_context *ctx, const struct colour *c)
{
    hardware_apply_level(ctx, c, (double)c->brightness);
}

/* A logical per-pixel frame (0..255 per channel, no brightness baked in). */
static void output_logical_rgb_transfer(struct daemon_context *ctx,
                                        const struct led_rgb logical[RING_PIXELS],
                                        unsigned int brightness,
                                        enum led_output_transfer transfer)
{
    struct pixel capped[RING_PIXELS];
    struct led_rgb frame[RING_PIXELS];
    size_t i;

    for (i = 0; i < RING_PIXELS; i++)
        capped[i] = (struct pixel){logical[i].r, logical[i].g, logical[i].b};
    night_cap_pixels(ctx, capped);
    for (i = 0; i < RING_PIXELS; i++)
        frame[i] = (struct led_rgb){capped[i].r, capped[i].g, capped[i].b};
    output_commit_transfer(ctx, frame, brightness, transfer);
}

static void output_logical_rgb(struct daemon_context *ctx,
                               const struct led_rgb logical[RING_PIXELS],
                               unsigned int brightness)
{
    output_logical_rgb_transfer(ctx, logical, brightness,
                                LE_OUTPUT_TRANSFER_GAMMA);
}

/* Music frames: band levels are already perceptually shaped by the analyser,
   so they bypass the gamma-2 transfer (brightness cap, calibration, night cap
   and frame budget still apply). */
static void output_music_rgb(struct daemon_context *ctx,
                             const struct led_rgb logical[RING_PIXELS],
                             unsigned int brightness)
{
    output_logical_rgb_transfer(ctx, logical, brightness,
                                LE_OUTPUT_TRANSFER_LINEAR);
}

static void output_pixels(struct daemon_context *ctx,
                          const struct pixel logical[RING_PIXELS],
                          unsigned int brightness)
{
    struct led_rgb frame[RING_PIXELS];
    size_t i;

    for (i = 0; i < RING_PIXELS; i++)
        frame[i] = (struct led_rgb){logical[i].r, logical[i].g, logical[i].b};
    output_logical_rgb(ctx, frame, brightness);
}

static int base_layer_visible(const struct daemon_context *ctx);
static int base_pulsing(const struct daemon_context *ctx);

/* Re-read the do-not-disturb settings (at most every DND_POLL_MS unless
   forced) and redraw the resting ring when the mode or its look changed. */
static void dnd_tick(struct daemon_context *ctx, double now, int force)
{
    const struct le_dnd *settings;
    int changed = 0, active, look_changed;

    if (!force && ctx->dnd_initialized && now < ctx->dnd_next_check)
        return;
    ctx->dnd_next_check = now + DND_POLL_MS / 1000.0;
    if (force)
        le_dnd_follow_invalidate();
    /* Follow a time zone changed in Device settings or by Home Assistant (#371). */
    (void)le_timezone_follow(NULL);
    settings = le_dnd_follow(NULL, &changed);
    active = le_dnd_active(settings, time(NULL));
    look_changed = ctx->dnd.ring != settings->ring ||
                   ctx->dnd.pulse != settings->pulse ||
                   ctx->dnd.indicator != settings->indicator ||
                   ctx->dnd.quiet_brightness != settings->quiet_brightness;
    if (ctx->dnd_initialized && active == ctx->dnd_active && !look_changed) {
        ctx->dnd = *settings;
        return;
    }
    if (active && (!ctx->dnd_active || !ctx->dnd_initialized))
        ctx->dnd_light_started = now;
    ctx->dnd = *settings;
    ctx->dnd_active = active;
    if (ctx->dnd_initialized && !ctx->startup_animation_active &&
        base_layer_visible(ctx))
        apply_base_state(ctx, now);
    ctx->dnd_initialized = 1;
    (void)changed;
}

/* The room light's target scale for a lux reading: the floor in the dark,
   full in a bright room, roughly logarithmic between (as eyes are), by
   straight lines between these points. */
static const struct { int lux; double scale; } room_light_curve[] = {
    {3, ROOM_LIGHT_FLOOR}, {10, 0.45}, {30, 0.65}, {100, 0.85}, {250, 1.0}
};

static double room_light_target(int lux)
{
    size_t i, n = sizeof(room_light_curve) / sizeof(room_light_curve[0]);

    if (lux <= room_light_curve[0].lux)
        return room_light_curve[0].scale;
    for (i = 1; i < n; i++)
        if (lux < room_light_curve[i].lux) {
            double a = room_light_curve[i - 1].scale;
            double b = room_light_curve[i].scale;
            double t = (double)(lux - room_light_curve[i - 1].lux) /
                       (double)(room_light_curve[i].lux -
                                room_light_curve[i - 1].lux);
            return a + (b - a) * t;
        }
    return room_light_curve[n - 1].scale;
}

static int room_light_read(struct daemon_context *ctx)
{
    static const char *const probe[] = {
        "/sys/bus/i2c/devices/0-0039/als_lux",
        "/sys/bus/i2c/devices/1-0039/als_lux"
    };
    char text[32];
    ssize_t n;
    long v;
    char *end;
    int fd;
    size_t i;

    if (!ctx->room_light_path[0] && !ctx->room_light_probed) {
        ctx->room_light_probed = 1;
        for (i = 0; i < sizeof(probe) / sizeof(probe[0]); i++)
            if (access(probe[i], R_OK) == 0) {
                snprintf(ctx->room_light_path, sizeof(ctx->room_light_path),
                         "%s", probe[i]);
                break;
            }
    }
    if (!ctx->room_light_path[0])
        return -1;
    fd = open(ctx->room_light_path, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return -1;
    n = read(fd, text, sizeof(text) - 1);
    close(fd);
    if (n <= 0)
        return -1;
    text[n] = 0;
    errno = 0;
    v = strtol(text, &end, 10);
    if (errno || end == text || v < 0 || v > 1000000)
        return -1;
    return (int)v;
}

static double room_light_abs(double v)
{
    return v < 0.0 ? -v : v;
}

/* How brightly the ring itself is lit now: the average brightest channel. */
static unsigned int room_light_ring_level(const struct daemon_context *ctx)
{
    unsigned int total = 0, m;
    size_t i;

    for (i = 0; i < RING_PIXELS; i++) {
        m = ctx->rendered_pixels[i].r;
        if (ctx->rendered_pixels[i].g > m)
            m = ctx->rendered_pixels[i].g;
        if (ctx->rendered_pixels[i].b > m)
            m = ctx->rendered_pixels[i].b;
        total += m;
    }
    return total / RING_PIXELS;
}

/* Read the room light every ROOM_LIGHT_READ_MS and ease the ring towards
   its level.  A still ring is redrawn when the level moves enough to see;
   anything animating picks the new level up on its next frame. */
static void room_light_tick(struct daemon_context *ctx, double now)
{
    double before = room_light_factor(ctx), target;
    int lux;

    if (!ctx->state.auto_brightness) {
        ctx->room_light_scale = 0.0;
        return;
    }
    if (ctx->room_light_scale > 0.0 && now < ctx->room_light_next_read)
        return;
    ctx->room_light_next_read = now + ROOM_LIGHT_READ_MS / 1000.0;
    if (ctx->room_light_scale > 0.0 &&
        room_light_ring_level(ctx) > ROOM_LIGHT_LEAK_CODE)
        return;
    lux = room_light_read(ctx);
    ctx->room_light_lux = lux;
    if (lux < 0) {
        /* No sensor: the ring keeps its own brightness. */
        if (ctx->room_light_scale <= 0.0)
            ctx->room_light_scale = 1.0;
        return;
    }
    target = room_light_target(lux);
    if (ctx->room_light_scale <= 0.0)
        ctx->room_light_scale = target;
    else
        ctx->room_light_scale +=
            (target - ctx->room_light_scale) *
            (target > ctx->room_light_scale ? ROOM_LIGHT_RISE : ROOM_LIGHT_FALL);
    if (room_light_abs(ctx->room_light_scale - target) < ROOM_LIGHT_STEP / 2.0)
        ctx->room_light_scale = target;
    if (room_light_abs(room_light_factor(ctx) - before) >= ROOM_LIGHT_STEP ||
        (room_light_factor(ctx) != before && ctx->room_light_scale == target))
        if (!ctx->startup_animation_active && base_layer_visible(ctx) &&
            !base_pulsing(ctx))
            apply_base_state(ctx, now);
}

static int room_light_timeout(const struct daemon_context *ctx, double now)
{
    double remaining;

    if (!ctx->state.auto_brightness)
        return -1;
    if (ctx->room_light_scale <= 0.0 || ctx->room_light_next_read <= now)
        return 0;
    remaining = (ctx->room_light_next_read - now) * 1000.0;
    return remaining <= 1.0 ? 1 : (int)remaining + 1;
}

static int dnd_timeout(const struct daemon_context *ctx, double now)
{
    double remaining;

    if (!ctx->dnd_initialized || ctx->dnd_next_check <= now)
        return 0;
    remaining = (ctx->dnd_next_check - now) * 1000.0;
    return remaining <= 1.0 ? 1 : remaining > DND_POLL_MS ? DND_POLL_MS
                                                         : (int)remaining + 1;
}

/* 0..1 smooth falloff: 1 at x=0, 0 at x>=1 (half a cosine). */
static double startup_soft_edge(double x)
{
    const double pi = 3.14159265358979323846;

    if (x <= 0.0)
        return 1.0;
    if (x >= 1.0)
        return 0.0;
    return 0.5 + 0.5 * sine_approx(pi * x + pi / 2.0);
}

/* Comet level of a pixel `behind` pixels behind the head (negative = ahead).
   A short soft leading edge, then a longer tail fading back to the floor. */
static double startup_comet_level(double behind)
{
    if (behind < 0.0)
        return startup_soft_edge(-behind / STARTUP_HEAD_PIXELS);
    return startup_soft_edge(behind / STARTUP_TAIL_PIXELS);
}

static void startup_comet_frame(double elapsed, struct pixel pixels[RING_PIXELS])
{
    double turns = elapsed / STARTUP_REVOLUTION_S;
    double head;
    size_t i;

    if (turns < 0.0)
        turns = 0.0;
    turns -= (double)(unsigned long)turns;
    head = turns * (double)RING_PIXELS;
    for (i = 0; i < RING_PIXELS; i++) {
        double behind = head - (double)i;
        double level;

        /* Shortest signed distance round the ring, in [-N/2, N/2). */
        while (behind >= (double)RING_PIXELS / 2.0)
            behind -= (double)RING_PIXELS;
        while (behind < -(double)RING_PIXELS / 2.0)
            behind += (double)RING_PIXELS;
        level = startup_comet_level(behind);
        pixels[i] = (struct pixel){
            0,
            (unsigned int)((double)STARTUP_FLOOR +
                           (double)(STARTUP_PEAK - STARTUP_FLOOR) * level + 0.5),
            0};
    }
}

static void apply_startup_animation(struct daemon_context *ctx, double now)
{
    struct pixel pixels[RING_PIXELS];

    startup_comet_frame(now - ctx->startup_animation_started, pixels);
    output_pixels(ctx, pixels, 100U);
}

static void stop_startup_animation(struct daemon_context *ctx)
{
    if (!ctx->startup_animation_active)
        return;
    ctx->startup_animation_active = 0;
    apply_base_state(ctx, monotonic_seconds());
    le_log_info("green startup animation complete");
}

static int contains_ci(const char *haystack, const char *needle)
{
    size_t i, j, n = strlen(needle);
    if (n == 0)
        return 1;
    for (i = 0; haystack[i] != '\0'; i++) {
        for (j = 0; j < n && haystack[i + j] != '\0' &&
                    tolower((unsigned char)haystack[i + j]) ==
                    tolower((unsigned char)needle[j]); j++) {
        }
        if (j == n)
            return 1;
    }
    return 0;
}

static void detect_sysfs(struct hardware *hw)
{
    DIR *dir;
    struct dirent *entry;
    char base[MAX_PATH];
    char path[MAX_PATH];
    char candidate[MAX_PATH];
    int have_red = 0, have_green = 0, have_blue = 0;

    dir = opendir(SYSFS_LED_DIR);
    if (dir == NULL)
        return;

    while ((entry = readdir(dir)) != NULL) {
        if (entry->d_name[0] == '.')
            continue;
        if (!append_path(base, sizeof(base), SYSFS_LED_DIR, entry->d_name))
            continue;

        if (!hw->has_multi &&
            append_path(path, sizeof(path), base, "multi_intensity") &&
            path_is_file(path)) {
            strncpy(hw->multi_path, path, sizeof(hw->multi_path) - 1);
            hw->multi_path[sizeof(hw->multi_path) - 1] = '\0';
            hw->has_multi = 1;
            if (append_path(path, sizeof(path), base, "brightness") &&
                path_is_file(path)) {
                strncpy(hw->brightness_path, path,
                        sizeof(hw->brightness_path) - 1);
                hw->brightness_path[sizeof(hw->brightness_path) - 1] = '\0';
            }
        }

        if (contains_ci(entry->d_name, "red") && !have_red &&
            append_path(candidate, sizeof(candidate), base, "brightness") &&
            path_is_file(candidate)) {
            strncpy(hw->red_path, candidate, sizeof(hw->red_path) - 1);
            hw->red_path[sizeof(hw->red_path) - 1] = '\0';
            have_red = 1;
        }
        if (contains_ci(entry->d_name, "green") && !have_green &&
            append_path(candidate, sizeof(candidate), base, "brightness") &&
            path_is_file(candidate)) {
            strncpy(hw->green_path, candidate, sizeof(hw->green_path) - 1);
            hw->green_path[sizeof(hw->green_path) - 1] = '\0';
            have_green = 1;
        }
        if (contains_ci(entry->d_name, "blue") && !have_blue &&
            append_path(candidate, sizeof(candidate), base, "brightness") &&
            path_is_file(candidate)) {
            strncpy(hw->blue_path, candidate, sizeof(hw->blue_path) - 1);
            hw->blue_path[sizeof(hw->blue_path) - 1] = '\0';
            have_blue = 1;
        }
    }
    closedir(dir);

    if (hw->has_multi || (have_red && have_green && have_blue)) {
        hw->kind = HW_SYSFS;
        if (hw->has_multi)
            le_log_info( "using sysfs LED backend (%s)", hw->multi_path);
        else
            le_log_info( "using sysfs individual RGB LED backend");
    } else {
        hw->multi_path[0] = '\0';
        hw->red_path[0] = '\0';
        hw->green_path[0] = '\0';
        hw->blue_path[0] = '\0';
        hw->brightness_path[0] = '\0';
    }
}

static void detect_is31(struct hardware *hw)
{
    DIR *dir;
    struct dirent *entry;
    char base[MAX_PATH];
    char frame[MAX_PATH];
    char scaled[MAX_PATH];
    char boot_animation[MAX_PATH];

    dir = opendir(SYSFS_I2C_DIR);
    if (dir == NULL)
        return;
    while ((entry = readdir(dir)) != NULL) {
        if (entry->d_name[0] == '.')
            continue;
        if (!append_path(base, sizeof(base), SYSFS_I2C_DIR, entry->d_name) ||
            !append_path(frame, sizeof(frame), base, "frame") ||
            !append_path(boot_animation, sizeof(boot_animation), base,
                         "boot_animation") ||
            !path_is_file(frame) || !path_is_file(boot_animation))
            continue;
        /* Same-size MAX_PATH buffers, NUL-terminated by append_path(). */
        memcpy(hw->is31_frame_path, frame, sizeof(hw->is31_frame_path));
        hw->is31_scaled_path[0] = '\0';
        if (append_path(scaled, sizeof(scaled), base, "scaled_frame") &&
            path_is_file(scaled))
            memcpy(hw->is31_scaled_path, scaled, sizeof(hw->is31_scaled_path));
        memcpy(hw->is31_boot_animation_path, boot_animation,
               sizeof(hw->is31_boot_animation_path));
        hw->kind = HW_IS31FL3236;
        le_log_info("using IS31FL3236 LED backend (%s%s)", frame,
                    hw->is31_scaled_path[0] ? ", current-scaled levels" : "");
        break;
    }
    closedir(dir);
}

static int hardware_claim(const struct hardware *hw)
{
    if (hw->kind != HW_IS31FL3236)
        return 0;
    /* The kernel driver owns the ring's boot chase until this write. */
    if (write_text_file(hw->is31_boot_animation_path, "0\n") != 0) {
        le_log_error("could not stop IS31FL3236 boot animation");
        return -1;
    }
    le_log_info("LED boot-animation handover complete");
    return 0;
}

static int detect_i2c(void)
{
    static const unsigned int addresses[] = {
        0x32, 0x33, 0x34, 0x35, 0x60, 0x61, 0x62, 0x63, 0x64, 0x65,
        0x66, 0x67
    };
    char path[64];
    size_t i;
    int bus;

    for (bus = 0; bus < 32; bus++) {
        int fd;
        int address_selected = 0;
        snprintf(path, sizeof(path), "/dev/i2c-%d", bus);
        fd = open(path, O_RDWR | O_CLOEXEC);
        if (fd < 0)
            continue;
        for (i = 0; i < sizeof(addresses) / sizeof(addresses[0]); i++) {
            if (ioctl(fd, I2C_SLAVE, addresses[i]) == 0) {
                address_selected = 1;
                break;
            }
        }
        close(fd);
        if (address_selected) {
            le_log_info( "I2C bus %d is accessible", bus);
            le_log_info( "I2C LED driver not yet identified");
            return 1;
        }
    }
    return 0;
}

static void hardware_detect(struct hardware *hw, int force_stub)
{
    memset(hw, 0, sizeof(*hw));
    hw->kind = HW_STUB;
    if (force_stub) {
        le_log_warn( "LED stub backend forced by command line");
        return;
    }

    detect_sysfs(hw);
    if (hw->kind == HW_SYSFS)
        return;

    detect_is31(hw);
    if (hw->kind == HW_IS31FL3236)
        return;

    if (detect_i2c()) {
        hw->kind = HW_I2C_STUB;
        return;
    }
    le_log_warn( "no LED hardware found; using in-memory stub backend");
}

/* ----------------------------- JSON parser ------------------------------ */

static const char *json_skip_ws(const char *p)
{
    while (*p != '\0' && isspace((unsigned char)*p))
        p++;
    return p;
}

static int hex_digit(char c)
{
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    if (c >= 'A' && c <= 'F')
        return c - 'A' + 10;
    return -1;
}

static const char *json_string(const char *p, char *out, size_t out_size,
                               const char **endp)
{
    size_t used = 0;
    if (*p != '"')
        return NULL;
    p++;
    while (*p != '\0' && *p != '"') {
        unsigned int value = 0;
        char c = *p++;
        if (c == '\\') {
            c = *p++;
            if (c == 'u') {
                int i, digit;
                for (i = 0; i < 4; i++) {
                    digit = hex_digit(*p++);
                    if (digit < 0)
                        return NULL;
                    value = (value << 4) | (unsigned int)digit;
                }
                c = value < 128U ? (char)value : '?';
            } else {
                switch (c) {
                case '"': case '\\': case '/': break;
                case 'b': c = '\b'; break;
                case 'f': c = '\f'; break;
                case 'n': c = '\n'; break;
                case 'r': c = '\r'; break;
                case 't': c = '\t'; break;
                default: return NULL;
                }
            }
        } else if ((unsigned char)c < 0x20U) {
            return NULL;
        }
        if (out != NULL && out_size > 1 && used + 1 < out_size)
            out[used] = c;
        used++;
    }
    if (*p != '"')
        return NULL;
    if (out != NULL && out_size > 0) {
        size_t at = used < out_size ? used : out_size - 1;
        out[at] = '\0';
    }
    p++;
    if (endp != NULL)
        *endp = p;
    return p;
}

static const char *json_skip_value(const char *p, unsigned int depth)
{
    char ignored[2];
    if (depth > 32)
        return NULL;
    p = json_skip_ws(p);
    if (*p == '"')
        return json_string(p, ignored, sizeof(ignored), NULL);
    if (*p == '{' || *p == '[') {
        char opening = *p++;
        char closing = opening == '{' ? '}' : ']';
        p = json_skip_ws(p);
        if (*p == closing)
            return p + 1;
        for (;;) {
            if (opening == '{') {
                if (*p != '"')
                    return NULL;
                p = json_string(p, ignored, sizeof(ignored), NULL);
                if (p == NULL)
                    return NULL;
                p = json_skip_ws(p);
                if (*p++ != ':')
                    return NULL;
            }
            p = json_skip_value(p, depth + 1);
            if (p == NULL)
                return NULL;
            p = json_skip_ws(p);
            if (*p == closing)
                return p + 1;
            if (*p++ != ',')
                return NULL;
            p = json_skip_ws(p);
        }
    }
    if (*p == '-' || (*p >= '0' && *p <= '9')) {
        if (*p == '-')
            p++;
        if (*p == '0')
            p++;
        else {
            if (*p < '1' || *p > '9')
                return NULL;
            while (*p >= '0' && *p <= '9')
                p++;
        }
        if (*p == '.') {
            p++;
            if (*p < '0' || *p > '9')
                return NULL;
            while (*p >= '0' && *p <= '9')
                p++;
        }
        if (*p == 'e' || *p == 'E') {
            p++;
            if (*p == '+' || *p == '-')
                p++;
            if (*p < '0' || *p > '9')
                return NULL;
            while (*p >= '0' && *p <= '9')
                p++;
        }
        return p;
    }
    if (strncmp(p, "true", 4) == 0 || strncmp(p, "null", 4) == 0)
        return p + 4;
    if (strncmp(p, "false", 5) == 0)
        return p + 5;
    return NULL;
}

static int json_object_find(struct json_span object, const char *wanted,
                            struct json_span *value)
{
    const char *p = json_skip_ws(object.start);
    char key[64];
    if (p == NULL || *p++ != '{')
        return -1;
    p = json_skip_ws(p);
    if (*p == '}')
        return 0;
    for (;;) {
        const char *after_key;
        const char *start;
        const char *end;
        if (*p != '"')
            return -1;
        after_key = json_string(p, key, sizeof(key), &p);
        if (after_key == NULL)
            return -1;
        p = json_skip_ws(p);
        if (*p++ != ':')
            return -1;
        p = json_skip_ws(p);
        start = p;
        end = json_skip_value(p, 0);
        if (end == NULL)
            return -1;
        if (strcmp(key, wanted) == 0) {
            value->start = start;
            value->end = end;
            return 1;
        }
        p = json_skip_ws(end);
        if (*p == '}')
            return 0;
        if (*p++ != ',')
            return -1;
        p = json_skip_ws(p);
    }
}

static int json_span_is_object(struct json_span value)
{
    const char *p = json_skip_ws(value.start);
    return p < value.end && *p == '{';
}

static int json_get_string(struct json_span object, const char *name,
                           char *out, size_t out_size)
{
    struct json_span value;
    const char *end;
    int found = json_object_find(object, name, &value);
    if (found != 1)
        return -1;
    if (json_string(value.start, out, out_size, &end) == NULL ||
        json_skip_ws(end) != value.end)
        return -1;
    return 0;
}

static int json_get_boolean(struct json_span object, const char *name,
                            int *out)
{
    struct json_span value;
    const char *start;
    size_t length;
    int found = json_object_find(object, name, &value);
    if (found != 1)
        return -1;
    start = json_skip_ws(value.start);
    length = (size_t)(value.end - start);
    if (length == 4 && !strncmp(start, "true", 4))
        *out = 1;
    else if (length == 5 && !strncmp(start, "false", 5))
        *out = 0;
    else
        return -1;
    return 0;
}

static int json_get_unsigned(struct json_span object, const char *name,
                             unsigned long *out)
{
    struct json_span value;
    char number[64];
    size_t length;
    char *end;
    unsigned long result;
    int found = json_object_find(object, name, &value);
    if (found != 1)
        return -1;
    length = (size_t)(value.end - value.start);
    if (length == 0 || length >= sizeof(number))
        return -1;
    memcpy(number, value.start, length);
    number[length] = '\0';
    if (number[0] == '-')
        return -1;
    errno = 0;
    result = strtoul(number, &end, 10);
    if (errno == ERANGE || end == number || *end != '\0')
        return -1;
    *out = result;
    return 0;
}

static int parse_request(const char *text, struct request *request)
{
    struct json_span root, value;
    const char *end;
    unsigned long number;

    memset(request, 0, sizeof(*request));
    root.start = json_skip_ws(text);
    end = json_skip_value(root.start, 0);
    if (end == NULL || *json_skip_ws(end) != '\0')
        return -1;
    root.end = end;

    if (json_get_unsigned(root, "v", &number) != 0 || number != 1)
        return -1;
    if (json_get_unsigned(root, "id", &request->id) != 0)
        return -1;
    if (json_get_string(root, "cmd", request->command,
                        sizeof(request->command)) != 0)
        return -1;
    if (json_object_find(root, "args", &value) == 1) {
        if (!json_span_is_object(value))
            return -1;
        request->args = value;
        request->have_args = 1;
    }
    request->version = (int)number;
    return 0;
}

static int json_object_has(struct json_span object, const char *name)
{
    struct json_span value;

    return json_object_find(object, name, &value) == 1;
}

static int get_arg_unsigned(const struct request *request, const char *name,
                            unsigned int *out, unsigned int max)
{
    unsigned long value;
    if (!request->have_args ||
        json_get_unsigned(request->args, name, &value) != 0 || value > max)
        return -1;
    *out = (unsigned int)value;
    return 0;
}

static int get_arg_owner(const struct request *request, char owner[32])
{
    char parsed[64];
    size_t i;

    if (!request->have_args ||
        json_get_string(request->args, "owner", parsed, sizeof(parsed)) != 0 ||
        parsed[0] == '\0' || strlen(parsed) > 31)
        return -1;
    for (i = 0; parsed[i] != '\0'; i++) {
        unsigned char c = (unsigned char)parsed[i];
        if (!isalnum(c) && c != '_' && c != '-')
            return -1;
    }
    memcpy(owner, parsed, i + 1);
    return 0;
}

static int get_arg_levels(const struct request *request,
                          unsigned int levels[RING_PIXELS])
{
    char text[64];
    size_t i;

    if (!request->have_args ||
        json_get_string(request->args, "levels", text, sizeof(text)) != 0 ||
        strlen(text) != RING_PIXELS * 2)
        return -1;
    for (i = 0; i < RING_PIXELS; i++) {
        int high = hex_digit(text[i * 2]);
        int low = hex_digit(text[i * 2 + 1]);
        if (high < 0 || low < 0)
            return -1;
        levels[i] = (unsigned int)((high << 4) | low);
    }
    return 0;
}

static int get_arg_profile_field(const struct request *request,
                                  const char *field, int *profile)
{
    char name[32];
    int i;
    if (!request->have_args ||
        json_get_string(request->args, field, name, sizeof(name)) != 0)
        return -1;
    for (i = 0; i < PROFILE_COUNT; i++) {
        if (strcmp(name, profile_names[i]) == 0) {
            *profile = i;
            return 0;
        }
    }
    return -1;
}

static int get_arg_profile(const struct request *request, int *profile)
{
    return get_arg_profile_field(request, "name", profile);
}

/* ----------------------------- State storage ---------------------------- */

static void default_state(struct led_state *state)
{
    memset(state, 0, sizeof(*state));
    state->boot.r = 0;
    state->boot.g = 96;
    state->boot.b = 255;
    state->boot.brightness = 100;
    state->current = state->boot;

    state->profiles[PROFILE_LISTENING] = (struct colour){72, 185, 255, 100};
    state->profiles[PROFILE_THINKING] = (struct colour){168, 115, 239, 100};
    state->profiles[PROFILE_ERROR] = (struct colour){239, 80, 80, 100};
    state->profiles[PROFILE_DND] = (struct colour){190, 35, 35, 100};
    /* Deep red at low brightness: red preserves dark adaptation, and 12%
       is legible in a dark room without lighting it. */
    state->profiles[PROFILE_NIGHT] = (struct colour){255, 40, 0, 12};
    state->night_enabled = 0;
    state->night_start_minute = 22 * 60;
    state->night_end_minute = 7 * 60;
    /* A resting ring shows the dim green front indicator by default (#110);
       events light the ring and it returns to the indicator. */
    state->idle_mode = IDLE_MODE_INDICATOR;
    /* Sleep light defaults: off, a dark-room-deep red at low brightness. */
    state->sleep_mode = SLEEP_MODE_OFF;
    state->sleep_brightness = 8U;
    state->sleep_period_ms = 8000U;
    state->sleep_timer_minutes = 0;
    state->sleep_restore_on_boot = 0;
    state->speech_reactive = 1;
    state->speech_style = SPEECH_STYLE_GLOW;
    state->ring_aim = 1;
    state->music_style = MUSIC_STYLE_LIVELY;
    state->auto_brightness = 0;
}

static void read_colour(struct json_span object, struct colour *colour,
                        int require_brightness)
{
    unsigned int value;
    if (get_arg_unsigned(&(struct request){.args = object, .have_args = 1},
                         "r", &value, 255) == 0)
        colour->r = value;
    if (get_arg_unsigned(&(struct request){.args = object, .have_args = 1},
                         "g", &value, 255) == 0)
        colour->g = value;
    if (get_arg_unsigned(&(struct request){.args = object, .have_args = 1},
                         "b", &value, 255) == 0)
        colour->b = value;
    if (require_brightness &&
        get_arg_unsigned(&(struct request){.args = object, .have_args = 1},
                         "brightness", &value, 100) == 0)
        colour->brightness = value;
}

static void load_state(struct led_state *state)
{
    int fd;
    ssize_t n;
    char text[LE_ADAPTER_MSG_MAX + 1];
    struct json_span root, object;
    size_t i;

    fd = open(STATE_PATH, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        /* Carry a device forward from the old ramdisk location once; it is
           read-only here and the next save writes to the persistent path. */
        fd = open(LEGACY_STATE_PATH, O_RDONLY | O_CLOEXEC);
        if (fd >= 0)
            le_log_info("ledd: loading LED state from the legacy path");
    }
    if (fd < 0)
        return;
    n = read(fd, text, sizeof(text) - 1);
    close(fd);
    if (n <= 0 || (size_t)n >= sizeof(text) - 1)
        return;
    text[n] = '\0';
    root.start = json_skip_ws(text);
    root.end = json_skip_value(root.start, 0);
    if (root.end == NULL || *json_skip_ws(root.end) != '\0' ||
        !json_span_is_object(root))
        return;

    if (json_object_find(root, "boot_profile", &object) == 1 &&
        json_span_is_object(object)) {
        read_colour(object, &state->boot, 1);
    }
    if (json_object_find(root, "current", &object) == 1 &&
        json_span_is_object(object)) {
        read_colour(object, &state->current, 1);
    }
    if (json_object_find(root, "night", &object) == 1 &&
        json_span_is_object(object)) {
        struct request r = { .args = object, .have_args = 1 };
        unsigned int v;

        if (get_arg_unsigned(&r, "enabled", &v, 1) == 0)
            state->night_enabled = (int)v;
        if (get_arg_unsigned(&r, "start_minute", &v, 1439) == 0)
            state->night_start_minute = (int)v;
        if (get_arg_unsigned(&r, "end_minute", &v, 1439) == 0)
            state->night_end_minute = (int)v;
    }
    if (json_object_find(root, "profiles", &object) == 1 &&
        json_span_is_object(object)) {
        for (i = 0; i < PROFILE_COUNT; i++) {
            struct json_span profile;
            if (json_object_find(object, profile_names[i], &profile) == 1 &&
                json_span_is_object(profile)) {
                read_colour(profile, &state->profiles[i], 1);
            }
        }
    }
    {
        unsigned int mode = (unsigned int)IDLE_MODE_INDICATOR, policy = 0U;

        if (json_object_find(root, "idle", &object) == 1 &&
            json_span_is_object(object)) {
            struct request r = { .args = object, .have_args = 1 };
            unsigned int v;
            if (get_arg_unsigned(&r, "mode", &v, IDLE_MODE_ALWAYS) == 0)
                mode = v;
            if (get_arg_unsigned(&r, "policy", &v, 0xffffU) == 0)
                policy = v;
            if (get_arg_unsigned(&r, "auto_off_minutes", &v, 60U) == 0 &&
                idle_auto_off_minutes_valid(v))
                state->idle_auto_off_minutes = (int)v;
        }
        if (policy >= IDLE_POLICY_VERSION) {
            state->idle_mode = (int)mode;
        } else {
            /* Upgrade: the stored mode (if any) was chosen under the old
               always-on or dark default; adopt the green front indicator. */
            state->idle_mode = IDLE_MODE_INDICATOR;
            state->idle_policy_upgraded = 1;
        }
    }
    if (json_object_find(root, "sleep", &object) == 1 &&
        json_span_is_object(object)) {
        struct request r = { .args = object, .have_args = 1 };
        unsigned int v;
        if (get_arg_unsigned(&r, "mode", &v, SLEEP_MODE_PULSE) == 0)
            state->sleep_mode = (int)v;
        if (get_arg_unsigned(&r, "brightness", &v, SLEEP_BRIGHTNESS_MAX) == 0)
            state->sleep_brightness = v;
        if (get_arg_unsigned(&r, "period_ms", &v, SLEEP_PERIOD_MAX_MS) == 0 &&
            v >= SLEEP_PERIOD_MIN_MS)
            state->sleep_period_ms = v;
        if (get_arg_unsigned(&r, "timer_minutes", &v,
                             (unsigned int)SLEEP_TIMER_MAX_MINUTES) == 0)
            state->sleep_timer_minutes = (int)v;
        if (get_arg_unsigned(&r, "restore_on_boot", &v, 1) == 0)
            state->sleep_restore_on_boot = (int)v;
    }
    /* Absent in a state file from before the setting existed: stays on. */
    if (json_object_find(root, "speech", &object) == 1 &&
        json_span_is_object(object)) {
        struct request r = { .args = object, .have_args = 1 };
        unsigned int v;
        if (get_arg_unsigned(&r, "reactive", &v, 1) == 0)
            state->speech_reactive = (int)v;
        if (get_arg_unsigned(&r, "style", &v, SPEECH_STYLE_COUNT - 1U) == 0)
            state->speech_style = (int)v;
        if (get_arg_unsigned(&r, "aim", &v, 1) == 0)
            state->ring_aim = (int)v;
    }
    if (json_object_find(root, "music", &object) == 1 &&
        json_span_is_object(object)) {
        struct request r = { .args = object, .have_args = 1 };
        unsigned int v;
        if (get_arg_unsigned(&r, "style", &v, MUSIC_STYLE_COUNT - 1U) == 0)
            state->music_style = (int)v;
    }
    if (json_object_find(root, "room_light", &object) == 1 &&
        json_span_is_object(object)) {
        struct request r = { .args = object, .have_args = 1 };
        unsigned int v;
        if (get_arg_unsigned(&r, "auto", &v, 1) == 0)
            state->auto_brightness = (int)v;
    }
}

static int persist_state(const struct led_state *state);

/* Write an upgraded idle policy back once, so the reset happens on the first
   boot of the new release only.  A failed write is retried on the next boot;
   the in-memory mode is already the indicator either way. */
static void finish_idle_policy_upgrade(struct led_state *state)
{
    if (!state->idle_policy_upgraded)
        return;
    if (persist_state(state) == 0) {
        state->idle_policy_upgraded = 0;
        le_log_info("ledd: idle ring reset to the green indicator for this release");
    } else {
        le_log_warn("ledd: idle ring upgrade not persisted; will retry next boot");
    }
}

/*
 * One-time move to do not disturb (src/dnd.h).  The first start without a
 * dnd.json writes one from what this device had: the old switch (the flag
 * file), night mode's window and brightness, and the sleep light's style.
 * Night mode becomes the schedule, so it now silences sounds too; the
 * sleep light becomes the night light shown while the mode is on, and its
 * manual switch is turned off so it does not also glow all day.
 */
static void dnd_migrate(struct led_state *state)
{
    struct le_dnd d;
    int was_on;

    if (le_dnd_load(NULL, &d) != 0)
        return;
    was_on = d.manual == 1;
    le_dnd_defaults(&d);
    d.schedule = state->night_enabled ? 1 : 0;
    d.start_minute = state->night_start_minute;
    d.end_minute = state->night_end_minute;
    d.quiet_brightness = (int)(state->profiles[PROFILE_NIGHT].brightness > 100U
                               ? 100U : state->profiles[PROFILE_NIGHT].brightness);
    if (state->sleep_mode != SLEEP_MODE_OFF) {
        d.ring = LE_DND_RING_NIGHT_LIGHT;
        d.pulse = state->sleep_mode == SLEEP_MODE_PULSE;
    }
    if (was_on)
        le_dnd_set(&d, 1, time(NULL));
    if (le_dnd_save(NULL, &d) != 0) {
        le_log_warn("ledd: do not disturb settings not migrated yet; will retry next start");
        return;
    }
    le_log_info("ledd: night mode and the sleep light moved into do not disturb");
    if (state->night_enabled || state->sleep_mode != SLEEP_MODE_OFF ||
        state->sleep_restore_on_boot) {
        state->night_enabled = 0;
        state->sleep_mode = SLEEP_MODE_OFF;
        state->sleep_restore_on_boot = 0;
        if (persist_state(state) != 0)
            le_log_warn("ledd: old night and sleep light settings not cleared");
    }
}

static int persist_state(const struct led_state *state)
{
    /* The persistent config directory exists on a provisioned device, but
       create it rather than losing the first save if it does not. */
    (void)mkdir("/data/libreecho", 0755);
    (void)mkdir("/data/libreecho/config", 0755);

    char text[4096];
    char temp_path[MAX_PATH];
    int n, fd;
    size_t i;

    n = snprintf(text, sizeof(text),
        "{\"current\":{\"r\":%u,\"g\":%u,\"b\":%u,\"brightness\":%u},"
        "\"boot_profile\":{\"r\":%u,\"g\":%u,\"b\":%u,\"brightness\":%u},"
        "\"night\":{\"enabled\":%d,\"start_minute\":%d,\"end_minute\":%d},"
        "\"idle\":{\"mode\":%d,\"policy\":%u,\"auto_off_minutes\":%d},"
        "\"sleep\":{\"mode\":%d,\"brightness\":%u,\"period_ms\":%u,"
        "\"timer_minutes\":%d,\"restore_on_boot\":%d},"
        "\"speech\":{\"reactive\":%d,\"style\":%d,\"aim\":%d},"
        "\"music\":{\"style\":%d},"
        "\"room_light\":{\"auto\":%d},"
        "\"profiles\":{",
        state->current.r, state->current.g, state->current.b,
        state->current.brightness, state->boot.r, state->boot.g, state->boot.b,
        state->boot.brightness, state->night_enabled,
        state->night_start_minute, state->night_end_minute,
        state->idle_mode, IDLE_POLICY_VERSION, state->idle_auto_off_minutes,
        state->sleep_mode,
        state->sleep_brightness, state->sleep_period_ms,
        state->sleep_timer_minutes, state->sleep_restore_on_boot,
        state->speech_reactive ? 1 : 0, state->speech_style,
        state->ring_aim ? 1 : 0, state->music_style, state->auto_brightness ? 1 : 0);
    if (n < 0 || (size_t)n >= sizeof(text))
        return -1;
    for (i = 0; i < PROFILE_COUNT; i++) {
        int added = snprintf(text + n, sizeof(text) - (size_t)n,
            "%s\"%s\":{\"r\":%u,\"g\":%u,\"b\":%u,\"brightness\":%u}",
            i == 0 ? "" : ",", profile_names[i], state->profiles[i].r,
            state->profiles[i].g, state->profiles[i].b,
            state->profiles[i].brightness);
        if (added < 0 || (size_t)added >= sizeof(text) - (size_t)n)
            return -1;
        n += added;
    }
    if ((size_t)n + 3 >= sizeof(text))
        return -1;
    text[n++] = '}';
    text[n++] = '}';
    text[n] = '\0';

    /*
     * A fixed temporary name, not one suffixed with the pid.  The data
     * contract that guards /data matches file names exactly, so a uniquely
     * named leftover from an interrupted save would be an unknown file and
     * would block every service at the next boot.  There is a single writer
     * here, so a constant name is safe and always recognisable.
     */
    snprintf(temp_path, sizeof(temp_path), "%s.tmp", STATE_PATH);
    fd = open(temp_path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) {
        le_log_warn( "cannot persist LED state at %s: %s",
                    STATE_PATH, strerror(errno));
        return -1;
    }
    if (write_all_fd(fd, text, strlen(text)) != 0 || fsync(fd) != 0 ||
        close(fd) != 0 || rename(temp_path, STATE_PATH) != 0) {
        le_log_warn( "atomic LED state write failed: %s",
                    strerror(errno));
        close(fd);
        unlink(temp_path);
        return -1;
    }
    return 0;
}

/* --------------------------- Protocol and loop -------------------------- */

static int response_escape(char *out, size_t size, const char *text)
{
    size_t used = 0;
    while (*text != '\0' && used + 2 < size) {
        unsigned char c = (unsigned char)*text++;
        if (c == '"' || c == '\\') {
            if (used + 2 >= size)
                return -1;
            out[used++] = '\\';
            out[used++] = (char)c;
        } else if (c == '\n' || c == '\r' || c == '\t') {
            if (used + 2 >= size)
                return -1;
            out[used++] = '\\';
            out[used++] = c == '\n' ? 'n' : c == '\r' ? 'r' : 't';
        } else if (c < 0x20U) {
            if (used + 6 >= size)
                return -1;
            used += (size_t)snprintf(out + used, size - used, "\\u%04x", c);
        } else {
            out[used++] = (char)c;
        }
    }
    if (*text != '\0' || used >= size)
        return -1;
    out[used] = '\0';
    return (int)used;
}

static int send_all(int fd, const char *buffer, size_t length)
{
    size_t done = 0;
    while (done < length) {
        ssize_t n = send(fd, buffer + done, length - done, MSG_NOSIGNAL);
        if (n < 0 && errno == EINTR)
            continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            struct pollfd pfd = {fd, POLLOUT, 0};
            if (poll(&pfd, 1, 1000) <= 0)
                return -1;
            continue;
        }
        if (n <= 0)
            return -1;
        done += (size_t)n;
    }
    return 0;
}

static int send_response(int fd, unsigned long id, int ok, const char *data,
                         const char *error)
{
    char escaped[256];
    char response[LE_ADAPTER_MSG_MAX + 1];
    int n;

    if (ok) {
        n = snprintf(response, sizeof(response),
                     "{\"v\":1,\"id\":%lu,\"ok\":true,\"data\":%s}\n",
                     id, data != NULL ? data : "{}");
    } else {
        if (response_escape(escaped, sizeof(escaped),
                            error != NULL ? error : "request rejected") < 0)
            return -1;
        n = snprintf(response, sizeof(response),
                     "{\"v\":1,\"id\":%lu,\"ok\":false,\"error\":\"%s\"}\n",
                     id, escaped);
    }
    if (n < 0 || (size_t)n >= sizeof(response))
        return -1;
    return send_all(fd, response, (size_t)n);
}

static void apply_animated(struct daemon_context *ctx, double now)
{
    struct colour output = ctx->state.current;
    double phase = (now - ctx->animation_started) * 0.5;
    double wave;
    double multiplier;

    while (phase >= 1.0)
        phase -= 1.0;
    wave = 0.5 + 0.5 * sine_approx(phase * 6.28318530717958647692);
    multiplier = 0.30 + 0.70 * wave;
    hardware_apply_level(ctx, &output,
                         (double)ctx->state.current.brightness * multiplier);
}

static unsigned int visualizer_energy(unsigned int level)
{
    /* A gentle linear/quadratic blend keeps quiet detail without clipping. */
    return (level * level + 255U * level + 255U) / 510U;
}

static unsigned int group_delta(unsigned int a, unsigned int b)
{
    return a > b ? a - b : b - a;
}

static void pixel_add_scaled(struct pixel *pixel,
                             unsigned int r, unsigned int g, unsigned int b,
                             unsigned int scale)
{
    unsigned int add;

    add = r * scale / 255U;
    pixel->r = pixel->r + add > 255U ? 255U : pixel->r + add;
    add = g * scale / 255U;
    pixel->g = pixel->g + add > 255U ? 255U : pixel->g + add;
    add = b * scale / 255U;
    pixel->b = pixel->b + add > 255U ? 255U : pixel->b + add;
}

static void trigger_visualizer_rhythm(struct daemon_context *ctx,
                                      double now,
                                      unsigned int onset,
                                      unsigned int low_delta,
                                      unsigned int mid_delta,
                                      unsigned int high_delta)
{
    unsigned int pulse;
    unsigned int step = 1;

    if (now < ctx->visualizer_rhythm_ready_at || onset < 30U)
        return;

    if (high_delta > low_delta + 18U && high_delta > mid_delta)
        step = 2U;
    else if (mid_delta > low_delta + 14U && mid_delta >= high_delta)
        step = 1U;
    else if (low_delta > mid_delta + high_delta / 2U)
        step = 3U;

    ctx->visualizer_rhythm_step =
        (ctx->visualizer_rhythm_step + step) % RING_PIXELS;
    pulse = onset * 4U;
    if (high_delta > low_delta && high_delta > mid_delta)
        pulse += 24U;
    else if (mid_delta > low_delta)
        pulse += 16U;
    if (pulse > 170U)
        pulse = 170U;
    if (pulse > ctx->visualizer_rhythm_pulse)
        ctx->visualizer_rhythm_pulse = pulse;
    ctx->visualizer_rhythm_ready_at = now + VISUALIZER_RHYTHM_COOLDOWN_SECONDS;
}

static unsigned int visualizer_fall(unsigned int value, unsigned int per_step,
                                    double steps)
{
    double fall = (double)per_step * steps + 0.5;

    return (double)value > fall ? value - (unsigned int)fall : 0U;
}

/* Release beat/pulse/impact by the time elapsed since the last decay. */
static void visualizer_decay(struct daemon_context *ctx, double now)
{
    double elapsed = now - ctx->visualizer_decay_at;
    double steps;

    if (elapsed <= 0.0)
        return;
    ctx->visualizer_decay_at = now;
    if (elapsed > 0.5)
        elapsed = 0.5;
    steps = elapsed * 1000.0 / VISUALIZER_DECAY_STEP_MS;
    ctx->visualizer_beat = visualizer_fall(ctx->visualizer_beat, 14U, steps);
    ctx->visualizer_rhythm_pulse =
        visualizer_fall(ctx->visualizer_rhythm_pulse, 18U, steps);
    ctx->visualizer_impact = visualizer_fall(ctx->visualizer_impact, 12U, steps);
}

/*
 * Legacy v1 major music FX triggers are intentionally absent (UI#65).
 *
 * The compatibility path keeps compatible rendering -- the twelve-level
 * spectrum, the rhythm step/pulse, the beat halo, mood palettes and output
 * priority -- but it may not start a major overlay.  A generic transient
 * overlay cannot meet the structural (feature-vector) confidence bar the v2
 * director requires, and a purely elapsed-time or cooldown-expiry effect is
 * exactly the forbidden decoration.  Major transitions therefore live only in
 * the v2 director/render path (#64, #65).
 */
static int classify_visualizer_mood(unsigned int energy, unsigned int flux,
                                    unsigned int low, unsigned int mid,
                                    unsigned int high)
{
    /*
     * This is intentionally an acoustic mood estimate, not a genre claim.
     * Sustained high energy plus transients or a bright spectrum reads as
     * intense; quieter, low-flux material reads as calm.
     */
    if (energy >= 178U ||
        (energy >= 132U &&
         (flux >= 9U || mid + high / 2U > low + 18U)))
        return VISUALIZER_MOOD_INTENSE;
    if (energy >= 88U || flux >= 13U ||
        (energy >= 70U && high > low + 26U))
        return VISUALIZER_MOOD_ENERGETIC;
    if (energy <= 68U && flux <= 7U)
        return VISUALIZER_MOOD_CALM;
    return VISUALIZER_MOOD_BALANCED;
}

static void update_visualizer_mood(struct daemon_context *ctx,
                                   const unsigned int levels[RING_PIXELS],
                                   int first_frame)
{
    unsigned int energy = 0, low = 0, mid = 0, high = 0, flux = 0;
    int candidate;
    size_t i;

    for (i = 0; i < RING_PIXELS; i++) {
        energy += levels[i];
        if (i < 4)
            low += levels[i];
        else if (i < 9)
            mid += levels[i];
        else
            high += levels[i];
        if (!first_frame && levels[i] > ctx->visualizer_levels[i])
            flux += levels[i] - ctx->visualizer_levels[i];
    }
    energy /= RING_PIXELS;
    low /= 4U;
    mid /= 5U;
    high /= 3U;
    flux /= RING_PIXELS;

    if (first_frame) {
        ctx->visualizer_energy_ema = energy;
        ctx->visualizer_flux_ema = flux;
    } else {
        ctx->visualizer_energy_ema =
            (ctx->visualizer_energy_ema * 3U + energy + 2U) / 4U;
        ctx->visualizer_flux_ema =
            (ctx->visualizer_flux_ema * 2U + flux + 1U) / 3U;
    }

    candidate = classify_visualizer_mood(ctx->visualizer_energy_ema,
                                         ctx->visualizer_flux_ema,
                                         low, mid, high);
    if (first_frame) {
        ctx->visualizer_mood = candidate;
        ctx->visualizer_mood_candidate = candidate;
        ctx->visualizer_mood_candidate_frames = 0;
    } else if (candidate == ctx->visualizer_mood) {
        ctx->visualizer_mood_candidate = candidate;
        ctx->visualizer_mood_candidate_frames = 0;
    } else if (candidate != ctx->visualizer_mood_candidate) {
        ctx->visualizer_mood_candidate = candidate;
        ctx->visualizer_mood_candidate_frames = 1;
    } else if (++ctx->visualizer_mood_candidate_frames >= 3U) {
        ctx->visualizer_mood = candidate;
        ctx->visualizer_mood_candidate_frames = 0;
    }

    if (flux * 3U > ctx->visualizer_impact) {
        ctx->visualizer_impact = flux * 3U;
        if (ctx->visualizer_impact > 100U)
            ctx->visualizer_impact = 100U;
    }
}

static int music_style_is_calm(const struct daemon_context *ctx)
{
    return ctx->state.music_style > MUSIC_STYLE_LIVELY &&
           ctx->state.music_style < MUSIC_STYLE_COUNT;
}

/* Calm looks: album colours, brightness from loudness smoothed over
   seconds.  v2 frames carry a loudness; a v1 spectrum uses its mean. */
static void apply_music_calm(struct daemon_context *ctx, double now)
{
    struct led_rgb frame[RING_PIXELS];
    double loudness, beat;

    if (ctx->music_active) {
        const struct le_music_features *f = &ctx->music_features;

        loudness = f->loudness_fast / 255.0;
        beat = f->onset_low / 255.0;
        le_calm_set_bands(&ctx->calm, f->onset_low / 255.0,
                          f->onset_mid / 255.0, f->onset_high / 255.0);
        if ((f->events & LE_MUSIC_EVENT_KICK) &&
            f->beat_strength / 255.0 > beat)
            beat = f->beat_strength / 255.0;
    } else {
        unsigned int sum = 0;
        size_t i;

        visualizer_decay(ctx, now);
        for (i = 0; i < RING_PIXELS; i++)
            sum += ctx->visualizer_smoothed[i];
        loudness = sum / (255.0 * RING_PIXELS);
        beat = ctx->visualizer_beat / 120.0;
        {
            /* A v1 spectrum: its twelve bands in thirds. */
            double third[3] = {0.0, 0.0, 0.0};

            for (i = 0; i < RING_PIXELS; i++)
                third[i * 3U / RING_PIXELS] += ctx->visualizer_smoothed[i];
            le_calm_set_bands(&ctx->calm, third[0] / (255.0 * 4.0),
                              third[1] / (255.0 * 4.0),
                              third[2] / (255.0 * 4.0));
        }
    }
    le_calm_render(&ctx->calm,
                   (enum le_calm_look)(ctx->state.music_style - 1),
                   loudness, beat, now, frame);
    output_music_rgb(ctx, frame, ctx->music_active ? ctx->music_brightness
                                                   : ctx->visualizer_brightness);
}

static void apply_visualizer(struct daemon_context *ctx, double now)
{
    static const struct pixel palettes[VISUALIZER_MOOD_COUNT][RING_PIXELS + 1] = {
        {
            {20, 118, 188}, {16, 158, 214}, {18, 190, 198},
            {42, 210, 176}, {80, 215, 178}, {72, 186, 224},
            {68, 138, 238}, {92, 104, 232}, {124, 92, 224},
            {142, 108, 220}, {96, 128, 230}, {46, 154, 222},
            {20, 118, 188}
        },
        {
            {255, 150, 28}, {245, 200, 34}, {136, 224, 54},
            {34, 218, 126}, {16, 196, 188}, {20, 150, 242},
            {62, 96, 244}, {126, 72, 238}, {202, 54, 218},
            {244, 56, 154}, {255, 76, 78}, {255, 112, 38},
            {255, 150, 28}
        },
        {
            {255, 42, 132}, {255, 54, 64}, {255, 142, 22},
            {250, 224, 28}, {74, 236, 54}, {16, 226, 166},
            {14, 196, 246}, {26, 108, 255}, {112, 52, 255},
            {214, 38, 246}, {255, 32, 190}, {255, 34, 104},
            {255, 42, 132}
        },
        {
            {255, 18, 8}, {255, 54, 8}, {255, 102, 8},
            {255, 162, 12}, {255, 74, 8}, {238, 24, 10},
            {206, 8, 20}, {255, 14, 54}, {218, 12, 86},
            {255, 28, 34}, {255, 72, 10}, {255, 30, 8},
            {255, 18, 8}
        }
    };
    static const double drift_rates[VISUALIZER_MOOD_COUNT] =
        {0.10, 0.22, 0.48, 0.78};
    const struct pixel *palette = palettes[ctx->visualizer_mood];
    struct pixel pixels[RING_PIXELS];
    double drift_phase = (now - ctx->visualizer_started) *
                         drift_rates[ctx->visualizer_mood];
    unsigned int drift;
    unsigned int average = 0;
    unsigned int base;
    unsigned int pulse;
    size_t i;

    if (music_style_is_calm(ctx)) {
        apply_music_calm(ctx, now);
        return;
    }
    visualizer_decay(ctx, now);
    pulse = ctx->visualizer_rhythm_pulse;
    for (i = 0; i < RING_PIXELS; i++)
        average += ctx->visualizer_smoothed[i];
    average /= RING_PIXELS;
    base = 10U + average / 5U;
    if (ctx->visualizer_mood >= VISUALIZER_MOOD_ENERGETIC)
        base += 10U;
    if (ctx->visualizer_mood == VISUALIZER_MOOD_INTENSE)
        base += 8U;

    while (drift_phase >= 1.0)
        drift_phase -= 1.0;
    drift = (unsigned int)((0.5 + 0.5 *
                            sine_approx(drift_phase *
                                        6.28318530717958647692)) * 48.0);
    for (i = 0; i < RING_PIXELS; i++) {
        unsigned int position =
            (i + RING_PIXELS - ctx->visualizer_rhythm_step) % RING_PIXELS;
        unsigned int band_energy =
            visualizer_energy(ctx->visualizer_smoothed[i]);
        unsigned int motif;
        unsigned int energy;
        unsigned int r, g, b;

        position %= 4U;
        motif = position == 0U ? 112U :
                position == 1U ? 62U :
                position == 3U ? 44U : 20U;
        r = (palette[i].r * (255U - drift) +
             palette[i + 1].r * drift + 127U) / 255U;
        g = (palette[i].g * (255U - drift) +
             palette[i + 1].g * drift + 127U) / 255U;
        b = (palette[i].b * (255U - drift) +
             palette[i + 1].b * drift + 127U) / 255U;
        energy = base + band_energy / 3U + motif * average / 255U +
                 motif * pulse / 128U;
        if (energy > 255U)
            energy = 255U;
        pixels[i].r = (r * energy * ctx->visualizer_brightness + 12750U) /
                      25500U;
        pixels[i].g = (g * energy * ctx->visualizer_brightness + 12750U) /
                      25500U;
        pixels[i].b = (b * energy * ctx->visualizer_brightness + 12750U) /
                      25500U;
        if (ctx->visualizer_impact > 0) {
            unsigned int impact = ctx->visualizer_impact *
                                  ctx->visualizer_brightness / 100U;
            pixels[i].r = pixels[i].r + r * impact / 510U > 255U
                        ? 255U : pixels[i].r + r * impact / 510U;
            pixels[i].g = pixels[i].g + g * impact / 510U > 255U
                        ? 255U : pixels[i].g + g * impact / 510U;
            pixels[i].b = pixels[i].b + b * impact / 510U > 255U
                        ? 255U : pixels[i].b + b * impact / 510U;
        }
    }

    /* A decaying halo follows full-spectrum rhythm hits, not just bass. */
    if (ctx->visualizer_beat > 0) {
        static const unsigned int accent_offsets[] = {0, 1, 11, 2, 10};
        static const unsigned int accent_weights[] = {100, 58, 50, 26, 22};
        for (i = 0; i < sizeof(accent_offsets) / sizeof(accent_offsets[0]); i++) {
            unsigned int at = (ctx->visualizer_rhythm_step +
                               accent_offsets[i]) % RING_PIXELS;
            unsigned int accent = ctx->visualizer_beat *
                                  accent_weights[i] *
                                  ctx->visualizer_brightness / 10000U;
            pixels[at].r = pixels[at].r + accent > 255U
                         ? 255U : pixels[at].r + accent;
            pixels[at].g = pixels[at].g + accent / 3U > 255U
                         ? 255U : pixels[at].g + accent / 3U;
        }
    }
    if (ctx->visualizer_fx_frames > 0) {
        unsigned int total = ctx->visualizer_fx_kind == 4U ? 10U : 5U;
        unsigned int age = total > ctx->visualizer_fx_frames
                         ? total - ctx->visualizer_fx_frames : 0U;
        unsigned int strength = ctx->visualizer_fx_kind == 4U
                              ? 132U - age * 10U
                              : 150U - age * 24U;
        unsigned int head = (ctx->visualizer_fx_phase + age) % RING_PIXELS;

        if (ctx->visualizer_fx_kind == 4U) {
            pixel_add_scaled(&pixels[head], 245U, 255U, 255U, strength);
            pixel_add_scaled(&pixels[(head + 11U) % RING_PIXELS],
                             40U, 190U, 255U, strength * 3U / 4U);
            pixel_add_scaled(&pixels[(head + 10U) % RING_PIXELS],
                             90U, 80U, 255U, strength / 2U);
            pixel_add_scaled(&pixels[(head + 9U) % RING_PIXELS],
                             255U, 70U, 190U, strength / 4U);
        } else if (ctx->visualizer_fx_kind == 2U) {
            pixel_add_scaled(&pixels[head], 255U, 230U, 120U, strength);
            pixel_add_scaled(&pixels[(head + 6U) % RING_PIXELS],
                             80U, 210U, 255U, strength * 3U / 4U);
            pixel_add_scaled(&pixels[(head + 1U) % RING_PIXELS],
                             255U, 90U, 190U, strength / 2U);
            pixel_add_scaled(&pixels[(head + 5U) % RING_PIXELS],
                             80U, 120U, 255U, strength / 2U);
        } else if (ctx->visualizer_fx_kind == 3U) {
            for (i = 0; i < RING_PIXELS; i += 3U)
                pixel_add_scaled(&pixels[(head + i) % RING_PIXELS],
                                 210U, 245U, 255U, strength * 2U / 3U);
        } else {
            pixel_add_scaled(&pixels[head], 255U, 255U, 210U, strength);
            pixel_add_scaled(&pixels[(head + 11U) % RING_PIXELS],
                             255U, 132U, 28U, strength * 2U / 3U);
            pixel_add_scaled(&pixels[(head + 10U) % RING_PIXELS],
                             255U, 48U, 120U, strength / 3U);
        }
        ctx->visualizer_fx_frames--;
        if (ctx->visualizer_fx_frames == 0)
            ctx->visualizer_fx_kind = 0;
    }
    if (ctx->music_active) {
        apply_music_v2(ctx, now);
    } else {
        struct led_rgb frame[RING_PIXELS];
        size_t p;

        for (p = 0; p < RING_PIXELS; p++)
            frame[p] = (struct led_rgb){pixels[p].r, pixels[p].g, pixels[p].b};
        output_music_rgb(ctx, frame, ctx->visualizer_brightness);
    }
}

static void expire_visualizer(struct daemon_context *ctx, double now)
{
    if (ctx->visualizer_active &&
        now - ctx->visualizer_last_frame > VISUALIZER_TIMEOUT_SECONDS) {
        ctx->visualizer_active = 0;
        ctx->visualizer_owner[0] = '\0';
        ctx->visualizer_impact = 0;
        ctx->visualizer_rhythm_pulse = 0;
        ctx->visualizer_rhythm_ready_at = 0.0;
        ctx->visualizer_fx_kind = 0;
        ctx->visualizer_fx_frames = 0;
        /* An expired stream releases the v2 session so a resumed producer is
           treated as a fresh start rather than as stale/reordered frames. */
        ctx->music_active = 0;
        le_music_stream_reset(&ctx->music_stream);
    }
}

static void copy_pattern_owner(char *destination, const char *source);

/*
 * Render a 0..100 reading as a filled arc around the ring.  The IS31FL3236
 * backend drives all twelve pixels individually, so a level can be shown as
 * a proportion of the ring rather than as a colour change.  On the
 * single-RGB backends hardware_write_pixels() averages the pixels down, so
 * the same arc degrades to proportional dimming instead of being lost.
 */
static void apply_meter(struct daemon_context *ctx)
{
    struct pixel pixels[RING_PIXELS];
    unsigned int scaled = ctx->meter_value * RING_PIXELS;
    unsigned int filled = scaled / 100U;
    unsigned int partial = scaled % 100U;
    unsigned int brightness = ctx->meter_colour.brightness;
    size_t i;

    for (i = 0; i < RING_PIXELS; i++) {
        unsigned int level;

        if (i < filled)
            level = 100U;
        else if (i == filled && partial)
            level = partial;
        else
            level = METER_TRACK_PERCENT;
        /*
         * A reading of zero still lights the first pixel at the track level,
         * which keeps "volume 0" distinguishable from "ring off" -- pressing
         * volume-down to silence should still acknowledge the press.
         *
         * level is a spatial arc fraction; the master brightness is applied
         * once by the output stage, not baked in here.
         */
        pixels[i].r = ctx->meter_colour.r * level / 100U;
        pixels[i].g = ctx->meter_colour.g * level / 100U;
        pixels[i].b = ctx->meter_colour.b * level / 100U;
    }
    output_pixels(ctx, pixels, brightness);
}

static void start_meter(struct daemon_context *ctx, unsigned int value,
                        const struct colour *colour, unsigned int hold_ms,
                        const char *owner, double now)
{
    ctx->meter_value = value > 100U ? 100U : value;
    ctx->meter_colour = *colour;
    if (!hold_ms || hold_ms > METER_MAX_HOLD_MS)
        hold_ms = METER_DEFAULT_HOLD_MS;
    ctx->meter_expires = now + hold_ms / 1000.0;
    copy_pattern_owner(ctx->meter_owner, owner);
    ctx->meter_active = 1;
    if (ctx->music_active)
        le_music_director_interrupt(&ctx->music_director);
}

/* Voice indicators keep the ring while a turn runs, even over a ringing timer. */
static int pattern_is_voice(const struct daemon_context *ctx)
{
    return ctx->pattern_active &&
           (!strcmp(ctx->pattern_owner, "esphome") ||
            !strcmp(ctx->pattern_owner, "wakeword") ||
            !strcmp(ctx->pattern_owner, "voice-listening"));
}

/*
 * The ring's one layer order, highest first:
 *
 *   voice turn  >  ringing timer  >  HA light, set_ring and the volume meter
 *   >  timer countdown  >  music visualiser  >  ambient glance  >  idle ring
 *
 * Do not disturb sits outside the order: it caps whatever is drawn at the
 * quiet brightness, and its ring setting only changes the idle base.  So a
 * countdown still shows, dimmed, when do not disturb has the ring off.
 *
 * Which layer the timer takes: 2 ringing, 1 countdown, 0 none.
 */
static int timer_layer(const struct daemon_context *ctx)
{
    if (!ctx->timer_active || ctx->test_active ||
        ctx->startup_animation_active)
        return 0;
    if (ctx->timer_ringing)
        return pattern_is_voice(ctx) ? 0 : 2;
    return ctx->pattern_active || ctx->meter_active ? 0 : 1;
}

static void apply_timer(struct daemon_context *ctx, double now)
{
    struct pixel pixels[RING_PIXELS];
    double left, fraction, wave = 1.0;
    size_t i;

    if (ctx->timer_ringing) {
        double phase = (now - ctx->timer_ring_started) * 1.25;

        phase -= (double)(long)phase;
        wave = 0.25 + 0.75 * (0.5 + 0.5 * sine_approx(phase * 6.28318530717958647692));
        for (i = 0; i < RING_PIXELS; i++) {
            pixels[i].r = (unsigned int)(TIMER_R * wave);
            pixels[i].g = (unsigned int)(TIMER_G * wave);
            pixels[i].b = (unsigned int)(TIMER_B * wave);
        }
        output_pixels(ctx, pixels, TIMER_RING_BRIGHTNESS);
        return;
    }
    left = ctx->timer_paused ? ctx->timer_paused_left : ctx->timer_end - now;
    if (left < 0.0)
        left = 0.0;
    fraction = ctx->timer_total > 0.0 ? left / ctx->timer_total : 0.0;
    if (fraction > 1.0)
        fraction = 1.0;
    if (!ctx->timer_paused && left < TIMER_FINAL_SECONDS) {
        double phase = now * 1.0;

        phase -= (double)(long)phase;
        wave = 0.45 + 0.55 * (0.5 + 0.5 * sine_approx(phase * 6.28318530717958647692));
    }
    {
        /* Lit pixels run from pixel 0 around the ring; the last one fades out as
           its share of the time runs down, so the arc never jumps. A timer
           with any time left keeps at least a sliver of its first pixel. */
        double lit = fraction * RING_PIXELS;
        unsigned int whole = (unsigned int)lit;
        unsigned int partial = (unsigned int)((lit - whole) * 100.0);

        if (left > 0.0 && whole == 0 && partial < 15U)
            partial = 15U;
        for (i = 0; i < RING_PIXELS; i++) {
            unsigned int level = i < whole ? 100U
                               : i == whole ? (partial > TIMER_TRACK_PERCENT ? partial : TIMER_TRACK_PERCENT)
                               : TIMER_TRACK_PERCENT;
            /* A paused timer shows its arc steady at half strength. */
            double scale = level / 100.0 * wave * (ctx->timer_paused ? 0.5 : 1.0);

            pixels[i].r = (unsigned int)(TIMER_R * scale);
            pixels[i].g = (unsigned int)(TIMER_G * scale);
            pixels[i].b = (unsigned int)(TIMER_B * scale);
        }
    }
    output_pixels(ctx, pixels, TIMER_BRIGHTNESS);
}

/*
 * Smooth sleep pulse (#364).  The IS31FL3236 has 8-bit PWM and the output is
 * gamma 2, so at sleep brightness the whole breath spans almost no PWM codes:
 * at the default 8% the red channel only ever drives 1 or 2, and the ring
 * visibly jumps between the two.  Rounding the brightness more finely cannot
 * help; the hardware has no finer step.
 *
 * Instead the target is followed in continuous PWM units along the same
 * gamma-2 curve and handed to output_quantize(), which draws the ring at the
 * finest current that fits (a quarter code per step at Imax/4) and dithers
 * between neighbouring levels over time while the breath moves.  The trough
 * and crest use exactly the codes the stepped pulse used, so the brightness
 * cap, the never-black trough and the peak are unchanged.
 */

/* Old integer path, kept for the endpoints: percent -> logical -> gamma. */
static unsigned int sleep_pulse_code(unsigned int channel, unsigned int percent)
{
    return led_output_gamma((channel * percent + 50U) / 100U);
}

/* The breath's level for one channel, in TARGET_UNITS per code. */
static unsigned int sleep_pulse_target(unsigned int channel,
                                       unsigned int brightness, double wave)
{
    const double floor_wave = (double)SLEEP_PULSE_FLOOR_PERCENT / 100.0;
    unsigned int lo_code = sleep_pulse_code(
        channel, (unsigned int)((double)brightness * floor_wave + 0.5));
    unsigned int hi_code = sleep_pulse_code(channel, brightness);
    double shape = (wave * wave - floor_wave * floor_wave) /
                   (1.0 - floor_wave * floor_wave);

    if (shape < 0.0)
        shape = 0.0;
    if (shape > 1.0)
        shape = 1.0;
    return (unsigned int)(((double)lo_code +
                           (double)(hi_code - lo_code) * shape) *
                          (double)TARGET_UNITS + 0.5);
}

static void sleep_pulse_render(struct daemon_context *ctx,
                               const struct colour *c, double wave)
{
    struct colour capped = night_capped(ctx, *c);
    unsigned int target[3];
    struct led_rgb frame[RING_PIXELS];
    int exact = 1;
    size_t i;

    /* Already in PWM units below, so the room light scales it here. */
    capped.brightness = (int)((double)capped.brightness *
                              room_light_factor(ctx) + 0.5);
    target[0] = sleep_pulse_target(capped.r, capped.brightness, wave);
    target[1] = sleep_pulse_target(capped.g, capped.brightness, wave);
    target[2] = sleep_pulse_target(capped.b, capped.brightness, wave);
    for (i = 0; i < RING_PIXELS; i++)
        frame[i] = (struct led_rgb){
            (target[0] + TARGET_UNITS / 2U) / TARGET_UNITS,
            (target[1] + TARGET_UNITS / 2U) / TARGET_UNITS,
            (target[2] + TARGET_UNITS / 2U) / TARGET_UNITS};
    /* Already in PWM units: linear transfer at full brightness, so only the
       calibration gain and frame budget apply on top. */
    output_render_transfer(ctx, frame, 100U, LE_OUTPUT_TRANSFER_LINEAR);
    /* When those left the frame alone (the default calibration, a sleep
       light far under the budget), follow the precise breath instead.
       Otherwise keep the adjusted whole codes rather than bypass them. */
    for (i = 0; i < RING_PIXELS && exact; i++)
        exact = ctx->rendered_pixels[i].r == frame[i].r &&
                ctx->rendered_pixels[i].g == frame[i].g &&
                ctx->rendered_pixels[i].b == frame[i].b;
    if (exact)
        for (i = 0; i < RING_PIXELS; i++) {
            ctx->out_target[i][0] = target[0];
            ctx->out_target[i][1] = target[1];
            ctx->out_target[i][2] = target[2];
        }
    output_quantize(ctx, monotonic_seconds());
    (void)output_flush(ctx, monotonic_seconds(), 0);
}

/* Sleep light (#101): a low-priority persistent owner.  The pulse phase is
   absolute from activation, so pre-emption and resume are continuous rather
   than restarting the waveform. */
static void apply_glow(struct daemon_context *ctx, double now, int pulse,
                       unsigned int brightness, unsigned int period_ms,
                       double started)
{
    struct colour c = {255U, 40U, 0U, brightness};

    if (pulse && period_ms > 0U) {
        double period = period_ms / 1000.0;
        double phase = (now - started) / period;
        double wave;

        phase -= (double)(long long)phase;
        if (phase < 0.0)
            phase += 1.0;
        wave = (double)SLEEP_PULSE_FLOOR_PERCENT / 100.0 +
               (1.0 - (double)SLEEP_PULSE_FLOOR_PERCENT / 100.0) *
               (0.5 + 0.5 * sine_approx(phase * 6.28318530717958647692));
        sleep_pulse_render(ctx, &c, wave);
        return;
    }
    hardware_apply(ctx, &c);
}

static void apply_sleep_light(struct daemon_context *ctx, double now)
{
    unsigned int brightness = ctx->state.sleep_brightness;

    if (brightness > SLEEP_BRIGHTNESS_MAX)
        brightness = SLEEP_BRIGHTNESS_MAX;
    apply_glow(ctx, now, ctx->state.sleep_mode == SLEEP_MODE_PULSE, brightness,
               ctx->state.sleep_period_ms, ctx->sleep_started);
}

/* The resting ring is a night light while do not disturb is on and the
   owner chose it (and no manual sleep light or sunrise outranks it). */
static int dnd_night_light(const struct daemon_context *ctx)
{
    return ctx->dnd_active && ctx->dnd.ring == LE_DND_RING_NIGHT_LIGHT &&
           !ctx->sleep_active && !ctx->sunrise_active;
}

/* The resting ring animates by itself: a pulsing sleep or night light. */
static int base_pulsing(const struct daemon_context *ctx)
{
    if (ctx->sunrise_active)
        return 0;
    if (ctx->sleep_active)
        return ctx->state.sleep_mode == SLEEP_MODE_PULSE;
    if (dnd_night_light(ctx))
        return ctx->dnd.pulse;
    return ambient_breathing(ctx);
}

static void sleep_tick(struct daemon_context *ctx, double now)
{
    /* A timed sleep light that expired while persist_state() failed still owes
     * the OFF state to disk: the in-memory light is off but the file would
     * restore it on the next boot.  Retry on a bounded cadence until the write
     * lands, logging once per failure streak. */
    if (ctx->sleep_persist_pending && now >= ctx->sleep_persist_next) {
        if (persist_state(&ctx->state) == 0) {
            ctx->sleep_persist_pending = 0;
            ctx->sleep_persist_logged = 0;
        } else {
            ctx->sleep_persist_next = now + SLEEP_PERSIST_RETRY_S;
        }
    }
    if (!ctx->sleep_active)
        return;
    if (ctx->sleep_expires > 0.0 && now >= ctx->sleep_expires) {
        ctx->sleep_active = 0;
        ctx->sleep_expires = 0.0;
        ctx->state.sleep_mode = SLEEP_MODE_OFF;
        if (persist_state(&ctx->state) != 0) {
            ctx->sleep_persist_pending = 1;
            ctx->sleep_persist_next = now + SLEEP_PERSIST_RETRY_S;
            if (!ctx->sleep_persist_logged) {
                ctx->sleep_persist_logged = 1;
                le_log_warn("ledd: sleep-light expiry not yet persisted; retrying");
            }
        } else {
            ctx->sleep_persist_pending = 0;
            ctx->sleep_persist_logged = 0;
        }
        apply_base_layer(ctx, now);
    }
}

/*
 * The single idle/sleep base renderer (#110, #101).  Every reset path funnels
 * here, so there is one definition of "resting".  The dim green front
 * indicator is the default; the sleep light, when active, is the base owner;
 * night mode caps whichever base is selected rather than replacing it.
 */
static unsigned int sunrise_mix(unsigned int from, unsigned int to, double p)
{
    double v = (double)from + ((double)to - (double)from) * p;

    return v <= 0.0 ? 0U : v >= 255.0 ? 255U : (unsigned int)(v + 0.5);
}

static double sunrise_progress(const struct daemon_context *ctx, double now)
{
    double p = (now - ctx->sunrise_started) / ctx->sunrise_seconds;

    return p <= 0.0 ? 0.0 : p >= 1.0 ? 1.0 : p;
}

/* Dark red to the named warm white, brightness rising to a restrained peak.
   Drawn through hardware_apply(), so the night cap, calibration, transfer and
   IS31 current scaling are the same ones the sleep light and dimming use. */
static void apply_sunrise_light(struct daemon_context *ctx, double now)
{
    struct led_rgb warm = {255U, 200U, 150U};
    struct colour c;
    double p = sunrise_progress(ctx, now);

    (void)led_output_accent(LE_ACCENT_WARM_WHITE, &warm);
    c.r = sunrise_mix(SUNRISE_START_R, warm.r, p);
    c.g = sunrise_mix(0U, warm.g, p);
    c.b = sunrise_mix(0U, warm.b, p);
    c.brightness = SUNRISE_BRIGHTNESS_START +
                   (unsigned int)((SUNRISE_BRIGHTNESS_PEAK -
                                   SUNRISE_BRIGHTNESS_START) * p + 0.5);
    hardware_apply(ctx, &c);
}

static unsigned int ambient_count(const struct daemon_context *ctx)
{
    unsigned int i, n = 0;

    for (i = 0; i < AMBIENT_SLOTS; i++)
        n += ctx->ambient[i].id[0] != '\0';
    return n;
}

/* Shown only when nothing in the resting ring outranks it. */
static int ambient_visible(const struct daemon_context *ctx)
{
    return ambient_count(ctx) && !ctx->sunrise_active && !ctx->sleep_active &&
           !ctx->dnd_active;
}

static int ambient_breathing(const struct daemon_context *ctx)
{
    unsigned int i;

    if (!ambient_visible(ctx))
        return 0;
    for (i = 0; i < AMBIENT_SLOTS; i++)
        if (ctx->ambient[i].id[0] && ctx->ambient[i].breathe)
            return 1;
    return 0;
}

/* Each set slot gets an equal arc, in the order they were set, starting at
   the front pixel and running round the ring. Slots are drawn relative to
   the brightest one, which sets the frame brightness, so a dim glance next
   to a bright one stays dim. */
static void apply_ambient(struct daemon_context *ctx, double now)
{
    struct pixel pixels[RING_PIXELS];
    unsigned int order[AMBIENT_SLOTS];
    unsigned int n = 0, i, top = 1U;
    double wave = 1.0;

    for (i = 0; i < AMBIENT_SLOTS; i++)
        if (ctx->ambient[i].id[0]) {
            order[n++] = i;
            if (ctx->ambient[i].brightness > top)
                top = ctx->ambient[i].brightness;
        }
    {
        double phase = (now - ctx->ambient_started) / AMBIENT_BREATHE_PERIOD_S;

        phase -= (double)(long long)phase;
        if (phase < 0.0)
            phase += 1.0;
        wave = AMBIENT_BREATHE_FLOOR + (1.0 - AMBIENT_BREATHE_FLOOR) *
               (0.5 - 0.5 * sine_approx(phase * 6.28318530717958647692 +
                                        1.57079632679489661923));
    }
    for (i = 0; i < RING_PIXELS; i++) {
        unsigned int pixel = (IDLE_INDICATOR_PIXEL_A + i) % RING_PIXELS;
        unsigned int slot = n ? order[(i * n) / RING_PIXELS] : 0U;
        double scale = (double)ctx->ambient[slot].brightness / (double)top;

        if (ctx->ambient[slot].breathe)
            scale *= wave;
        pixels[pixel] = n ? (struct pixel){
            (unsigned int)(ctx->ambient[slot].colour.r * scale + 0.5),
            (unsigned int)(ctx->ambient[slot].colour.g * scale + 0.5),
            (unsigned int)(ctx->ambient[slot].colour.b * scale + 0.5)}
            : (struct pixel){0, 0, 0};
    }
    output_pixels(ctx, pixels, top);
}

/* Drops glances whose time is up. Returns 1 when one was dropped. */
static int ambient_expire(struct daemon_context *ctx, double now)
{
    unsigned int i;
    int dropped = 0;

    for (i = 0; i < AMBIENT_SLOTS; i++)
        if (ctx->ambient[i].id[0] && ctx->ambient[i].expires > 0.0 &&
            now >= ctx->ambient[i].expires) {
            ctx->ambient[i].id[0] = '\0';
            dropped = 1;
        }
    return dropped;
}

/* Milliseconds until the next glance expires, or -1. */
static int ambient_timeout(const struct daemon_context *ctx, double now)
{
    double soonest = 0.0, remaining;
    unsigned int i;

    for (i = 0; i < AMBIENT_SLOTS; i++)
        if (ctx->ambient[i].id[0] && ctx->ambient[i].expires > 0.0 &&
            (soonest <= 0.0 || ctx->ambient[i].expires < soonest))
            soonest = ctx->ambient[i].expires;
    if (soonest <= 0.0)
        return -1;
    remaining = (soonest - now) * 1000.0;
    return remaining <= 1.0 ? 1 : remaining >= 2147483647.0 ? 2147483647 :
           (int)remaining;
}

static int ambient_id_valid(const char *id)
{
    size_t i, n = strlen(id);

    if (!n || n >= AMBIENT_ID_MAX)
        return 0;
    for (i = 0; i < n; i++)
        if (!((id[i] >= 'a' && id[i] <= 'z') || (id[i] >= '0' && id[i] <= '9') ||
              id[i] == '_' || id[i] == '-'))
            return 0;
    return 1;
}

/* {"ambient":[{"id":..,"r":..,"g":..,"b":..,"brightness":..,"effect":..,
   "remaining_ms":..}],"ambient_visible":bool} for status and replies. */
static int ambient_json(const struct daemon_context *ctx, double now,
                        char *out, size_t size)
{
    size_t used = 0;
    unsigned int i;
    int n, first = 1;

    n = snprintf(out, size, "\"ambient\":[");
    if (n < 0 || (size_t)n >= size)
        return -1;
    used = (size_t)n;
    for (i = 0; i < AMBIENT_SLOTS; i++) {
        double left;

        if (!ctx->ambient[i].id[0])
            continue;
        left = ctx->ambient[i].expires > 0.0
            ? (ctx->ambient[i].expires - now) * 1000.0 : 0.0;
        n = snprintf(out + used, size - used,
                     "%s{\"id\":\"%s\",\"r\":%u,\"g\":%u,\"b\":%u,"
                     "\"brightness\":%u,\"effect\":\"%s\",\"remaining_ms\":%u}",
                     first ? "" : ",", ctx->ambient[i].id,
                     ctx->ambient[i].colour.r, ctx->ambient[i].colour.g,
                     ctx->ambient[i].colour.b, ctx->ambient[i].brightness,
                     ctx->ambient[i].breathe ? "breathe" : "solid",
                     left > 0.0 ? (unsigned int)left : 0U);
        if (n < 0 || (size_t)n >= size - used)
            return -1;
        used += (size_t)n;
        first = 0;
    }
    n = snprintf(out + used, size - used, "],\"ambient_visible\":%s",
                 ambient_visible(ctx) ? "true" : "false");
    if (n < 0 || (size_t)n >= size - used)
        return -1;
    return (int)(used + (size_t)n);
}

static void apply_base_state(struct daemon_context *ctx, double now)
{
    struct pixel pixels[RING_PIXELS];
    size_t i;

    /* Sunrise is a wake signal, so it outranks the idle and sleep bases. */
    if (ctx->sunrise_active) {
        apply_sunrise_light(ctx, now);
        return;
    }
    if (ctx->sleep_active) {
        apply_sleep_light(ctx, now);
        return;
    }
    if (ctx->dnd_active) {
        /* Do not disturb: a night light, the indicator dot, or dark. */
        if (dnd_night_light(ctx)) {
            apply_glow(ctx, now, ctx->dnd.pulse, quiet_cap(ctx),
                       DND_NIGHT_LIGHT_PERIOD_MS, ctx->dnd_light_started);
            return;
        }
        if (ctx->dnd.indicator || ctx->dnd.ring == LE_DND_RING_OFF) {
            /* One pure red front LED, the counterpart of the green idle
               indicator: mixed colours wash out at these levels. */
            for (i = 0; i < RING_PIXELS; i++)
                pixels[i] = (struct pixel){0, 0, 0};
            if (ctx->dnd.indicator)
                pixels[IDLE_INDICATOR_PIXEL_A] = (struct pixel){255U, 0U, 0U};
            output_pixels(ctx, pixels,
                          ctx->dnd.indicator ? IDLE_INDICATOR_BRIGHTNESS : 0U);
            return;
        }
    }
    if (ambient_visible(ctx)) {
        /* Ambient glances outrank the plain resting ring and its idle
           auto-off: Home Assistant asked for them to be seen. */
        apply_ambient(ctx, now);
        return;
    }
    if (ctx->idle_base_asleep) {
        /* Idle auto-off (#323) darkens only this resting base; anything drawn
           above it (mute, setup, errors, voice, playback) is unaffected. */
        for (i = 0; i < RING_PIXELS; i++)
            pixels[i] = (struct pixel){0, 0, 0};
        output_pixels(ctx, pixels, 0U);
        return;
    }
    if (ctx->state.idle_mode == IDLE_MODE_ALWAYS) {
        hardware_apply(ctx, &ctx->state.current);
        return;
    }
    for (i = 0; i < RING_PIXELS; i++)
        pixels[i] = (struct pixel){0, 0, 0};
    if (ctx->state.idle_mode == IDLE_MODE_INDICATOR) {
        pixels[IDLE_INDICATOR_PIXEL_A] =
            (struct pixel){0U, IDLE_INDICATOR_GREEN, 0U};
        pixels[IDLE_INDICATOR_PIXEL_B] =
            (struct pixel){0U, IDLE_INDICATOR_GREEN, 0U};
        output_pixels(ctx, pixels, IDLE_INDICATOR_BRIGHTNESS);
        return;
    }
    /* IDLE_MODE_OFF: an explicitly dark resting ring. */
    output_pixels(ctx, pixels, 0U);
}

/*
 * Idle auto-off (UI #323).  Any request other than a status read is activity:
 * a button, the wake word, playback frames, a meter, an announcement or the
 * owner changing a setting.  Activity restarts the countdown and wakes a
 * sleeping base.  When the countdown expires the base idle ring goes dark; the
 * sleep light suspends the countdown, and idle "off" has nothing to darken.
 */
static int base_layer_visible(const struct daemon_context *ctx)
{
    return !ctx->visualizer_active && !ctx->animation_active &&
           !ctx->pattern_active && !ctx->test_active && !ctx->meter_active &&
           !ctx->startup_animation_active && !ctx->timer_active;
}

static double idle_auto_off_deadline(const struct daemon_context *ctx)
{
    if (ctx->state.idle_auto_off_minutes <= 0 || ctx->idle_base_asleep ||
        ctx->sleep_active || ctx->state.idle_mode == IDLE_MODE_OFF)
        return -1.0;
    return ctx->idle_last_activity +
           (double)ctx->state.idle_auto_off_minutes * 60.0;
}

static void idle_note_activity(struct daemon_context *ctx, double now)
{
    ctx->idle_last_activity = now;
    if (!ctx->idle_base_asleep)
        return;
    ctx->idle_base_asleep = 0;
    if (base_layer_visible(ctx))
        apply_base_state(ctx, now);
}

static void idle_auto_off_tick(struct daemon_context *ctx, double now)
{
    double deadline = idle_auto_off_deadline(ctx);

    if (deadline < 0.0 || now < deadline)
        return;
    ctx->idle_base_asleep = 1;
    if (base_layer_visible(ctx))
        apply_base_state(ctx, now);
}

/* Milliseconds until the auto-off deadline, or -1 when none is pending. */
static int idle_auto_off_timeout(const struct daemon_context *ctx, double now)
{
    double deadline = idle_auto_off_deadline(ctx), remaining;

    if (deadline < 0.0)
        return -1;
    remaining = (deadline - now) * 1000.0;
    return remaining <= 1.0 ? 1 : remaining >= 2147483647.0 ? 2147483647 :
           (int)remaining;
}

static void apply_base_layer(struct daemon_context *ctx, double now)
{
    expire_visualizer(ctx, now);
    sleep_tick(ctx, now);
    if (timer_layer(ctx))
        apply_timer(ctx, now);
    else if (ctx->visualizer_active)
        apply_visualizer(ctx, now);
    else if (ctx->animation_active)
        apply_animated(ctx, now);
    else
        apply_base_state(ctx, now);
}

/* Sunrise timing: draw the ramp while the base is showing, hold once it has
   settled, and end the fade after the safety cap whatever timerd says. */
static void sunrise_tick(struct daemon_context *ctx, double now)
{
    if (!ctx->sunrise_active)
        return;
    if (now >= ctx->sunrise_started + ctx->sunrise_seconds +
                   SUNRISE_HOLD_MAX_SECONDS) {
        ctx->sunrise_active = 0;
        ctx->sunrise_settled = 0;
        apply_base_layer(ctx, now);
        return;
    }
    if (ctx->sunrise_settled || !base_layer_visible(ctx))
        return;
    apply_base_state(ctx, now);
    if (now >= ctx->sunrise_started + ctx->sunrise_seconds)
        ctx->sunrise_settled = 1;
}

/* Milliseconds until sunrise needs a frame or expires, or -1 when inactive. */
static int sunrise_timeout(const struct daemon_context *ctx, double now)
{
    double remaining;

    if (!ctx->sunrise_active)
        return -1;
    if (!ctx->sunrise_settled && base_layer_visible(ctx))
        return FRAME_MS;
    remaining = (ctx->sunrise_started + ctx->sunrise_seconds +
                 SUNRISE_HOLD_MAX_SECONDS - now) * 1000.0;
    return remaining <= 1.0 ? 1 : remaining >= 2147483647.0 ? 2147483647 :
           (int)remaining;
}

static void apply_current(struct daemon_context *ctx)
{
    apply_base_layer(ctx, monotonic_seconds());
}

static const char *pattern_name(int kind)
{
    return kind == PATTERN_PULSE ? "pulse" :
           kind == PATTERN_FLASH ? "flash" :
           kind == PATTERN_SOLID ? "solid" :
           kind == PATTERN_SPEECH ? "speech" : "none";
}

static void copy_pattern_owner(char *destination, const char *source)
{
    size_t i;

    destination[0] = '\0';
    if (!source)
        return;
    for (i = 0; source[i] && i < 31; i++) {
        unsigned char c = (unsigned char)source[i];
        if (!isalnum(c) && c != '_' && c != '-')
            return;
        destination[i] = (char)c;
        destination[i + 1] = '\0';
    }
}

static void stop_pattern(struct daemon_context *ctx, const char *owner,
                         double now)
{
    /* The aim belongs to one turn: it ends with its owner's pattern. */
    if (!owner || !owner[0] || !strcmp(owner, ctx->aim_owner)) {
        ctx->aim_active = 0;
        ctx->aim_weight = 0.0;
    }
    if (!owner || !owner[0] || !strcmp(owner, "mute"))
        ctx->mute_pattern_active = 0;
    if (!ctx->pattern_active)
        return;
    if (owner && owner[0]) {
        if (strcmp(ctx->pattern_owner, owner)) {
            if (!strcmp(ctx->pattern_previous_owner, owner)) {
                ctx->pattern_previous_kind = PATTERN_NONE;
                ctx->pattern_previous_owner[0] = '\0';
            }
            return;
        }
        if (ctx->pattern_previous_kind != PATTERN_NONE) {
            ctx->pattern_kind = ctx->pattern_previous_kind;
            ctx->pattern_colour = ctx->pattern_previous_colour;
            ctx->pattern_repeats = ctx->pattern_previous_repeats;
            copy_pattern_owner(ctx->pattern_owner,
                               ctx->pattern_previous_owner);
            ctx->pattern_previous_kind = PATTERN_NONE;
            ctx->pattern_previous_owner[0] = '\0';
            ctx->pattern_started = now;
            return;
        }
    }
    if (owner && owner[0] && ctx->mute_pattern_active) {
        ctx->pattern_kind = PATTERN_SOLID;
        ctx->pattern_colour = ctx->mute_pattern_colour;
        ctx->pattern_repeats = 0;
        copy_pattern_owner(ctx->pattern_owner, "mute");
        ctx->pattern_started = now;
        return;
    }
    ctx->pattern_active = 0;
    ctx->pattern_kind = PATTERN_NONE;
    ctx->pattern_previous_kind = PATTERN_NONE;
    ctx->pattern_owner[0] = '\0';
    ctx->pattern_previous_owner[0] = '\0';
    ctx->state.current = ctx->pattern_saved;
    ctx->animation_active = ctx->pattern_saved_animation;
    if (ctx->animation_active)
        ctx->animation_started = monotonic_seconds();
    apply_base_layer(ctx, now);
}

static void start_pattern(struct daemon_context *ctx, int kind,
                          const struct colour *colour, unsigned int repeats,
                          const char *owner, double now)
{
    /* Mute is a persistent underlay, not another transient stack entry.
       Heartbeats update it without interrupting an action or pairing cue. */
    if (owner && !strcmp(owner, "mute")) {
        ctx->mute_pattern_active = 1;
        ctx->mute_pattern_colour = *colour;
        if (ctx->pattern_active && strcmp(ctx->pattern_owner, "mute")) {
            if (!strcmp(ctx->pattern_previous_owner, "mute"))
                ctx->pattern_previous_colour = *colour;
            return;
        }
    }
    if (ctx->pattern_active) {
        if (!owner || !owner[0] || strcmp(ctx->pattern_owner, owner)) {
            ctx->pattern_previous_kind = ctx->pattern_kind;
            ctx->pattern_previous_colour = ctx->pattern_colour;
            ctx->pattern_previous_repeats = ctx->pattern_repeats;
            copy_pattern_owner(ctx->pattern_previous_owner, ctx->pattern_owner);
        }
    } else {
        ctx->pattern_saved = ctx->state.current;
        ctx->pattern_saved_animation = ctx->animation_active;
        ctx->pattern_previous_kind = PATTERN_NONE;
        ctx->pattern_previous_owner[0] = '\0';
    }
    ctx->pattern_active = 1;
    ctx->pattern_kind = kind;
    ctx->pattern_colour = *colour;
    ctx->pattern_repeats = repeats;
    copy_pattern_owner(ctx->pattern_owner, owner);
    ctx->pattern_started = now;
    ctx->animation_active = 0;
    /* A higher-priority owner takes the ring: abort any music transition
       immediately rather than letting it replay later. */
    if (ctx->music_active)
        le_music_director_interrupt(&ctx->music_director);
}

/* The do-not-disturb ring is a steady pattern owned by "dnd" that the web API
 * starts once when the switch turns on (#492). A manual colour or brightness
 * change clears every pattern, so remember a held "dnd" pattern (running or
 * stacked under another owner) and put it back after the change. */
static int dnd_pattern_held(const struct daemon_context *ctx, struct colour *colour)
{
    if (ctx->pattern_active && !strcmp(ctx->pattern_owner, "dnd") &&
        ctx->pattern_kind == PATTERN_SOLID) {
        *colour = ctx->pattern_colour;
        return 1;
    }
    if (ctx->pattern_active && !strcmp(ctx->pattern_previous_owner, "dnd") &&
        ctx->pattern_previous_kind == PATTERN_SOLID) {
        *colour = ctx->pattern_previous_colour;
        return 1;
    }
    return 0;
}

static void update_pattern(struct daemon_context *ctx, double now);

/* Brightness fraction of the pulse pattern `elapsed` seconds after its start. */
static double pattern_pulse_wave(double elapsed)
{
    double phase = elapsed * 0.6666666667;

    if (phase < 0.0) phase = 0.0;
    phase -= (double)(unsigned long)phase;
    return 0.20 + 0.80 * (0.5 + 0.5 * sine_approx(phase * 6.28318530717958647692));
}

/*
 * Take the ring for a spoken reply.  The fade-in starts from what the owner
 * was already showing, so a thinking pulse hands over without a jump.  A
 * second start from the same owner (the next part of a reply) keeps the
 * running envelope.
 */
static void start_speech_pattern(struct daemon_context *ctx,
                                 const struct colour *colour,
                                 const char *owner, double now)
{
    double from = SPEECH_FLOOR;

    if (ctx->pattern_active && owner && owner[0] &&
        !strcmp(ctx->pattern_owner, owner)) {
        if (ctx->pattern_kind == PATTERN_SPEECH) {
            ctx->pattern_colour = *colour;
            return;
        }
        if (ctx->pattern_kind == PATTERN_PULSE)
            from = pattern_pulse_wave(now - ctx->pattern_started);
        else if (ctx->pattern_kind == PATTERN_SOLID)
            from = 1.0;
    }
    start_pattern(ctx, PATTERN_SPEECH, colour, 0, owner, now);
    ctx->speech_from = from;
    ctx->speech_target = 0.0;
    ctx->speech_env = 0.0;
    ctx->speech_level_at = now;
    ctx->speech_rendered_at = now;
}

/* A ring position in pixels, wrapped into [0, 12). */
static double ring_wrap(double p)
{
    while (p < 0.0) p += (double)RING_PIXELS;
    while (p >= (double)RING_PIXELS) p -= (double)RING_PIXELS;
    return p;
}

/* Shortest signed step from one ring position to another, -6..6 pixels. */
static double ring_delta(double from, double to)
{
    double d = ring_wrap(to - from);
    return d > (double)RING_PIXELS / 2.0 ? d - (double)RING_PIXELS : d;
}

static double ring_distance(double a, double b)
{
    double d = ring_delta(a, b);
    return d < 0.0 ? -d : d;
}

/* Where a direction in degrees (0 front, clockwise from above) sits on the ring. */
static double aim_position_px(unsigned int deg)
{
    double step = (double)deg / RING_PIXEL_STEP_DEG;
    return ring_wrap(RING_FRONT_PIXEL + (RING_INDEX_CLOCKWISE ? step : -step));
}

/*
 * Advance the aim to `now` and return how much of it to show (0..1): it
 * applies only to the pattern of the owner that set it, and only while the
 * setting is on.  The shown position glides along the shorter way round.
 */
static double aim_advance(struct daemon_context *ctx, double now)
{
    double dt = now - ctx->aim_rendered_at;
    int on = ctx->state.ring_aim && ctx->aim_active && ctx->pattern_active &&
             !strcmp(ctx->aim_owner, ctx->pattern_owner);

    if (dt < 0.0) dt = 0.0;
    if (dt > 0.2) dt = 0.2;
    ctx->aim_rendered_at = now;
    ctx->aim_shown_px = ring_wrap(ctx->aim_shown_px +
        ring_delta(ctx->aim_shown_px, ctx->aim_target_px) * dt / (AIM_GLIDE_S + dt));
    ctx->aim_weight += ((on ? 1.0 : 0.0) - ctx->aim_weight) * dt / (AIM_FADE_S + dt);
    if (!on && ctx->aim_weight < 0.001)
        ctx->aim_weight = 0.0;
    return ctx->aim_weight;
}

/* 1 at the aim, easing to 0 AIM_WIDTH_PX pixels away. */
static double aim_lobe(const struct daemon_context *ctx, size_t i)
{
    double x = 1.0 - ring_distance(ctx->aim_shown_px, (double)i) / AIM_WIDTH_PX;

    if (x <= 0.0)
        return 0.0;
    return x * x * (3.0 - 2.0 * x);
}

/* A uniform level reshaped towards the aim: base..1 of `level`, faded by w. */
static double aim_shape(const struct daemon_context *ctx, size_t i,
                        double level, double base, double w)
{
    return level * ((1.0 - w) + w * (base + (1.0 - base) * aim_lobe(ctx, i)));
}

/* One colour, a brightness fraction per pixel.  The colour's own brightness
   and the night cap bound the frame exactly as for a solid ring. */
static void commit_fractions(struct daemon_context *ctx, const struct colour *c,
                             const double f[RING_PIXELS])
{
    struct colour capped = night_capped(ctx, *c);
    struct led_rgb logical[RING_PIXELS];
    size_t i;

    for (i = 0; i < RING_PIXELS; i++) {
        double v = f[i] < 0.0 ? 0.0 : f[i] > 1.0 ? 1.0 : f[i];
        logical[i] = (struct led_rgb){
            (unsigned int)((double)capped.r * v + 0.5),
            (unsigned int)((double)capped.g * v + 0.5),
            (unsigned int)((double)capped.b * v + 0.5)};
    }
    output_commit_level(ctx, logical, (double)capped.brightness);
}

/* Brightness fraction of pixel i for the shaped looks at envelope `env`.
   w is how far the look is turned towards the aim. */
static double speech_pixel(const struct daemon_context *ctx, int style,
                           size_t i, double env, double elapsed, double w)
{
    double distance, lobe, head;

    if (style == SPEECH_STYLE_BLOOM) {
        /* Centred on the front (pixel 10.5), or on the talker when aimed. */
        double half = 1.2 + 4.3 * env, edge;
        double centre = ring_wrap(RING_FRONT_PIXEL +
            w * ring_delta(RING_FRONT_PIXEL, ctx->aim_shown_px));
        distance = ring_distance(centre, (double)i);
        edge = half - distance + 0.5;
        if (edge < 0.0) edge = 0.0;
        if (edge > 1.0) edge = 1.0;
        return (0.30 + 0.70 * env) * edge;
    }
    /* Drift: the head circles the ring, or sways about the talker. */
    if (elapsed < 0.0)
        elapsed = 0.0;
    head = elapsed / SPEECH_DRIFT_TURN_S;
    head = (head - (double)(unsigned long)head) * (double)RING_PIXELS;
    if (w > 0.0) {
        double phase = elapsed / AIM_DRIFT_SWAY_S;
        double sway = ctx->aim_shown_px + AIM_DRIFT_SWAY_PX *
            sine_approx((phase - (double)(unsigned long)phase) * 6.28318530717958647692);
        head = ring_wrap(head + w * ring_delta(head, sway));
    }
    distance = ring_distance(head, (double)i);
    lobe = 1.0 - distance / 3.2;
    if (lobe < 0.0)
        lobe = 0.0;
    return 0.14 + 0.20 * env + (0.18 + 0.62 * env) * lobe * lobe;
}

/* Bloom and Drift. */
static void apply_speech_shape(struct daemon_context *ctx,
                               const struct colour *c, double elapsed, double w)
{
    double f[RING_PIXELS], blend = 1.0;
    size_t i;

    if (elapsed >= 0.0 && elapsed < SPEECH_BLEND_S)
        blend = elapsed / SPEECH_BLEND_S;
    for (i = 0; i < RING_PIXELS; i++) {
        double v = speech_pixel(ctx, ctx->state.speech_style, i,
                                ctx->speech_env, elapsed, w);
        f[i] = ctx->speech_from + (v - ctx->speech_from) * blend;
    }
    commit_fractions(ctx, c, f);
}

#define FOLLOW_POLL_ON_S 0.08
#define FOLLOW_POLL_OFF_S 2.0
/* A beam this far above the average beam, and above its own noise floor,
   is someone talking from that side rather than the room's hum. */
#define FOLLOW_CONTRAST_DB 3.0
#define FOLLOW_SNR_DB 6.0
#define FOLLOW_HANG_S 0.4
#define FOLLOW_ATTACK_S 0.08
#define FOLLOW_RELEASE_S 0.35
#define FOLLOW_GLIDE_S 0.15
#define FOLLOW_LEVEL 0.6

/* One request to micd; the reply line in reply, or -1.  Bounded to ~40 ms. */
static int follow_ask_micd(const char *path, char *reply, size_t size)
{
    static const char request[] = "{\"v\":1,\"id\":1,\"cmd\":\"beams\"}\n";
    struct sockaddr_un address;
    size_t used = 0;
    int fd, flags;

    if (!path[0] || strlen(path) >= sizeof(address.sun_path))
        return -1;
    fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0)
        return -1;
    memset(&address, 0, sizeof(address));
    address.sun_family = AF_UNIX;
    strcpy(address.sun_path, path);
    flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0 ||
        connect(fd, (struct sockaddr *)&address, sizeof(address)) < 0 ||
        write(fd, request, sizeof(request) - 1) != (ssize_t)(sizeof(request) - 1)) {
        close(fd);
        return -1;
    }
    while (used + 1 < size) {
        struct pollfd pfd = {fd, POLLIN, 0};
        ssize_t n;

        if (poll(&pfd, 1, 40) <= 0)
            break;
        n = read(fd, reply + used, size - 1 - used);
        if (n <= 0)
            break;
        used += (size_t)n;
        if (memchr(reply, '\n', used))
            break;
    }
    close(fd);
    reply[used] = '\0';
    return used ? 0 : -1;
}

static int follow_number(const char *text, const char *key, double *out)
{
    const char *p = strstr(text, key);
    char *end;

    if (!p)
        return -1;
    p += strlen(key);
    *out = strtod(p, &end);
    return end == p ? -1 : 0;
}

/* The loudest beam's own signal-to-noise, from micd's "beams" answer. */
static double follow_best_snr(const char *text)
{
    const char *p = strstr(text, "\"beams\":[");
    double best = -100.0;

    while (p && (p = strstr(p, "\"snr_db\":")) != NULL) {
        char *end;
        double v;

        p += 9;
        v = strtod(p, &end);
        if (end != p && v > best)
            best = v;
    }
    return best;
}

static void follow_poll(struct daemon_context *ctx, double now)
{
    char reply[4096];
    double doa, contrast;

    if (!ctx->mic_socket[0] || now < ctx->follow_next_poll)
        return;
    ctx->follow_next_poll = now + FOLLOW_POLL_OFF_S;
    if (follow_ask_micd(ctx->mic_socket, reply, sizeof(reply)) < 0 ||
        !strstr(reply, "\"ok\":true")) {
        ctx->follow_on = 0;
        return;
    }
    if (strstr(reply, "\"ring_follow\":true") != NULL) {
        if (!ctx->follow_on)
            le_log_info("ring follows voice (dev) on");
        ctx->follow_on = 1;
    } else {
        if (ctx->follow_on)
            le_log_info("ring follows voice (dev) off");
        ctx->follow_on = 0;
    }
    if (ctx->follow_on)
        ctx->follow_next_poll = now + FOLLOW_POLL_ON_S;
    if (ctx->follow_on && strstr(reply, "\"running\":true") &&
        follow_number(reply, "\"doa_deg\":", &doa) == 0 &&
        follow_number(reply, "\"contrast_db\":", &contrast) == 0 &&
        contrast >= FOLLOW_CONTRAST_DB &&
        follow_best_snr(reply) >= FOLLOW_SNR_DB && doa >= 0.0 && doa < 360.0) {
        ctx->follow_target_px = aim_position_px((unsigned int)doa);
        if (ctx->follow_level <= 0.0)
            ctx->follow_shown_px = ctx->follow_target_px;
        ctx->follow_heard_at = now;
    }
}

/* The ring is showing its plain idle base: nothing else owns it. */
static int follow_ring_free(const struct daemon_context *ctx)
{
    return !ctx->startup_animation_active && !ctx->test_active &&
           !ctx->animation_active && !ctx->pattern_active &&
           !ctx->visualizer_active && !ctx->meter_active &&
           !ctx->timer_active && !ctx->sleep_active && !base_pulsing(ctx);
}

/* Draw (or fade out) the follow lobe; returns 1 while it is animating. */
static int follow_render(struct daemon_context *ctx, double now)
{
    double dt = now - ctx->follow_rendered_at;
    double target = ctx->follow_on && now - ctx->follow_heard_at < FOLLOW_HANG_S
                        ? 1.0
                        : 0.0;

    if (dt < 0.0) dt = 0.0;
    if (dt > 0.2) dt = 0.2;
    ctx->follow_rendered_at = now;
    ctx->follow_level += (target - ctx->follow_level) * dt /
        ((target > ctx->follow_level ? FOLLOW_ATTACK_S : FOLLOW_RELEASE_S) + dt);
    if (target == 0.0 && ctx->follow_level < 0.01)
        ctx->follow_level = 0.0;
    ctx->follow_shown_px = ring_wrap(ctx->follow_shown_px +
        ring_delta(ctx->follow_shown_px, ctx->follow_target_px) * dt /
            (FOLLOW_GLIDE_S + dt));
    if (!follow_ring_free(ctx)) {
        ctx->follow_drawn = 0;
        return 0;
    }
    if (ctx->follow_level > 0.0) {
        struct colour c = ctx->state.profiles[PROFILE_LISTENING];
        double f[RING_PIXELS];
        size_t i;

        for (i = 0; i < RING_PIXELS; i++) {
            double x = 1.0 - ring_distance(ctx->follow_shown_px, (double)i) /
                                 AIM_WIDTH_PX;

            f[i] = x <= 0.0 ? 0.0
                            : FOLLOW_LEVEL * ctx->follow_level * x * x *
                                  (3.0 - 2.0 * x);
        }
        commit_fractions(ctx, &c, f);
        ctx->follow_drawn = 1;
        return 1;
    }
    if (ctx->follow_drawn) {
        ctx->follow_drawn = 0;
        apply_base_state(ctx, now);
    }
    return 0;
}

static void update_pattern(struct daemon_context *ctx, double now)
{
    double elapsed = now - ctx->pattern_started;
    struct colour output = ctx->pattern_colour;
    int on = 1;

    if (ctx->pattern_kind == PATTERN_PULSE) {
        double wave = pattern_pulse_wave(elapsed), w = aim_advance(ctx, now);

        if (w > 0.0) {
            double f[RING_PIXELS];
            size_t i;

            for (i = 0; i < RING_PIXELS; i++)
                f[i] = aim_shape(ctx, i, wave, AIM_PULSE_BASE, w);
            commit_fractions(ctx, &output, f);
            return;
        }
        hardware_apply_level(ctx, &output,
                             (double)ctx->pattern_colour.brightness * wave);
        return;
    } else if (ctx->pattern_kind == PATTERN_SPEECH) {
        double dt = now - ctx->speech_rendered_at;
        double target = ctx->speech_target;
        double shown, w = aim_advance(ctx, now);

        if (now - ctx->speech_level_at > SPEECH_STALE_S)
            target = 0.0;
        if (dt < 0.0) dt = 0.0;
        if (dt > 0.2) dt = 0.2;
        /* One-pole follower, stable at any frame spacing. */
        ctx->speech_env += (target - ctx->speech_env) * dt /
            ((target > ctx->speech_env ? SPEECH_ATTACK_S : SPEECH_RELEASE_S) + dt);
        ctx->speech_rendered_at = now;
        if (ctx->state.speech_style != SPEECH_STYLE_GLOW) {
            apply_speech_shape(ctx, &output, elapsed, w);
            return;
        }
        shown = SPEECH_FLOOR + (1.0 - SPEECH_FLOOR) * ctx->speech_env;
        if (elapsed >= 0.0 && elapsed < SPEECH_BLEND_S)
            shown = ctx->speech_from +
                    (shown - ctx->speech_from) * elapsed / SPEECH_BLEND_S;
        if (w > 0.0) {
            double f[RING_PIXELS];
            size_t i;

            for (i = 0; i < RING_PIXELS; i++)
                f[i] = aim_shape(ctx, i, shown, AIM_GLOW_BASE, w);
            commit_fractions(ctx, &output, f);
            return;
        }
        hardware_apply_level(ctx, &output,
                             (double)ctx->pattern_colour.brightness * shown);
        return;
    } else if (ctx->pattern_kind == PATTERN_FLASH) {
        unsigned int cycle = (unsigned int)(elapsed / 0.20);
        on = (cycle % 2U) == 0;
        if (ctx->pattern_repeats && cycle >= ctx->pattern_repeats * 2U) {
            if (ctx->pattern_previous_kind != PATTERN_NONE) {
                ctx->pattern_kind = ctx->pattern_previous_kind;
                ctx->pattern_colour = ctx->pattern_previous_colour;
                ctx->pattern_repeats = ctx->pattern_previous_repeats;
                copy_pattern_owner(ctx->pattern_owner,
                                   ctx->pattern_previous_owner);
                ctx->pattern_previous_kind = PATTERN_NONE;
                ctx->pattern_previous_owner[0] = '\0';
                ctx->pattern_started = now;
                update_pattern(ctx, now);
            } else {
                char finished_owner[32];
                copy_pattern_owner(finished_owner, ctx->pattern_owner);
                stop_pattern(ctx, finished_owner, now);
            }
            return;
        }
        if (!on) output.brightness = 0;
    } else if (ctx->pattern_kind == PATTERN_SOLID) {
        /* A steady listening light (a follow-up turn) leans towards the
           talker like the pulse; other owners' solids never carry an aim. */
        double w = aim_advance(ctx, now);

        if (w > 0.0) {
            double f[RING_PIXELS];
            size_t i;

            for (i = 0; i < RING_PIXELS; i++)
                f[i] = aim_shape(ctx, i, 1.0, AIM_PULSE_BASE, w);
            commit_fractions(ctx, &output, f);
            return;
        }
    }
    hardware_apply(ctx, &output);
}

static void start_visualizer(struct daemon_context *ctx,
                             const unsigned int levels[RING_PIXELS],
                             unsigned int brightness, const char *owner,
                             double now)
{
    unsigned int bass;
    unsigned int flux = 0;
    unsigned int peak_jump = 0;
    unsigned int low = 0, mid = 0, high = 0;
    unsigned int previous_low = 0, previous_mid = 0, previous_high = 0;
    unsigned int low_delta, mid_delta, high_delta, onset;
    int first_frame = !ctx->visualizer_active;
    double since_frame = now - ctx->visualizer_last_frame;
    size_t i;

    if (!ctx->visualizer_enabled || ctx->visualizer_held)
        return;

    /* A v1 spectrum frame supersedes a v2 music stream. */
    if (ctx->music_active) {
        ctx->music_active = 0;
        le_music_stream_reset(&ctx->music_stream);
        ctx->visualizer_active = 0;
        first_frame = 1;
    }

    if (first_frame) {
        if (!ctx->visualizer_active)
            le_calm_reset_level(&ctx->calm);
        ctx->visualizer_started = now;
        ctx->visualizer_bass_floor =
            (levels[0] + levels[1] + levels[2]) / 3U;
        ctx->visualizer_beat = 0;
        ctx->visualizer_impact = 0;
        ctx->visualizer_rhythm_step = 0;
        ctx->visualizer_rhythm_pulse = 0;
        ctx->visualizer_rhythm_ready_at = 0.0;
        ctx->visualizer_fx_kind = 0;
        ctx->visualizer_fx_frames = 0;
        ctx->visualizer_fx_phase = 0;
        ctx->visualizer_decay_at = now;
        for (i = 0; i < RING_PIXELS; i++)
            ctx->visualizer_smoothed[i] = levels[i];
    } else {
        /* Release earlier hits before this frame adds new ones. */
        visualizer_decay(ctx, now);
        for (i = 0; i < RING_PIXELS; i++) {
            unsigned int previous = ctx->visualizer_smoothed[i];
            unsigned int raw_previous = ctx->visualizer_levels[i];
            unsigned int delta = levels[i] > raw_previous
                               ? levels[i] - raw_previous
                               : raw_previous - levels[i];

            flux += delta;
            if (levels[i] > raw_previous &&
                levels[i] - raw_previous > peak_jump)
                peak_jump = levels[i] - raw_previous;
            if (i < 4) {
                low += levels[i];
                previous_low += raw_previous;
            } else if (i < 9) {
                mid += levels[i];
                previous_mid += raw_previous;
            } else {
                high += levels[i];
                previous_high += raw_previous;
            }
            ctx->visualizer_smoothed[i] =
                levels[i] >= previous
                    ? (levels[i] * 11U + previous * 5U + 8U) / 16U
                    : (levels[i] * 5U + previous * 3U + 4U) / 8U;
        }
    }
    update_visualizer_mood(ctx, levels, first_frame);
    memcpy(ctx->visualizer_levels, levels, sizeof(ctx->visualizer_levels));
    ctx->visualizer_brightness = brightness;
    copy_pattern_owner(ctx->visualizer_owner, owner);
    ctx->visualizer_active = 1;
    ctx->visualizer_last_frame = now;

    bass = (levels[0] + levels[1] + levels[2]) / 3U;
    if (!first_frame) {
        flux = (flux + RING_PIXELS / 2U) / RING_PIXELS;
        low = (low + 2U) / 4U;
        previous_low = (previous_low + 2U) / 4U;
        mid = (mid + 2U) / 5U;
        previous_mid = (previous_mid + 2U) / 5U;
        high = (high + 1U) / 3U;
        previous_high = (previous_high + 1U) / 3U;
        low_delta = group_delta(low, previous_low);
        mid_delta = group_delta(mid, previous_mid);
        high_delta = group_delta(high, previous_high);
        onset = flux + peak_jump / 3U +
                (low_delta + mid_delta + high_delta + 1U) / 3U;
        trigger_visualizer_rhythm(ctx, now, onset, low_delta, mid_delta,
                                  high_delta);
        /*
         * No major FX transition here: legacy compatibility may not start a
         * timer- or transient-driven overlay (UI#65).  Ordinary beat, rhythm
         * and spectrum motion below is preserved for the v1 path.
         */
        if (onset > 22U) {
            unsigned int accent = onset * 2U;
            if (high_delta > low_delta && high_delta >= mid_delta)
                accent += 28U;
            else if (mid_delta >= low_delta)
                accent += 18U;
            if (accent > 120U)
                accent = 120U;
            if (accent > ctx->visualizer_beat)
                ctx->visualizer_beat = accent;
        }
    }
    if (bass > ctx->visualizer_bass_floor + 24U && bass > 64U) {
        unsigned int beat = (bass - ctx->visualizer_bass_floor) * 2U;
        if (beat > 110U)
            beat = 110U;
        if (beat > ctx->visualizer_beat)
            ctx->visualizer_beat = beat;
    }
    /* Bass floor: a 1/16 step per ~85 ms frame, by elapsed time. */
    {
        double a, floor = (double)ctx->visualizer_bass_floor;
        if (first_frame || since_frame < 0.0)
            since_frame = 0.0;
        a = since_frame / (since_frame + VISUALIZER_BASS_FLOOR_SECONDS);
        floor += ((double)bass - floor) * a;
        ctx->visualizer_bass_floor = (unsigned int)(floor + 0.5);
    }
    if (!ctx->test_active && !ctx->pattern_active)
        apply_visualizer(ctx, now);
}

/*
 * v2 music path (#64, #65).  The director decides grammar/palette/transition
 * and the renderer produces the logical frame; the output stage then applies
 * brightness, calibration and the frame budget.
 */
static void apply_music_v2(struct daemon_context *ctx, double now)
{
    struct le_music_scene scene;
    struct led_rgb logical[RING_PIXELS];
    double since = now - ctx->visualizer_last_frame;
    unsigned int clock_ms;

    /* Re-renders between producer frames (~85 ms apart) extend the frame's
       timeline so motion and onset release keep running every 33 ms. */
    if (since < 0.0)
        since = 0.0;
    if (since > VISUALIZER_TIMEOUT_SECONDS)
        since = VISUALIZER_TIMEOUT_SECONDS;
    if (music_style_is_calm(ctx)) {
        apply_music_calm(ctx, now);
        return;
    }
    clock_ms = ctx->music_features.timestamp_ms + (unsigned int)(since * 1000.0);
    le_music_director_scene(&ctx->music_director, now, &scene);
    le_music_render_at(&scene, &ctx->music_features, &ctx->music_render,
                       clock_ms, logical);
    output_music_rgb(ctx, logical, ctx->music_brightness);
}

static void start_music_v2(struct daemon_context *ctx,
                           const struct le_music_features *features,
                           unsigned int brightness, const char *owner,
                           double now)
{
    if (!ctx->visualizer_enabled || ctx->visualizer_held)
        return;
    if (!ctx->music_active || features->session != ctx->music_session) {
        le_music_director_reset(&ctx->music_director, features->session, NULL);
        le_music_render_state_reset(&ctx->music_render, features->session);
        if (!ctx->visualizer_active)
            le_calm_reset_level(&ctx->calm);
        ctx->music_session = features->session;
    }
    ctx->music_features = *features;
    le_music_director_update(&ctx->music_director, features, now);
    ctx->music_active = 1;
    ctx->music_brightness = brightness;
    copy_pattern_owner(ctx->visualizer_owner, owner);
    ctx->visualizer_active = 1;
    ctx->visualizer_last_frame = now;
    if (!ctx->test_active && !ctx->pattern_active)
        apply_music_v2(ctx, now);
}

static void stop_visualizer(struct daemon_context *ctx, const char *owner,
                            double now)
{
    if (!ctx->visualizer_active ||
        (owner && owner[0] && strcmp(owner, ctx->visualizer_owner)))
        return;
    ctx->visualizer_active = 0;
    ctx->visualizer_owner[0] = '\0';
    ctx->visualizer_impact = 0;
    ctx->visualizer_rhythm_pulse = 0;
    ctx->visualizer_rhythm_ready_at = 0.0;
    ctx->visualizer_fx_kind = 0;
    ctx->visualizer_fx_frames = 0;
    ctx->music_active = 0;
    le_music_stream_reset(&ctx->music_stream);
    if (!ctx->test_active && !ctx->pattern_active)
        apply_base_layer(ctx, now);
}

static void clear_visualizer(struct daemon_context *ctx, double now)
{
    stop_visualizer(ctx, NULL, now);
    memset(ctx->visualizer_levels, 0, sizeof(ctx->visualizer_levels));
    memset(ctx->visualizer_smoothed, 0, sizeof(ctx->visualizer_smoothed));
    ctx->visualizer_beat = 0;
    ctx->visualizer_impact = 0;
    ctx->visualizer_rhythm_step = 0;
    ctx->visualizer_rhythm_pulse = 0;
    ctx->visualizer_rhythm_ready_at = 0.0;
    ctx->visualizer_fx_kind = 0;
    ctx->visualizer_fx_frames = 0;
    ctx->visualizer_fx_phase = 0;
    ctx->visualizer_energy_ema = 0;
    ctx->visualizer_flux_ema = 0;
    ctx->music_active = 0;
    le_music_stream_reset(&ctx->music_stream);
}

static void set_visualizer_enabled(struct daemon_context *ctx, int enabled,
                                   double now)
{
    ctx->visualizer_enabled = enabled;
    if (!enabled)
        clear_visualizer(ctx, now);
}

/* Spoken audio (audiobook, podcast) is playing: hide the music visualiser
   until it is released.  The ring falls back to its resting layer at once. */
static void set_visualizer_held(struct daemon_context *ctx, int held,
                                double now)
{
    ctx->visualizer_held = held ? 1 : 0;
    if (held)
        clear_visualizer(ctx, now);
}

static void start_test(struct daemon_context *ctx, double now)
{
    stop_pattern(ctx, NULL, now);
    if (ctx->music_active)
        le_music_director_interrupt(&ctx->music_director);
    if (!ctx->test_active) {
        ctx->test_saved = ctx->state.current;
        ctx->test_saved_animation = ctx->animation_active;
    }
    ctx->test_active = 1;
    ctx->test_started = now;
    ctx->animation_active = 0;
}

static void update_animation(struct daemon_context *ctx, double now)
{
    static const struct colour test_colours[] = {
        {255, 0, 0, 100}, {0, 255, 0, 100}, {0, 0, 255, 100},
        {255, 255, 255, 100}
    };
    double elapsed;
    int visualizer_was_active = ctx->visualizer_active;

    if (ctx->startup_animation_active) {
        if (path_is_file(ctx->startup_ready_path)) {
            stop_startup_animation(ctx);
            return;
        }
        if (now < ctx->startup_animation_next_frame)
            return;
        apply_startup_animation(ctx, now);
        ctx->startup_animation_next_frame = now + STARTUP_FRAME_MS / 1000.0;
        return;
    }

    expire_visualizer(ctx, now);
    sleep_tick(ctx, now);
    if (ambient_expire(ctx, now) && base_layer_visible(ctx))
        apply_base_state(ctx, now);
    if (ctx->meter_active && now >= ctx->meter_expires) {
        ctx->meter_active = 0;
        ctx->meter_owner[0] = '\0';
        if (!ctx->test_active && !ctx->pattern_active) {
            apply_base_layer(ctx, now);
            return;
        }
    }
    if (ctx->test_active) {
        elapsed = now - ctx->test_started;
        if (elapsed >= 2.0) {
            ctx->test_active = 0;
            ctx->state.current = ctx->test_saved;
            ctx->animation_active = ctx->test_saved_animation;
            if (ctx->animation_active)
                ctx->animation_started = now;
            apply_base_layer(ctx, now);
            return;
        }
        {
            unsigned int index = (unsigned int)(elapsed / 0.5);
            struct colour output = test_colours[index < 4 ? index : 3];
            output.brightness = ctx->test_saved.brightness;
            hardware_apply(ctx, &output);
        }
    } else if (timer_layer(ctx) == 2) {
        apply_timer(ctx, now);
    } else if (ctx->pattern_active) {
        update_pattern(ctx, now);
    } else if (ctx->meter_active) {
        apply_meter(ctx);
    } else if (timer_layer(ctx) == 1) {
        apply_timer(ctx, now);
    } else if (ctx->visualizer_active) {
        apply_visualizer(ctx, now);
    } else if (ctx->animation_active) {
        apply_animated(ctx, now);
    } else if (visualizer_was_active) {
        apply_base_state(ctx, now);
    } else if (base_pulsing(ctx)) {
        apply_base_state(ctx, now);
    }
}

static unsigned int sleep_remaining_ms(const struct daemon_context *ctx)
{
    double now, remaining;
    if (!ctx->sleep_active || ctx->sleep_expires <= 0.0)
        return 0U;
    now = monotonic_seconds();
    remaining = ctx->sleep_expires - now;
    if (remaining <= 0.0)
        return 0U;
    if (remaining > 4294967.0)
        return 4294967U;
    return (unsigned int)(remaining * 1000.0 + 0.5);
}

static const char *idle_mode_name(int mode)
{
    return mode == IDLE_MODE_INDICATOR ? "indicator" :
           mode == IDLE_MODE_ALWAYS ? "always" : "off";
}

static const char *sleep_mode_name(int mode)
{
    return mode == SLEEP_MODE_SOLID ? "solid" :
           mode == SLEEP_MODE_PULSE ? "pulse" : "off";
}

static int status_json(const struct daemon_context *ctx, char *out,
                       size_t out_size)
{
    int n;
    size_t used = 0;
    size_t i;

    n = snprintf(out, out_size,
        "{\"r\":%u,\"g\":%u,\"b\":%u,\"brightness\":%u,"
        "\"animation_active\":%s,\"animation_profile\":\"%s\","
        "\"startup_animation_active\":%s,"
        "\"pattern_active\":%s,\"pattern\":\"%s\",\"pattern_owner\":\"%s\","
        "\"visualizer_enabled\":%s,\"visualizer_held\":%s,"
        "\"visualizer_active\":%s,"
        "\"visualizer_owner\":\"%s\","
        "\"visualizer_mood\":\"%s\","
        "\"speech_reactive\":%s,\"speech_style\":\"%s\","
        "\"music_style\":\"%s\",\"music_palette_colours\":%u,"
        "\"ring_aim\":%s,\"aim_deg\":%d,"
        "\"ring_follow\":%s,\"follow_level\":%.2f,"
        "\"auto_brightness\":%s,\"room_light\":{\"lux\":%d,\"scale_percent\":%d},"
        "\"meter_active\":%s,\"meter_value\":%u,\"meter_owner\":\"%s\","
        "\"night\":{\"enabled\":%s,\"active\":%s,"
        "\"start_minute\":%d,\"end_minute\":%d},"
        "\"dnd\":{\"active\":%s,\"ring\":\"%s\",\"quiet_brightness\":%d},"
        "\"idle_mode\":\"%s\","
        "\"idle_auto_off\":{\"minutes\":%d,\"asleep\":%s},"
        "\"sleep_light\":{\"mode\":\"%s\",\"active\":%s,\"brightness\":%u,"
        "\"period_ms\":%u,\"timer_minutes\":%d,\"remaining_ms\":%u,"
        "\"restore_on_boot\":%s},"
        "\"sunrise\":{\"active\":%s,\"progress_percent\":%u},"
        "\"output\":{\"effective_brightness\":%u,\"frame_load\":%u,"
        "\"max_load\":%u,\"limited\":%s,\"slew_limited\":%s},"
        "\"music\":{\"active\":%s,\"grammar\":\"%s\",\"mood\":\"%s\","
        "\"effect\":\"%s\","
        "\"session\":%u},"
        "\"boot_profile\":{\"r\":%u,\"g\":%u,\"b\":%u,\"brightness\":%u},"
        "\"profiles\":{",
        ctx->state.current.r, ctx->state.current.g, ctx->state.current.b,
        ctx->state.current.brightness, ctx->animation_active ? "true" : "false",
        ctx->animation_active && ctx->animation_profile >= 0 &&
                ctx->animation_profile < PROFILE_COUNT
            ? profile_names[ctx->animation_profile] : "none",
        ctx->startup_animation_active ? "true" : "false",
        ctx->pattern_active ? "true" : "false", pattern_name(ctx->pattern_kind),
        ctx->pattern_owner,
        ctx->visualizer_enabled ? "true" : "false",
        ctx->visualizer_held ? "true" : "false",
        ctx->visualizer_active ? "true" : "false", ctx->visualizer_owner,
        ctx->visualizer_active &&
                ctx->visualizer_mood >= 0 &&
                ctx->visualizer_mood < VISUALIZER_MOOD_COUNT
            ? visualizer_mood_names[ctx->visualizer_mood] : "idle",
        ctx->state.speech_reactive ? "true" : "false",
        speech_style_names[ctx->state.speech_style >= 0 &&
                           ctx->state.speech_style < SPEECH_STYLE_COUNT
                               ? ctx->state.speech_style : SPEECH_STYLE_GLOW],
        music_style_names[ctx->state.music_style >= 0 &&
                          ctx->state.music_style < MUSIC_STYLE_COUNT
                              ? ctx->state.music_style : MUSIC_STYLE_LIVELY],
        ctx->music_palette_count,
        ctx->state.ring_aim ? "true" : "false",
        ctx->aim_active ? (int)ctx->aim_deg : -1,
        ctx->follow_on ? "true" : "false", ctx->follow_level,
        ctx->state.auto_brightness ? "true" : "false",
        ctx->state.auto_brightness ? ctx->room_light_lux : -1,
        (int)(room_light_factor(ctx) * 100.0 + 0.5),
        ctx->meter_active ? "true" : "false", ctx->meter_value,
        ctx->meter_owner,
        ctx->dnd.schedule ? "true" : "false",
        ctx->dnd_active ? "true" : "false",
        ctx->dnd.start_minute, ctx->dnd.end_minute,
        ctx->dnd_active ? "true" : "false",
        le_dnd_ring_names[ctx->dnd.ring >= 0 && ctx->dnd.ring < 3 ? ctx->dnd.ring : 0],
        ctx->dnd.quiet_brightness,
        idle_mode_name(ctx->state.idle_mode),
        ctx->state.idle_auto_off_minutes,
        ctx->idle_base_asleep ? "true" : "false",
        sleep_mode_name(ctx->state.sleep_mode),
        ctx->sleep_active ? "true" : "false", ctx->state.sleep_brightness,
        ctx->state.sleep_period_ms, ctx->state.sleep_timer_minutes,
        (unsigned int)sleep_remaining_ms(ctx),
        ctx->state.sleep_restore_on_boot ? "true" : "false",
        ctx->sunrise_active ? "true" : "false",
        ctx->sunrise_active
            ? (unsigned int)(100.0 * sunrise_progress(ctx, monotonic_seconds()))
            : 0U,
        ctx->output_diag.effective_brightness, ctx->output_diag.frame_load,
        ctx->output_diag.max_load,
        ctx->output_diag.limited ? "true" : "false",
        ctx->output_diag.slew_limited ? "true" : "false",
        ctx->music_active ? "true" : "false",
        ctx->music_active ? le_music_grammar_name(ctx->music_director.grammar)
                          : "none",
        ctx->music_active ? le_music_mood_name(ctx->music_director.mood)
                          : "none",
        ctx->music_active ? le_music_effect_name(ctx->music_director.effect)
                          : "none",
        ctx->music_session,
        ctx->state.boot.r, ctx->state.boot.g,
        ctx->state.boot.b, ctx->state.boot.brightness);
    if (n < 0 || (size_t)n >= out_size)
        return -1;
    used = (size_t)n;
    for (i = 0; i < PROFILE_COUNT; i++) {
        n = snprintf(out + used, out_size - used,
            "%s\"%s\":{\"r\":%u,\"g\":%u,\"b\":%u,\"brightness\":%u}",
            i == 0 ? "" : ",", profile_names[i], ctx->state.profiles[i].r,
            ctx->state.profiles[i].g, ctx->state.profiles[i].b,
            ctx->state.profiles[i].brightness);
        if (n < 0 || (size_t)n >= out_size - used)
            return -1;
        used += (size_t)n;
    }
    if (used + 1 >= out_size)
        return -1;
    out[used++] = '}';
    n = snprintf(out + used, out_size - used, ",\"visualizer_levels\":[");
    if (n < 0 || (size_t)n >= out_size - used)
        return -1;
    used += (size_t)n;
    for (i = 0; i < RING_PIXELS; i++) {
        n = snprintf(out + used, out_size - used, "%s%u",
                     i == 0 ? "" : ",", ctx->visualizer_levels[i]);
        if (n < 0 || (size_t)n >= out_size - used)
            return -1;
        used += (size_t)n;
    }
    n = snprintf(out + used, out_size - used, "],\"pixels\":[");
    if (n < 0 || (size_t)n >= out_size - used)
        return -1;
    used += (size_t)n;
    for (i = 0; i < RING_PIXELS; i++) {
        n = snprintf(out + used, out_size - used,
                     "%s{\"r\":%u,\"g\":%u,\"b\":%u}",
                     i == 0 ? "" : ",", ctx->rendered_pixels[i].r,
                     ctx->rendered_pixels[i].g, ctx->rendered_pixels[i].b);
        if (n < 0 || (size_t)n >= out_size - used)
            return -1;
        used += (size_t)n;
    }
    if (used + 3 >= out_size)
        return -1;
    out[used++] = ']';
    out[used++] = ',';
    n = ambient_json(ctx, monotonic_seconds(), out + used, out_size - used);
    if (n < 0 || (size_t)n + 2 >= out_size - used)
        return -1;
    used += (size_t)n;
    out[used++] = '}';
    out[used] = '\0';
    return (int)used;
}

static int handle_request(struct daemon_context *ctx, int fd,
                          const char *line)
{
    struct request request;
    struct colour colour, dnd_colour;
    int dnd_held = 0;
    char data[3072]; /* status is ~2 KB with four ambient glances */
    unsigned int r, g, b, brightness;
    unsigned int repeats = 0;
    char pattern[32];
    int profile;
    double now = monotonic_seconds();

    if (parse_request(line, &request) != 0)
        return send_response(fd, 0, 0, NULL, "malformed request");

    if (strcmp(request.command, "status") == 0) {
        if (status_json(ctx, data, sizeof(data)) < 0)
            return send_response(fd, request.id, 0, NULL, "status too large");
        return send_response(fd, request.id, 1, data, NULL);
    }

    /* Patterns and meters count when one is shown, or when a stop ends one
       that was showing: a sender that clears an owner it never set must not
       hold the ring awake.  The spoken-audio hold (resent every minute while
       a book plays) is never activity.  Every other request is activity on
       receipt. */
    if (strcmp(request.command, "pattern") != 0 &&
        strcmp(request.command, "meter") != 0 &&
        strcmp(request.command, "speech_level") != 0 &&
        strcmp(request.command, "ring_direction") != 0 &&
        strcmp(request.command, "timer") != 0 &&
        strcmp(request.command, "set_visualizer_hold") != 0)
        idle_note_activity(ctx, now);

    if (strcmp(request.command, "activity") == 0)
        return send_response(fd, request.id, 1, "{\"activity\":true}", NULL);

    if (strcmp(request.command, "set_colour") == 0) {
        if (get_arg_unsigned(&request, "r", &r, 255) != 0 ||
            get_arg_unsigned(&request, "g", &g, 255) != 0 ||
            get_arg_unsigned(&request, "b", &b, 255) != 0)
            return send_response(fd, request.id, 0, NULL,
                                 "set_colour requires r, g and b in 0..255");
        dnd_held = dnd_pattern_held(ctx, &dnd_colour);
        stop_pattern(ctx, NULL, now);
        ctx->state.current.r = r;
        ctx->state.current.g = g;
        ctx->state.current.b = b;
        ctx->animation_active = 0;
        apply_current(ctx);
        persist_state(&ctx->state);
        if (dnd_held) {
            start_pattern(ctx, PATTERN_SOLID, &dnd_colour, 0, "dnd", now);
            update_pattern(ctx, now);
        }
        return send_response(fd, request.id, 1, "{}", NULL);
    }

    if (strcmp(request.command, "set_brightness") == 0) {
        if (get_arg_unsigned(&request, "brightness", &brightness, 100) != 0)
            return send_response(fd, request.id, 0, NULL,
                                 "brightness must be in 0..100");
        dnd_held = dnd_pattern_held(ctx, &dnd_colour);
        stop_pattern(ctx, NULL, now);
        ctx->state.current.brightness = brightness;
        ctx->animation_active = 0;
        apply_current(ctx);
        persist_state(&ctx->state);
        if (dnd_held) {
            start_pattern(ctx, PATTERN_SOLID, &dnd_colour, 0, "dnd", now);
            update_pattern(ctx, now);
        }
        return send_response(fd, request.id, 1, "{}", NULL);
    }

    if (strcmp(request.command, "set_speech_reactive") == 0) {
        int enabled, previous = ctx->state.speech_reactive;
        if (!request.have_args ||
            json_get_boolean(request.args, "enabled", &enabled) != 0)
            return send_response(fd, request.id, 0, NULL,
                                 "enabled must be boolean");
        ctx->state.speech_reactive = enabled ? 1 : 0;
        if (ctx->state.speech_reactive != previous &&
            persist_state(&ctx->state) != 0) {
            ctx->state.speech_reactive = previous;
            return send_response(fd, request.id, 0, NULL,
                                 "speech setting could not be saved");
        }
        /* Turned off mid-reply: the ring goes back to the plain pulse. */
        if (!enabled && ctx->pattern_active &&
            ctx->pattern_kind == PATTERN_SPEECH) {
            ctx->pattern_kind = PATTERN_PULSE;
            ctx->pattern_started = now;
        }
        if (!enabled && ctx->pattern_previous_kind == PATTERN_SPEECH)
            ctx->pattern_previous_kind = PATTERN_PULSE;
        return send_response(fd, request.id, 1,
                             enabled
                                 ? "{\"speech_reactive\":true}"
                                 : "{\"speech_reactive\":false}",
                             NULL);
    }

    if (strcmp(request.command, "set_auto_brightness") == 0) {
        int enabled, previous = ctx->state.auto_brightness;
        if (!request.have_args ||
            json_get_boolean(request.args, "enabled", &enabled) != 0)
            return send_response(fd, request.id, 0, NULL,
                                 "enabled must be boolean");
        ctx->state.auto_brightness = enabled ? 1 : 0;
        if (ctx->state.auto_brightness != previous &&
            persist_state(&ctx->state) != 0) {
            ctx->state.auto_brightness = previous;
            return send_response(fd, request.id, 0, NULL,
                                 "auto brightness could not be saved");
        }
        if (ctx->state.auto_brightness != previous) {
            /* Start from a fresh read, and redraw a still ring at once. */
            ctx->room_light_scale = 0.0;
            room_light_tick(ctx, monotonic_seconds());
            if (!enabled && !ctx->startup_animation_active &&
                base_layer_visible(ctx) && !base_pulsing(ctx))
                apply_base_state(ctx, monotonic_seconds());
        }
        return send_response(fd, request.id, 1,
                             enabled ? "{\"auto_brightness\":true}"
                                     : "{\"auto_brightness\":false}", NULL);
    }
    if (strcmp(request.command, "set_ring_aim") == 0) {
        int enabled, previous = ctx->state.ring_aim;
        if (!request.have_args ||
            json_get_boolean(request.args, "enabled", &enabled) != 0)
            return send_response(fd, request.id, 0, NULL,
                                 "enabled must be boolean");
        ctx->state.ring_aim = enabled ? 1 : 0;
        if (ctx->state.ring_aim != previous &&
            persist_state(&ctx->state) != 0) {
            ctx->state.ring_aim = previous;
            return send_response(fd, request.id, 0, NULL,
                                 "aim setting could not be saved");
        }
        return send_response(fd, request.id, 1,
                             enabled ? "{\"ring_aim\":true}"
                                     : "{\"ring_aim\":false}", NULL);
    }

    /*
     * Where the talker is, from the voice owner: {deg 0..359, owner}, or
     * {clear:true, owner}.  Stored whatever the ring shows now; it applies
     * to that owner's pulse and speech patterns until the owner stops.
     */
    if (strcmp(request.command, "ring_direction") == 0) {
        char owner[32] = "";
        unsigned int deg;
        int clear = 0;
        struct json_span span;

        if (!request.have_args ||
            json_get_string(request.args, "owner", owner, sizeof(owner)) != 0 ||
            !owner[0])
            return send_response(fd, request.id, 0, NULL,
                                 "ring_direction requires an owner");
        if (json_object_find(request.args, "clear", &span) == 1) {
            if (json_get_boolean(request.args, "clear", &clear) != 0 || !clear)
                return send_response(fd, request.id, 0, NULL,
                                     "clear must be true");
            if (!strcmp(owner, ctx->aim_owner))
                ctx->aim_active = 0;
            return send_response(fd, request.id, 1, "{\"aimed\":false}", NULL);
        }
        if (get_arg_unsigned(&request, "deg", &deg, 359) != 0)
            return send_response(fd, request.id, 0, NULL,
                                 "ring_direction requires deg in 0..359");
        if (!ctx->aim_active || strcmp(owner, ctx->aim_owner)) {
            /* A new turn starts where the talker is, then fades in. */
            copy_pattern_owner(ctx->aim_owner, owner);
            ctx->aim_shown_px = aim_position_px(deg);
            ctx->aim_weight = 0.0;
            ctx->aim_rendered_at = now;
        }
        ctx->aim_active = 1;
        ctx->aim_deg = deg;
        ctx->aim_target_px = aim_position_px(deg);
        return send_response(fd, request.id, 1,
                             ctx->state.ring_aim ? "{\"aimed\":true}"
                                                 : "{\"aimed\":false}", NULL);
    }

    if (strcmp(request.command, "set_speech_style") == 0) {
        char style[16];
        int previous = ctx->state.speech_style, chosen = -1;
        size_t k;

        if (!request.have_args ||
            json_get_string(request.args, "style", style, sizeof(style)) != 0)
            return send_response(fd, request.id, 0, NULL,
                                 "set_speech_style requires a style");
        for (k = 0; k < SPEECH_STYLE_COUNT; k++)
            if (!strcmp(style, speech_style_names[k]))
                chosen = (int)k;
        if (chosen < 0)
            return send_response(fd, request.id, 0, NULL,
                                 "speech style must be glow, bloom or drift");
        ctx->state.speech_style = chosen;
        if (chosen != previous && persist_state(&ctx->state) != 0) {
            ctx->state.speech_style = previous;
            return send_response(fd, request.id, 0, NULL,
                                 "speech setting could not be saved");
        }
        return send_response(fd, request.id, 1, "{\"speech_style\":true}", NULL);
    }

    if (strcmp(request.command, "set_music_style") == 0) {
        char style[16];
        int previous = ctx->state.music_style, chosen = -1;
        size_t k;

        if (!request.have_args ||
            json_get_string(request.args, "style", style, sizeof(style)) != 0)
            return send_response(fd, request.id, 0, NULL,
                                 "set_music_style requires a style");
        for (k = 0; k < MUSIC_STYLE_COUNT; k++)
            if (!strcmp(style, music_style_names[k]))
                chosen = (int)k;
        if (chosen < 0)
            return send_response(fd, request.id, 0, NULL,
                                 "music style must be lively, tide, breathe "
                                 "or drift");
        ctx->state.music_style = chosen;
        if (chosen != previous && persist_state(&ctx->state) != 0) {
            ctx->state.music_style = previous;
            return send_response(fd, request.id, 0, NULL,
                                 "music setting could not be saved");
        }
        return send_response(fd, request.id, 1, "{\"music_style\":true}", NULL);
    }

    /* Album colours for the calm looks: "colours" is up to eight "rrggbb"
       hex values separated by commas (Music Assistant sends a primary and
       an accent); an empty string goes back to the default warm palette. */
    if (strcmp(request.command, "set_music_palette") == 0) {
        char text[96];
        struct led_rgb raw[8];
        unsigned int count = 0;
        const char *p = text;

        if (!request.have_args ||
            json_get_string(request.args, "colours", text, sizeof(text)) != 0)
            return send_response(fd, request.id, 0, NULL,
                                 "set_music_palette requires colours");
        while (*p) {
            unsigned int rgb = 0;
            int digits = 0;

            while (*p == ',' || *p == ' ' || *p == '#')
                p++;
            if (!*p)
                break;
            while (digits < 6 && isxdigit((unsigned char)*p)) {
                int c = tolower((unsigned char)*p++);
                rgb = rgb * 16U + (unsigned int)(c <= '9' ? c - '0' : c - 'a' + 10);
                digits++;
            }
            if (digits != 6 || (*p && *p != ',' && *p != ' ') || count >= 8)
                return send_response(fd, request.id, 0, NULL,
                                     "colours must be rrggbb values");
            raw[count++] = (struct led_rgb){rgb >> 16, (rgb >> 8) & 0xffU,
                                            rgb & 0xffU};
        }
        ctx->music_palette_count =
            le_calm_prepare_palette(raw, count, ctx->music_palette);
        le_calm_set_palette(&ctx->calm, ctx->music_palette,
                            ctx->music_palette_count, now);
        return send_response(fd, request.id, 1, "{\"music_palette\":true}",
                             NULL);
    }

    /* One loudness sample for a running speech pattern.  Anything else on
       the ring, or another owner, ignores it; that is not an error, because
       the sender cannot know a mute or alarm took the ring meanwhile. */
    if (strcmp(request.command, "speech_level") == 0) {
        char owner[32] = "";
        unsigned int level;

        if (get_arg_unsigned(&request, "level", &level, 255) != 0 ||
            json_get_string(request.args, "owner", owner, sizeof(owner)) != 0 ||
            !owner[0])
            return send_response(fd, request.id, 0, NULL,
                                 "speech_level requires level in 0..255 and an owner");
        if (!ctx->pattern_active || ctx->pattern_kind != PATTERN_SPEECH ||
            strcmp(ctx->pattern_owner, owner))
            return send_response(fd, request.id, 1, "{\"speech\":false}", NULL);
        ctx->speech_target = (double)level / 255.0;
        ctx->speech_level_at = now;
        return send_response(fd, request.id, 1, "{\"speech\":true}", NULL);
    }

    if (strcmp(request.command, "set_visualizer_enabled") == 0) {
        int enabled;
        if (!request.have_args ||
            json_get_boolean(request.args, "enabled", &enabled) != 0)
            return send_response(fd, request.id, 0, NULL,
                                 "enabled must be boolean");
        set_visualizer_enabled(ctx, enabled, now);
        return send_response(fd, request.id, 1,
                             enabled
                                 ? "{\"visualizer_enabled\":true}"
                                 : "{\"visualizer_enabled\":false}",
                             NULL);
    }

    if (strcmp(request.command, "set_visualizer_hold") == 0) {
        int held;
        if (!request.have_args ||
            json_get_boolean(request.args, "held", &held) != 0)
            return send_response(fd, request.id, 0, NULL,
                                 "held must be boolean");
        set_visualizer_held(ctx, held, now);
        return send_response(fd, request.id, 1,
                             held ? "{\"visualizer_held\":true}"
                                  : "{\"visualizer_held\":false}",
                             NULL);
    }

    if (strcmp(request.command, "set_boot_profile") == 0) {
        colour = ctx->state.boot;
        if (get_arg_unsigned(&request, "r", &r, 255) != 0 ||
            get_arg_unsigned(&request, "g", &g, 255) != 0 ||
            get_arg_unsigned(&request, "b", &b, 255) != 0 ||
            get_arg_unsigned(&request, "brightness", &brightness, 100) != 0)
            return send_response(fd, request.id, 0, NULL,
                                 "set_boot_profile requires r, g, b and brightness");
        colour.r = r;
        colour.g = g;
        colour.b = b;
        colour.brightness = brightness;
        ctx->state.boot = colour;
        persist_state(&ctx->state);
        return send_response(fd, request.id, 1, "{}", NULL);
    }

    if (strcmp(request.command, "set_profile") == 0) {
        if (get_arg_profile(&request, &profile) != 0 ||
            get_arg_unsigned(&request, "r", &r, 255) != 0 ||
            get_arg_unsigned(&request, "g", &g, 255) != 0 ||
            get_arg_unsigned(&request, "b", &b, 255) != 0 ||
            get_arg_unsigned(&request, "brightness", &brightness, 100) != 0)
            return send_response(fd, request.id, 0, NULL,
                                 "set_profile requires a valid name and r, g, b");
        ctx->state.profiles[profile].r = r;
        ctx->state.profiles[profile].g = g;
        ctx->state.profiles[profile].b = b;
        ctx->state.profiles[profile].brightness = brightness;
        persist_state(&ctx->state);
        return send_response(fd, request.id, 1, "{}", NULL);
    }

    if (strcmp(request.command, "pattern") == 0) {
        char owner[32] = "";

        if (!request.have_args ||
            json_get_string(request.args, "name", pattern, sizeof(pattern)) != 0)
            return send_response(fd, request.id, 0, NULL,
                                 "pattern requires a name");
        if (json_get_string(request.args, "owner", owner, sizeof(owner)) != 0)
            owner[0] = '\0';
        if (!strcmp(pattern, "stop")) {
            int was_active = ctx->pattern_active;
            char was_owner[sizeof(ctx->pattern_owner)];

            memcpy(was_owner, ctx->pattern_owner, sizeof(was_owner));
            stop_pattern(ctx, owner, now);
            if (was_active && (!ctx->pattern_active ||
                               strcmp(was_owner, ctx->pattern_owner)))
                idle_note_activity(ctx, now);
            return send_response(fd, request.id, 1, "{\"pattern\":\"none\"}", NULL);
        }
        /* With the setting off a speech request changes nothing: whatever
           the owner was showing (the thinking pulse) carries on. */
        if (!strcmp(pattern, "speech") && !ctx->state.speech_reactive)
            return send_response(fd, request.id, 1,
                                 ctx->pattern_active
                                     ? "{\"pattern_active\":true,\"speech\":false}"
                                     : "{\"pattern_active\":false,\"speech\":false}",
                                 NULL);
        if (!strcmp(pattern, "pulse") || !strcmp(pattern, "flash") ||
            !strcmp(pattern, "full_ring_flash") ||
            !strcmp(pattern, "solid") || !strcmp(pattern, "speech")) {
            int kind = !strcmp(pattern, "pulse") ? PATTERN_PULSE :
                       !strcmp(pattern, "solid") ? PATTERN_SOLID :
                       !strcmp(pattern, "speech") ? PATTERN_SPEECH : PATTERN_FLASH;
            int pattern_profile, have_profile, profile_colour = 0;
            struct json_span profile_colour_span;

            if (get_arg_unsigned(&request, "r", &r, 255) != 0 ||
                get_arg_unsigned(&request, "g", &g, 255) != 0 ||
                get_arg_unsigned(&request, "b", &b, 255) != 0 ||
                get_arg_unsigned(&request, "brightness", &brightness, 100) != 0 ||
                get_arg_unsigned(&request, "repeats", &repeats, 100) != 0)
                return send_response(fd, request.id, 0, NULL,
                                     "pattern requires r, g, b, brightness and repeats");
            have_profile = get_arg_profile_field(&request, "profile",
                                                  &pattern_profile) == 0;
            if (json_object_find(request.args, "profile_colour",
                                 &profile_colour_span) == 1 &&
                json_get_boolean(request.args, "profile_colour",
                                  &profile_colour) != 0)
                return send_response(fd, request.id, 0, NULL,
                                     "profile_colour must be a boolean");
            if (profile_colour && !have_profile)
                return send_response(fd, request.id, 0, NULL,
                                     "profile_colour requires a valid profile");
            /*
             * An optional "profile" takes the brightness from that state
             * theme instead of the literal above. The wake indicator uses it
             * so that turning the ring down to zero for idle does not also
             * silence the one thing that says the device started listening --
             * the user sets that level by editing the Listening theme, which
             * the settings page already offers, rather than through a knob
             * invented for this.
             *
             * By default only brightness is taken. Colour stays the caller's, so
             * the wake pulse remains red rather than becoming the theme's idle
             * colour. A profile brightness of zero is honoured: someone who
             * turns the indicator off means it. Voice state themes can opt into
             * the saved RGB too with profile_colour=true; this leaves fixed-red
             * wake indicators and explicit HA light colours unchanged.
             *
             * Unlike "animate", nothing here is written to state.current or
             * persisted -- a transient indicator must leave the saved ring
             * settings as it found them.
             */
            if (have_profile)
                brightness =
                    (unsigned int)ctx->state.profiles[pattern_profile].brightness;
            if (profile_colour) {
                r = ctx->state.profiles[pattern_profile].r;
                g = ctx->state.profiles[pattern_profile].g;
                b = ctx->state.profiles[pattern_profile].b;
            }
            colour.r = r;
            colour.g = g;
            colour.b = b;
            colour.brightness = brightness;
            idle_note_activity(ctx, now);
            if (kind == PATTERN_SPEECH) {
                if (!owner[0])
                    return send_response(fd, request.id, 0, NULL,
                                         "a speech pattern requires an owner");
                start_speech_pattern(ctx, &colour, owner, now);
                update_pattern(ctx, now);
                return send_response(fd, request.id, 1,
                                     "{\"pattern_active\":true,\"speech\":true}",
                                     NULL);
            }
            start_pattern(ctx, kind, &colour, repeats, owner, now);
            update_pattern(ctx, now);
            return send_response(fd, request.id, 1, "{\"pattern_active\":true}", NULL);
        }
        if (!strcmp(pattern, "half_ring") || !strcmp(pattern, "chase") ||
            !strcmp(pattern, "dance") || !strcmp(pattern, "random"))
            return send_response(fd, request.id, 0, NULL,
                                 "pattern is reserved until per-pixel LED hardware is available");
        return send_response(fd, request.id, 0, NULL, "unknown LED pattern");
    }

    /* The web daemon or esphomed rewrote dnd.json: apply it now rather than
       at the next poll. */
    if (strcmp(request.command, "dnd_changed") == 0) {
        dnd_tick(ctx, now, 1);
        return send_response(fd, request.id, 1,
                             ctx->dnd_active ? "{\"active\":true}"
                                             : "{\"active\":false}", NULL);
    }

    /*
     * "timer": {"active":false} clears the layer; otherwise remaining_ms and
     * total_ms (up to a week) set a countdown, "paused":true freezes it and
     * "ringing":true pulses the ring until the next update. timerd sends the
     * soonest timer whenever its state changes; ledd animates in between.
     */
    if (strcmp(request.command, "timer") == 0) {
        int active = 1, ringing = 0, paused = 0;
        unsigned int remaining = 0, total = 0;
        struct json_span span;

        if (!request.have_args ||
            (json_object_find(request.args, "active", &span) == 1 &&
             json_get_boolean(request.args, "active", &active) != 0) ||
            (json_object_find(request.args, "ringing", &span) == 1 &&
             json_get_boolean(request.args, "ringing", &ringing) != 0) ||
            (json_object_find(request.args, "paused", &span) == 1 &&
             json_get_boolean(request.args, "paused", &paused) != 0))
            return send_response(fd, request.id, 0, NULL,
                                 "timer flags must be booleans");
        if (!active) {
            if (ctx->timer_active) {
                ctx->timer_active = ctx->timer_ringing = ctx->timer_paused = 0;
                idle_note_activity(ctx, now);
                if (!ctx->test_active && !ctx->pattern_active && !ctx->meter_active)
                    apply_base_layer(ctx, now);
            }
            return send_response(fd, request.id, 1, "{\"timer_active\":false}", NULL);
        }
        if (!ringing &&
            (get_arg_unsigned(&request, "remaining_ms", &remaining, 604800000U) != 0 ||
             get_arg_unsigned(&request, "total_ms", &total, 604800000U) != 0 ||
             total == 0 || remaining > total))
            return send_response(fd, request.id, 0, NULL,
                                 "timer requires remaining_ms <= total_ms, total_ms 1..604800000");
        if (ringing && !ctx->timer_ringing)
            ctx->timer_ring_started = now;
        ctx->timer_ringing = ringing;
        ctx->timer_paused = !ringing && paused;
        if (!ringing) {
            ctx->timer_total = total / 1000.0;
            ctx->timer_end = now + remaining / 1000.0;
            ctx->timer_paused_left = remaining / 1000.0;
        }
        ctx->timer_active = 1;
        idle_note_activity(ctx, now);
        if (timer_layer(ctx))
            apply_timer(ctx, now);
        return send_response(fd, request.id, 1,
                             ringing ? "{\"timer_active\":true,\"ringing\":true}"
                                     : "{\"timer_active\":true,\"ringing\":false}", NULL);
    }

    if (strcmp(request.command, "meter") == 0) {
        unsigned int value, hold = METER_DEFAULT_HOLD_MS;
        char owner[32];

        if (!request.have_args || get_arg_owner(&request, owner) != 0)
            return send_response(fd, request.id, 0, NULL,
                                 "meter requires a valid owner");
        if (json_get_string(request.args, "action", pattern,
                            sizeof(pattern)) == 0 && !strcmp(pattern, "stop")) {
            if (ctx->meter_active &&
                (!owner[0] || !strcmp(owner, ctx->meter_owner))) {
                idle_note_activity(ctx, now);
                ctx->meter_active = 0;
                ctx->meter_owner[0] = '\0';
                if (!ctx->test_active && !ctx->pattern_active)
                    apply_base_layer(ctx, now);
            }
            return send_response(fd, request.id, 1,
                                 "{\"meter_active\":false}", NULL);
        }
        if (get_arg_unsigned(&request, "value", &value, 100) != 0 ||
            get_arg_unsigned(&request, "r", &r, 255) != 0 ||
            get_arg_unsigned(&request, "g", &g, 255) != 0 ||
            get_arg_unsigned(&request, "b", &b, 255) != 0 ||
            get_arg_unsigned(&request, "brightness", &brightness, 100) != 0)
            return send_response(
                fd, request.id, 0, NULL,
                "meter requires value, r, g, b and brightness");
        (void)get_arg_unsigned(&request, "hold_ms", &hold, METER_MAX_HOLD_MS);
        colour.r = r;
        colour.g = g;
        colour.b = b;
        colour.brightness = brightness;
        idle_note_activity(ctx, now);
        start_meter(ctx, value, &colour, hold, owner, now);
        if (!ctx->test_active && !ctx->pattern_active)
            apply_meter(ctx);
        return send_response(fd, request.id, 1, "{\"meter_active\":true}",
                             NULL);
    }

    if (strcmp(request.command, "visualizer") == 0) {
        unsigned int levels[RING_PIXELS];
        char action[16];
        char owner[32];

        if (!request.have_args ||
            json_get_string(request.args, "action", action,
                            sizeof(action)) != 0 ||
            get_arg_owner(&request, owner) != 0)
            return send_response(fd, request.id, 0, NULL,
                                 "visualizer requires a valid action and owner");
        if (!strcmp(action, "frame")) {
            struct le_music_features features;
            int parsed;

            if (get_arg_levels(&request, levels) != 0 ||
                get_arg_unsigned(&request, "brightness", &brightness, 100) != 0)
                return send_response(fd, request.id, 0, NULL,
                                     "visualizer frame requires 12 hex levels and brightness in 0..100");
            parsed = le_music_parse_v2(request.args.start,
                                       (size_t)(request.args.end -
                                                request.args.start),
                                       &features);
            if (parsed < 0)
                return send_response(fd, request.id, 0, NULL,
                                     "malformed v2 feature frame");
            if (parsed == 1) {
                /* Stale/duplicate/reordered frames are accepted silently but
                   do not mutate scene state. */
                int accepted = le_music_stream_accept(&ctx->music_stream,
                                                      &features);
                if (accepted)
                    start_music_v2(ctx, &features, brightness, owner, now);
                return send_response(fd, request.id, 1,
                                     ctx->visualizer_active
                                         ? (accepted
                                            ? "{\"visualizer_active\":true,\"accepted\":true}"
                                            : "{\"visualizer_active\":true,\"accepted\":false}")
                                         : (accepted
                                            ? "{\"visualizer_active\":false,\"accepted\":true}"
                                            : "{\"visualizer_active\":false,\"accepted\":false}"),
                                     NULL);
            }
            start_visualizer(ctx, levels, brightness, owner, now);
            return send_response(fd, request.id, 1,
                                 ctx->visualizer_active
                                     ? "{\"visualizer_active\":true}"
                                     : "{\"visualizer_active\":false}",
                                 NULL);
        }
        if (!strcmp(action, "stop")) {
            stop_visualizer(ctx, owner, now);
            return send_response(fd, request.id, 1,
                                 "{\"visualizer_active\":false}", NULL);
        }
        return send_response(fd, request.id, 0, NULL,
                             "unknown visualizer action");
    }

    if (strcmp(request.command, "test") == 0) {
        start_test(ctx, now);
        update_animation(ctx, now);
        return send_response(fd, request.id, 1, "{}", NULL);
    }

    if (strcmp(request.command, "animate") == 0) {
        if (get_arg_profile_field(&request, "profile", &profile) != 0)
            return send_response(fd, request.id, 0, NULL,
                                 "animate requires a valid profile");
        stop_pattern(ctx, NULL, now);
        ctx->state.current = ctx->state.profiles[profile];
        ctx->animation_profile = profile;
        ctx->animation_active = 1;
        ctx->animation_started = now;
        apply_animated(ctx, now);
        persist_state(&ctx->state);
        return send_response(fd, request.id, 1, "{}", NULL);
    }

    if (strcmp(request.command, "set_idle_mode") == 0) {
        char mode[16];
        int previous_idle_mode = ctx->state.idle_mode;
        int previous_auto_off = ctx->state.idle_auto_off_minutes;
        unsigned int auto_off = (unsigned int)previous_auto_off;
        struct json_span auto_off_field;

        if (!request.have_args ||
            json_get_string(request.args, "mode", mode, sizeof(mode)) != 0)
            return send_response(fd, request.id, 0, NULL,
                                 "set_idle_mode requires a mode");
        if (!strcmp(mode, "off"))
            ctx->state.idle_mode = IDLE_MODE_OFF;
        else if (!strcmp(mode, "indicator"))
            ctx->state.idle_mode = IDLE_MODE_INDICATOR;
        else if (!strcmp(mode, "always"))
            ctx->state.idle_mode = IDLE_MODE_ALWAYS;
        else
            return send_response(fd, request.id, 0, NULL,
                                 "idle mode must be off, indicator or always");
        if (json_object_find(request.args, "auto_off_minutes",
                             &auto_off_field) == 1 &&
            (get_arg_unsigned(&request, "auto_off_minutes", &auto_off, 60U) != 0 ||
             !idle_auto_off_minutes_valid(auto_off))) {
            ctx->state.idle_mode = previous_idle_mode;
            return send_response(fd, request.id, 0, NULL,
                                 "auto_off_minutes must be 0, 5, 10, 30 or 60");
        }
        ctx->state.idle_auto_off_minutes = (int)auto_off;
        /*
         * Persist before reporting success.  If the state cannot be saved,
         * revert the in-memory mode so the daemon keeps the idle behaviour it
         * will actually restore on the next boot -- reporting success left the
         * owner believing the mode had stuck when the next restart dropped it.
         */
        if (persist_state(&ctx->state) != 0) {
            ctx->state.idle_mode = previous_idle_mode;
            ctx->state.idle_auto_off_minutes = previous_auto_off;
            return send_response(fd, request.id, 0, NULL,
                                 "cannot persist idle mode");
        }
        if (!ctx->visualizer_active && !ctx->animation_active &&
            !ctx->pattern_active && !ctx->test_active && !ctx->meter_active &&
            !ctx->startup_animation_active)
            apply_base_state(ctx, now);
        return send_response(fd, request.id, 1, "{\"idle_mode\":true}", NULL);
    }

    if (strcmp(request.command, "sleep_light") == 0) {
        char mode[16];
        unsigned long value;
        unsigned int new_brightness = ctx->state.sleep_brightness;
        unsigned int new_period = ctx->state.sleep_period_ms;
        int new_timer = ctx->state.sleep_timer_minutes;
        int new_restore = ctx->state.sleep_restore_on_boot;
        int new_mode;
        struct json_span span;

        if (!request.have_args ||
            json_get_string(request.args, "mode", mode, sizeof(mode)) != 0)
            return send_response(fd, request.id, 0, NULL,
                                 "sleep_light requires a mode");
        if (!strcmp(mode, "off"))
            new_mode = SLEEP_MODE_OFF;
        else if (!strcmp(mode, "solid"))
            new_mode = SLEEP_MODE_SOLID;
        else if (!strcmp(mode, "pulse"))
            new_mode = SLEEP_MODE_PULSE;
        else
            return send_response(fd, request.id, 0, NULL,
                                 "sleep_light mode must be off, solid or pulse");
        /*
         * Optional fields: when present they must parse and be in range.  A
         * malformed or out-of-range value is rejected rather than clamped or
         * silently ignored, so the caller learns the request was not honoured.
         */
        if (json_object_find(request.args, "brightness", &span) == 1) {
            if (json_get_unsigned(request.args, "brightness", &value) != 0 ||
                value > SLEEP_BRIGHTNESS_MAX)
                return send_response(fd, request.id, 0, NULL,
                                     "sleep_light brightness must be 0..20");
            new_brightness = (unsigned int)value;
        }
        if (json_object_find(request.args, "period_ms", &span) == 1) {
            if (json_get_unsigned(request.args, "period_ms", &value) != 0 ||
                value < SLEEP_PERIOD_MIN_MS || value > SLEEP_PERIOD_MAX_MS)
                return send_response(fd, request.id, 0, NULL,
                                     "sleep_light period_ms must be 3000..15000");
            new_period = (unsigned int)value;
        }
        if (json_object_find(request.args, "timer_minutes", &span) == 1) {
            if (json_get_unsigned(request.args, "timer_minutes", &value) != 0 ||
                value > (unsigned long)SLEEP_TIMER_MAX_MINUTES)
                return send_response(fd, request.id, 0, NULL,
                                     "sleep_light timer_minutes must be 0..720");
            new_timer = (int)value;
        }
        if (json_object_find(request.args, "restore_on_boot", &span) == 1 &&
            json_get_boolean(request.args, "restore_on_boot", &new_restore) != 0)
            return send_response(fd, request.id, 0, NULL,
                                 "sleep_light restore_on_boot must be true or false");

        {
            struct led_state previous = ctx->state;
            int previous_sleep_active = ctx->sleep_active;
            double previous_sleep_expires = ctx->sleep_expires;
            double previous_sleep_started = ctx->sleep_started;

            ctx->state.sleep_mode = new_mode;
            ctx->state.sleep_brightness = new_brightness;
            ctx->state.sleep_period_ms = new_period;
            ctx->state.sleep_timer_minutes = new_timer;
            ctx->state.sleep_restore_on_boot = new_restore ? 1 : 0;
            if (new_mode == SLEEP_MODE_OFF) {
                ctx->sleep_active = 0;
                ctx->sleep_expires = 0.0;
            } else {
                /* A fresh activation restarts the absolute pulse phase; a
                   pre-emption/resume does not (that is handled by the base
                   layer redrawing from the same start time). */
                if (!ctx->sleep_active)
                    ctx->sleep_started = now;
                ctx->sleep_active = 1;
                ctx->sleep_expires = new_timer > 0
                                   ? now + (double)new_timer * 60.0 : 0.0;
            }
            /*
             * Persist before reporting success.  If the state cannot be saved,
             * revert the in-memory change so the daemon keeps the settings it
             * will actually restore on the next boot -- reporting success left
             * the owner believing a setting (e.g. restore_on_boot) had stuck
             * when the next restart silently dropped it.
             */
            if (persist_state(&ctx->state) != 0) {
                ctx->state = previous;
                ctx->sleep_active = previous_sleep_active;
                ctx->sleep_expires = previous_sleep_expires;
                ctx->sleep_started = previous_sleep_started;
                return send_response(fd, request.id, 0, NULL,
                                     "cannot persist sleep light state");
            }
        }
        if (!ctx->visualizer_active && !ctx->animation_active &&
            !ctx->pattern_active && !ctx->test_active && !ctx->meter_active &&
            !ctx->startup_animation_active)
            apply_base_layer(ctx, now);
        return send_response(fd, request.id, 1,
                             new_mode == SLEEP_MODE_OFF
                                 ? "{\"sleep_light\":\"off\"}"
                                 : "{\"sleep_light\":\"active\"}",
                             NULL);
    }

    if (strcmp(request.command, "ambient") == 0) {
        char action[16], id[AMBIENT_ID_MAX + 8], effect[16];
        unsigned int seconds = 0, slot = AMBIENT_SLOTS, i;
        int was_visible = ambient_visible(ctx);

        if (!request.have_args ||
            json_get_string(request.args, "action", action, sizeof(action)) != 0)
            return send_response(fd, request.id, 0, NULL,
                                 "ambient requires an action");
        if (!strcmp(action, "clear_all")) {
            for (i = 0; i < AMBIENT_SLOTS; i++)
                ctx->ambient[i].id[0] = '\0';
        } else {
            if (json_get_string(request.args, "id", id, sizeof(id)) != 0 ||
                !ambient_id_valid(id))
                return send_response(fd, request.id, 0, NULL,
                                     "ambient id must be 1-15 of a-z, 0-9, _ or -");
            for (i = 0; i < AMBIENT_SLOTS; i++)
                if (!strcmp(ctx->ambient[i].id, id))
                    slot = i;
            if (!strcmp(action, "clear")) {
                if (slot < AMBIENT_SLOTS)
                    ctx->ambient[slot].id[0] = '\0';
            } else if (!strcmp(action, "set")) {
                brightness = AMBIENT_BRIGHTNESS_DEFAULT;
                strcpy(effect, "solid");
                if (get_arg_unsigned(&request, "r", &r, 255) != 0 ||
                    get_arg_unsigned(&request, "g", &g, 255) != 0 ||
                    get_arg_unsigned(&request, "b", &b, 255) != 0)
                    return send_response(fd, request.id, 0, NULL,
                                         "ambient r, g and b must be 0-255");
                if (json_object_has(request.args, "brightness") &&
                    (get_arg_unsigned(&request, "brightness", &brightness, 100) != 0 ||
                     brightness < 1U))
                    return send_response(fd, request.id, 0, NULL,
                                         "ambient brightness must be 1-100");
                if (json_object_has(request.args, "seconds") &&
                    get_arg_unsigned(&request, "seconds", &seconds,
                                     AMBIENT_SECONDS_MAX) != 0)
                    return send_response(fd, request.id, 0, NULL,
                                         "ambient seconds must be 0-86400");
                if (json_object_has(request.args, "effect") &&
                    (json_get_string(request.args, "effect", effect,
                                     sizeof(effect)) != 0 ||
                     (strcmp(effect, "solid") && strcmp(effect, "breathe"))))
                    return send_response(fd, request.id, 0, NULL,
                                         "ambient effect must be solid or breathe");
                if (slot == AMBIENT_SLOTS)
                    for (i = 0; i < AMBIENT_SLOTS && slot == AMBIENT_SLOTS; i++)
                        if (!ctx->ambient[i].id[0])
                            slot = i;
                if (slot == AMBIENT_SLOTS)
                    return send_response(fd, request.id, 0, NULL,
                                         "ambient already shows 4 glances; clear one first");
                if (!ambient_count(ctx))
                    ctx->ambient_started = now;
                /* ambient_id_valid() bounded id below AMBIENT_ID_MAX. */
                memcpy(ctx->ambient[slot].id, id, strlen(id) + 1U);
                ctx->ambient[slot].colour = (struct led_rgb){r, g, b};
                ctx->ambient[slot].brightness = brightness;
                ctx->ambient[slot].breathe = !strcmp(effect, "breathe");
                ctx->ambient[slot].expires = seconds ? now + (double)seconds : 0.0;
            } else {
                return send_response(fd, request.id, 0, NULL,
                                     "ambient action must be set, clear or clear_all");
            }
        }
        if ((was_visible || ambient_visible(ctx)) &&
            !ctx->startup_animation_active && base_layer_visible(ctx))
            apply_base_state(ctx, now);
        data[0] = '{';
        {
            int n = ambient_json(ctx, now, data + 1, sizeof(data) - 2);

            if (n < 0)
                return send_response(fd, request.id, 0, NULL,
                                     "ambient reply too long");
            data[1 + n] = '}';
            data[2 + n] = '\0';
        }
        return send_response(fd, request.id, 1, data, NULL);
    }

    if (strcmp(request.command, "sunrise") == 0) {
        char action[16];
        unsigned int seconds = 0;

        if (!request.have_args ||
            json_get_string(request.args, "action", action, sizeof(action)) != 0)
            return send_response(fd, request.id, 0, NULL,
                                 "sunrise requires an action");
        if (!strcmp(action, "start")) {
            if (get_arg_unsigned(&request, "seconds", &seconds,
                                 SUNRISE_SECONDS_MAX) != 0 ||
                seconds < SUNRISE_SECONDS_MIN)
                return send_response(fd, request.id, 0, NULL,
                                     "sunrise seconds out of range");
            ctx->sunrise_active = 1;
            ctx->sunrise_started = now;
            ctx->sunrise_seconds = (double)seconds;
            ctx->sunrise_settled = 0;
            apply_base_layer(ctx, now);
            return send_response(fd, request.id, 1,
                                 "{\"sunrise\":\"active\"}", NULL);
        }
        if (!strcmp(action, "stop")) {
            ctx->sunrise_active = 0;
            ctx->sunrise_settled = 0;
            apply_base_layer(ctx, now);
            return send_response(fd, request.id, 1,
                                 "{\"sunrise\":\"off\"}", NULL);
        }
        return send_response(fd, request.id, 0, NULL,
                             "sunrise action must be start or stop");
    }

    return send_response(fd, request.id, 0, NULL, "unknown command");
}

static void close_client(struct client *client)
{
    if (client->fd >= 0)
        close(client->fd);
    client->fd = -1;
    client->length = 0;
}

static void process_client_input(struct daemon_context *ctx,
                                 struct client *client)
{
    char *newline;
    size_t line_length;

    for (;;) {
        newline = memchr(client->input, '\n', client->length);
        if (newline == NULL)
            return;
        line_length = (size_t)(newline - client->input);
        if (line_length > 0 && client->input[line_length - 1] == '\r')
            line_length--;
        client->input[line_length] = '\0';
        if (handle_request(ctx, client->fd, client->input) != 0) {
            close_client(client);
            return;
        }
        line_length = (size_t)(newline - client->input) + 1;
        client->length -= line_length;
        memmove(client->input, client->input + line_length, client->length);
    }
}

static void receive_client(struct daemon_context *ctx, struct client *client)
{
    for (;;) {
        ssize_t n;
        if (client->length >= LE_ADAPTER_MSG_MAX) {
            send_response(client->fd, 0, 0, NULL, "message too large");
            close_client(client);
            return;
        }
        n = recv(client->fd, client->input + client->length,
                 LE_ADAPTER_MSG_MAX - client->length, 0);
        if (n > 0) {
            client->length += (size_t)n;
            process_client_input(ctx, client);
            if (client->fd < 0)
                return;
            continue;
        }
        if (n == 0) {
            close_client(client);
            return;
        }
        if (errno == EINTR)
            continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK)
            return;
        close_client(client);
        return;
    }
}

static int set_nonblocking(int fd)
{
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0)
        return -1;
    return 0;
}

static void accept_clients(struct daemon_context *ctx)
{
    for (;;) {
        int fd;
        int slot = -1;
        size_t i;
        fd = accept(ctx->listen_fd, NULL, NULL);
        if (fd < 0) {
            if (errno == EINTR)
                continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK)
                return;
            le_log_warn( "accept failed: %s", strerror(errno));
            return;
        }
        for (i = 0; i < MAX_CLIENTS; i++) {
            if (ctx->clients[i].fd < 0) {
                slot = (int)i;
                break;
            }
        }
        if (slot < 0) {
            close(fd);
            continue;
        }
        if (set_nonblocking(fd) != 0) {
            close(fd);
            continue;
        }
        ctx->clients[slot].fd = fd;
        ctx->clients[slot].length = 0;
    }
}

static int mkdir_p(const char *path)
{
    char copy[MAX_PATH];
    char *p;
    size_t length;

    length = strlen(path);
    if (length == 0 || length >= sizeof(copy))
        return -1;
    memcpy(copy, path, length + 1);
    for (p = copy + 1; *p != '\0'; p++) {
        if (*p == '/') {
            *p = '\0';
            if (mkdir(copy, 0755) != 0 && errno != EEXIST)
                return -1;
            *p = '/';
        }
    }
    if (mkdir(copy, 0755) != 0 && errno != EEXIST)
        return -1;
    return 0;
}

static int make_listener(const char *path)
{
    struct sockaddr_un address;
    struct stat st;
    int fd;

    if (strlen(path) >= sizeof(address.sun_path)) {
        le_log_error( "socket path is too long");
        return -1;
    }
    if (lstat(path, &st) == 0) {
        if (!S_ISSOCK(st.st_mode)) {
            le_log_error( "refusing to unlink non-socket %s", path);
            return -1;
        }
        if (unlink(path) != 0) {
            le_log_error( "cannot unlink stale socket %s: %s", path,
                        strerror(errno));
            return -1;
        }
    } else if (errno != ENOENT) {
        le_log_error( "cannot inspect socket %s: %s", path,
                    strerror(errno));
        return -1;
    }

    fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0)
        return -1;
    memset(&address, 0, sizeof(address));
    address.sun_family = AF_UNIX;
    memcpy(address.sun_path, path, strlen(path) + 1);
    if (bind(fd, (struct sockaddr *)&address, sizeof(address)) != 0 ||
        listen(fd, LED_LISTEN_BACKLOG) != 0 || chmod(path, 0660) != 0 ||
        set_nonblocking(fd) != 0) {
        le_log_error( "cannot create LED socket %s: %s", path,
                    strerror(errno));
        close(fd);
        unlink(path);
        return -1;
    }
    return fd;
}

static int daemonize_process(void)
{
    pid_t pid;
    int null_fd;

    pid = fork();
    if (pid < 0)
        return -1;
    if (pid > 0)
        _exit(0);
    if (setsid() < 0)
        return -1;
    pid = fork();
    if (pid < 0)
        return -1;
    if (pid > 0)
        _exit(0);
    umask(027);
    if (chdir("/") != 0)
        return -1;
    null_fd = open("/dev/null", O_RDWR);
    if (null_fd < 0)
        return -1;
    dup2(null_fd, STDIN_FILENO);
    dup2(null_fd, STDOUT_FILENO);
    dup2(null_fd, STDERR_FILENO);
    if (null_fd > STDERR_FILENO)
        close(null_fd);
    return 0;
}

static void usage(const char *program)
{
    fprintf(stderr, "usage: %s [--socket PATH] [--mic-socket PATH] [--foreground] [--stub] [--startup-animation] [--startup-ready PATH]\n",
            program);
}

int main(int argc, char **argv)
{
    struct daemon_context ctx;
    struct sigaction action;
    int force_stub = 0;
    int startup_animation_requested = 0;
    int mic_socket_given = 0;
    int i;

    memset(&ctx, 0, sizeof(ctx));
    ctx.visualizer_enabled = 1;
    le_calm_init(&ctx.calm);
    ctx.listen_fd = -1;
    strncpy(ctx.socket_path, LE_ADAPTER_LED_SOCK,
            sizeof(ctx.socket_path) - 1);
    strncpy(ctx.startup_ready_path, STARTUP_READY_PATH,
            sizeof(ctx.startup_ready_path) - 1);
    for (i = 0; i < MAX_CLIENTS; i++)
        ctx.clients[i].fd = -1;
    le_log_init("ledd", argc, argv);

    for (i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--foreground") == 0) {
            ctx.foreground = 1;
        } else if (strcmp(argv[i], "--stub") == 0) {
            force_stub = 1;
        } else if (strcmp(argv[i], "--startup-animation") == 0) {
            startup_animation_requested = 1;
        } else if (strcmp(argv[i], "--startup-ready") == 0 && i + 1 < argc) {
            i++;
            if (argv[i][0] == '\0' || strlen(argv[i]) >= sizeof(ctx.startup_ready_path)) {
                usage(argv[0]);
                return EXIT_FAILURE;
            }
            strncpy(ctx.startup_ready_path, argv[i],
                    sizeof(ctx.startup_ready_path) - 1);
            ctx.startup_ready_path[sizeof(ctx.startup_ready_path) - 1] = '\0';
        } else if (strcmp(argv[i], "--mic-socket") == 0 && i + 1 < argc) {
            i++;
            if (strlen(argv[i]) >= sizeof(ctx.mic_socket)) {
                usage(argv[0]);
                return EXIT_FAILURE;
            }
            strncpy(ctx.mic_socket, argv[i], sizeof(ctx.mic_socket) - 1);
            mic_socket_given = 1;
        } else if (strcmp(argv[i], "--socket") == 0 && i + 1 < argc) {
            i++;
            if (strlen(argv[i]) >= sizeof(ctx.socket_path)) {
                usage(argv[0]);
                return EXIT_FAILURE;
            }
            strncpy(ctx.socket_path, argv[i], sizeof(ctx.socket_path) - 1);
        } else if (strcmp(argv[i], "--verbose") == 0 || strcmp(argv[i], "--debug") == 0 ||
                   strcmp(argv[i], "--quiet") == 0 || strcmp(argv[i], "--syslog") == 0) {
            /* handled by le_log_init */
        } else {
            usage(argv[0]);
            return EXIT_FAILURE;
        }
    }

    /* The device's own ledd asks micd; a test ledd only when told to. */
    if (!mic_socket_given && strcmp(ctx.socket_path, LE_ADAPTER_LED_SOCK) == 0)
        strncpy(ctx.mic_socket, LE_ADAPTER_MIC_SOCK,
                sizeof(ctx.mic_socket) - 1);
    if (mkdir_p("/run/libreecho") != 0 && strcmp(ctx.socket_path,
                                                   LE_ADAPTER_LED_SOCK) == 0) {
        le_log_error( "cannot create /run/libreecho: %s",
                    strerror(errno));
        return EXIT_FAILURE;
    }
    if (strcmp(ctx.socket_path, LE_ADAPTER_LED_SOCK) != 0) {
        char parent[MAX_PATH];
        char *slash;
        strncpy(parent, ctx.socket_path, sizeof(parent) - 1);
        parent[sizeof(parent) - 1] = '\0';
        slash = strrchr(parent, '/');
        if (slash != NULL && slash != parent) {
            *slash = '\0';
            if (mkdir_p(parent) != 0) {
                le_log_error( "cannot create socket directory %s: %s",
                            parent, strerror(errno));
                return EXIT_FAILURE;
            }
        }
    }

    default_state(&ctx.state);
    load_state(&ctx.state);
    finish_idle_policy_upgrade(&ctx.state);
    dnd_migrate(&ctx.state);
    dnd_tick(&ctx, monotonic_seconds(), 1);
    /* Sleep light persists its settings but starts off unless the owner
       explicitly opted into restoring it.  Boot diagnostics remain higher
       priority: the base layer is the lowest owner. */
    if (ctx.state.sleep_restore_on_boot &&
        ctx.state.sleep_mode != SLEEP_MODE_OFF) {
        ctx.sleep_active = 1;
        ctx.sleep_started = monotonic_seconds();
        ctx.sleep_expires = ctx.state.sleep_timer_minutes > 0
                          ? ctx.sleep_started +
                            (double)ctx.state.sleep_timer_minutes * 60.0 : 0.0;
    }
    /*
     * Do not overwrite the restored ring colour with the boot profile.
     *
     * The two mean different things: "boot" is what shows while the device
     * starts, "current" is the resting state the owner chose.  Assigning
     * boot over current discarded the setting that had just been loaded, so
     * a ring deliberately turned down to 0% came back at the boot profile's
     * brightness after every restart -- the saved value was read from disk
     * and thrown away on the next line.
     *
     * The startup animation below still uses the boot profile for the boot
     * display; stop_startup_animation() then applies "current", which now
     * really is the owner's setting.
     */
    hardware_detect(&ctx.hw, force_stub);
    if (hardware_claim(&ctx.hw) != 0)
        return EXIT_FAILURE;
    apply_base_state(&ctx, monotonic_seconds());
    if (startup_animation_requested && !path_is_file(ctx.startup_ready_path)) {
        ctx.startup_animation_active = 1;
        ctx.startup_animation_started = monotonic_seconds();
        ctx.startup_animation_next_frame = ctx.startup_animation_started;
        apply_startup_animation(&ctx, ctx.startup_animation_started);
        le_log_info("green startup animation started");
    }

    if (!ctx.foreground && daemonize_process() != 0) {
        le_log_error( "daemonization failed: %s", strerror(errno));
        return EXIT_FAILURE;
    }

    ctx.listen_fd = make_listener(ctx.socket_path);
    if (ctx.listen_fd < 0)
        return EXIT_FAILURE;

    memset(&action, 0, sizeof(action));
    action.sa_handler = on_signal;
    sigemptyset(&action.sa_mask);
    sigaction(SIGTERM, &action, NULL);
    sigaction(SIGINT, &action, NULL);
    signal(SIGPIPE, SIG_IGN);

    le_log_info( "LED daemon listening on %s", ctx.socket_path);
    while (!stop_requested) {
        struct pollfd fds[1 + MAX_CLIENTS];
        int slots[1 + MAX_CLIENTS];
        nfds_t nfds = 1;
        int timeout = -1;
        int poll_result;
        double now = monotonic_seconds();
        size_t j;

        dnd_tick(&ctx, now, 0);
        idle_auto_off_tick(&ctx, now);
        output_settle_tick(&ctx, now);
        fds[0].fd = ctx.listen_fd;
        fds[0].events = POLLIN;
        fds[0].revents = 0;
        slots[0] = -1;
        if (ctx.startup_animation_active)
            timeout = STARTUP_FRAME_MS;
        else if (ctx.test_active || ctx.animation_active || ctx.pattern_active ||
                 ctx.visualizer_active || ctx.meter_active || ctx.timer_active)
            timeout = FRAME_MS;
        else if (base_pulsing(&ctx))
            timeout = FRAME_MS;
        else if (ctx.sleep_active && ctx.sleep_expires > 0.0) {
            double remaining = (ctx.sleep_expires - now) * 1000.0;
            timeout = remaining <= 1.0 ? 1 : (int)remaining;
        } else if (ctx.sleep_persist_pending) {
            /* Wake for the owed sleep-state write instead of blocking. */
            double remaining = (ctx.sleep_persist_next - now) * 1000.0;
            timeout = remaining <= 1.0 ? 1 : (int)remaining;
        }
        {
            int ambient_wait = ambient_timeout(&ctx, now);

            if (ambient_wait >= 0 && (timeout < 0 || ambient_wait < timeout))
                timeout = ambient_wait;
        }
        {
            int room_wait = room_light_timeout(&ctx, now);

            if (room_wait >= 0 && (timeout < 0 || room_wait < timeout))
                timeout = room_wait;
        }
        {
            int dnd_wait = dnd_timeout(&ctx, now);

            if (timeout < 0 || dnd_wait < timeout)
                timeout = dnd_wait;
        }
        if (ctx.mic_socket[0]) {
            int follow_wait = ctx.follow_level > 0.0
                ? FRAME_MS
                : (int)((ctx.follow_next_poll - now) * 1000.0) + 1;

            if (follow_wait < 1)
                follow_wait = 1;
            if (timeout < 0 || follow_wait < timeout)
                timeout = follow_wait;
        }
        {
            int flush_timeout = output_flush_timeout(&ctx, now);
            int settle_timeout = output_settle_timeout(&ctx, now);
            int auto_off_timeout = idle_auto_off_timeout(&ctx, now);
            if (flush_timeout >= 0 && (timeout < 0 || flush_timeout < timeout))
                timeout = flush_timeout;
            if (settle_timeout >= 0 &&
                (timeout < 0 || settle_timeout < timeout))
                timeout = settle_timeout;
            if (auto_off_timeout >= 0 &&
                (timeout < 0 || auto_off_timeout < timeout))
                timeout = auto_off_timeout;
            {
                int sunrise_wait = sunrise_timeout(&ctx, now);

                if (sunrise_wait >= 0 && (timeout < 0 || sunrise_wait < timeout))
                    timeout = sunrise_wait;
            }
        }

        for (j = 0; j < MAX_CLIENTS; j++) {
            if (ctx.clients[j].fd >= 0) {
                fds[nfds].fd = ctx.clients[j].fd;
                fds[nfds].events = POLLIN;
                fds[nfds].revents = 0;
                slots[nfds] = (int)j;
                nfds++;
            }
        }

        poll_result = poll(fds, nfds, timeout);
        if (poll_result < 0) {
            if (errno == EINTR)
                continue;
            le_log_error( "poll failed: %s", strerror(errno));
            break;
        }
        if (fds[0].revents & POLLIN)
            accept_clients(&ctx);
        for (j = 1; j < nfds; j++) {
            int slot = slots[j];
            if (slot >= 0 && ctx.clients[slot].fd >= 0 &&
                (fds[j].revents & (POLLIN | POLLERR | POLLHUP | POLLNVAL)))
                receive_client(&ctx, &ctx.clients[slot]);
        }
        now = monotonic_seconds();
        if (ctx.startup_animation_active || ctx.test_active ||
            ctx.animation_active || ctx.pattern_active ||
            ctx.visualizer_active || ctx.meter_active || ctx.timer_active || base_pulsing(&ctx))
            update_animation(&ctx, now);
        sleep_tick(&ctx, now);
        sunrise_tick(&ctx, now);
        dnd_tick(&ctx, now, 0);
        follow_poll(&ctx, now);
        (void)follow_render(&ctx, now);
        room_light_tick(&ctx, now);
        (void)output_flush(&ctx, monotonic_seconds(), 0);
    }

    for (i = 0; i < MAX_CLIENTS; i++)
        close_client(&ctx.clients[i]);
    hardware_apply(&ctx, &(struct colour){0, 0, 0, 0});
    (void)output_flush(&ctx, monotonic_seconds(), 1);
    if (ctx.listen_fd >= 0)
        close(ctx.listen_fd);
    unlink(ctx.socket_path);
    le_log_info( "LED daemon stopped");
    return EXIT_SUCCESS;
}
