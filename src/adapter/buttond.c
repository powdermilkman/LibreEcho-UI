#define _POSIX_C_SOURCE 200809L

/*
 * LibreEcho physical button daemon.
 *
 * The device carries volume-up, volume-down and microphone-mute buttons on
 * the top face.  The kernel exposes them through evdev (CONFIG_KEYBOARD_GPIO
 * and CONFIG_KEYBOARD_MTK are both enabled, and libreecho-init creates the
 * /dev/input/event* nodes), but nothing in userspace ever opened them, so
 * the buttons did nothing at all: /api/v1/buttons stored an action name and
 * no code read it back.
 *
 * This daemon is a client only.  It translates key events into audiod calls
 * and asks ledd to draw the resulting level on the ring, so a press produces
 * both an audible change and visible feedback.
 */

#include "adapter.h"
#include "buttond_timing.h"
#include "buttond_gesture.h"

#include "../json.h"
#include "../log.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <poll.h>
#include <signal.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#define INPUT_DIR "/dev/input"
#define MAX_DEVICES 8
#ifndef LE_BUTTOND_CONFIG
#define LE_BUTTOND_CONFIG "/data/libreecho/config/web-config.json"
#endif
#define CONNECT_TIMEOUT_MS 400
#define TIMER_SOCK_PATH "/run/libreecho/timer.sock"
#define PRIVACY_POLL_MS 100
#define METER_OWNER "buttons"

#ifndef BUTTOND_PRIVACY_STATE_PATH
#define BUTTOND_PRIVACY_STATE_PATH "/sys/devices/platform/amz_privacy/privacy_state"
/*
 * The kernel's mute lamp control (LibreEcho-Linux: mute_lamp in the
 * amz_privacy driver). Optional: an image built without it, or a kernel where
 * the physical latch owns the lamp, leaves the ring as the only indicator.
 */
#ifndef BUTTOND_MUTE_LAMP_PATH
#define BUTTOND_MUTE_LAMP_PATH "/sys/devices/platform/amz_privacy/mute_lamp"
#endif
#endif
#ifndef BUTTOND_PRIVACY_STATE_FALLBACK_PATH
#define BUTTOND_PRIVACY_STATE_FALLBACK_PATH "/sys/devices/platform/amz-privacy/privacy_state"
#endif


/* Hold-to-repeat.  gpio-keys does not enable autorepeat by default, so the
   repeat is generated here rather than relying on EV_KEY value 2. */
#define REPEAT_DELAY_MS 400
#define REPEAT_INTERVAL_MS 150

#define DEFAULT_STEP 5
#define DEFAULT_HOLD_MS 1500

/*
 * How long the action button has to be held to count as a long press (#372).
 * Only consulted when a long-press action is configured: otherwise the button
 * acts on the press itself, as it always has, with no added delay. The main
 * loop wakes at least every PRIVACY_POLL_MS, so the long action fires within
 * that of the threshold while the button is still held.
 */
#ifndef ACTION_LONG_PRESS_MS
#define ACTION_LONG_PRESS_MS 800
#endif

/* The input nodes are created by libreecho-init before the services start,
   but nothing guarantees that ordering, and a device can disappear if its
   driver is unbound.  Rescan rather than exiting, so a late-appearing button
   is still picked up without an operator having to restart the daemon. */
#define RESCAN_INTERVAL_MS 5000
/*
 * An attribute that is not there yet is probed again on this cadence: the mute
 * lamp belongs to the privacy driver, which can bind after buttond starts.
 * Latching "unsupported" on the first miss would describe an image that has the
 * control as lacking it until the daemon was restarted. Overridable so a host
 * test does not have to wait it out.
 */
#ifndef LAMP_PROBE_RETRY_MS
#define LAMP_PROBE_RETRY_MS 30000
#endif
/* Overridable so a host test can read the record the daemon publishes. */
#ifndef STATUS_PATH
#define STATUS_PATH "/run/libreecho/buttond-status"
#endif
/* The Home Assistant satellite's status and local control socket (#404). */
#define ESPHOME_STATUS_PATH "/run/libreecho/esphome-status.json"
#define ESPHOME_CONTROL_PATH "/run/libreecho/esphome-control.sock"
/* The Sendspin companion (sendspind) control socket. */
#define LE_SENDSPIN_CONTROL_SOCK "/run/libreecho/sendspin.sock"
#ifndef STATUS_TMP_PATH
#define STATUS_TMP_PATH "/run/libreecho/buttond-status.tmp"
#endif

#define BITS_PER_LONG (8 * (int)sizeof(long))
#define NBITS(x) (((x) - 1) / BITS_PER_LONG + 1)
#define TEST_BIT(bit, array) \
    (((array)[(bit) / BITS_PER_LONG] >> ((bit) % BITS_PER_LONG)) & 1UL)

struct device {
    int fd;
    char name[64];
    char path[286];
    int volume_capable;
    int mute_capable;
    int action_capable;
};

struct context {
    const char *audio_sock;
    const char *led_sock;
    const char *esphome_status;   /* NULL: no voice satellite to cancel */
    const char *esphome_control;
    const char *wake_sock;       /* waked: "listen" starts a voice turn (#372) */
    const char *radio_sock;      /* radiod: pause/resume for play/pause */
    const char *sendspin_sock;   /* sendspind: Music Assistant transport */
    /* Where press/long/double gestures are reported; NULL reports nothing. */
    const char *event_sock;
    struct button_gestures gestures;
    struct device devices[MAX_DEVICES];
    size_t device_count;
    int volume;          /* cached; -1 when unknown */
    int muted;           /* cached; -1 when unknown */
    int privacy_state;   /* last kernel-owned privacy latch state; -1 unknown */
    int privacy_state_seen;
    /*
     * The observed latch, published to the UI. Separate from privacy_state,
     * which is the synchronization anchor and only advances once audiod has
     * been told: if it were the published value, a failed sync would either
     * report a stale lamp or lose the retry.
     */
    int privacy_observed;
    /* 1 when the kernel lamp control accepted a write, 0 when it is absent or
       refused, -1 before it has been tried. Drives the reported capability. */
    int lamp_supported;
    int lamp_warned;
    /* When a failed probe may be tried again, on the monotonic clock; 0 when the
       probe has settled -- a write the kernel accepted, or one it will never
       take. An attribute that is absent is not settled: its driver can bind
       after this daemon starts. */
    long long lamp_retry_at_ms;
    unsigned int step;
    unsigned int hold_ms;
    unsigned int brightness;
    int held_key;        /* key code being held, 0 when idle */
    int rescan_requested;
    size_t logged_device_count;  /* last count announced, so a steady state stays quiet */
    int indicated_mute;
    int indicator_warned;          /* mute state the ring is currently showing; -1 unknown */
    int audio_poll_warned;       /* so an unreachable audiod is reported once, not every tick */
    int tones;                   /* press cues; read from the web config, on by default */
    char action[24];             /* what the action button does, by its saved name */
    /*
     * The sounds the action button rotates through, as a comma-separated list
     * of names in the order they play. Curated in the UI, so a press walks
     * only the sounds that are switched on rather than everything shipped.
     * Empty means the button is silent -- which is a choice, not a fault, and
     * is logged as such.
     */
    char action_sounds[192];
    unsigned int action_index;   /* where the rotation has got to */
    /*
     * What a long press does (#372): one of the action names above, or "same"
     * (the default), which keeps the old behaviour -- the button acts as soon
     * as it is pressed, however long it is held.
     */
    char action_long[24];
    long long action_long_at_ms; /* when a held press becomes long; 0 when none is pending */
    int action_long_fired;       /* the long action ran for the press still held */
    /*
     * What play/pause last paused, so the next press can resume it. Radio is
     * resumed through radiod.
     */
    int paused_source;           /* PAUSED_NONE, PAUSED_RADIO or PAUSED_SENDSPIN */
    unsigned int action_brightness;
    unsigned int mute_brightness;   /* the ring that accompanies mute; the lamp itself has no PWM */
    int volume_capable;
    int mute_capable;
    int action_capable;
    long long next_repeat_ms;
    /*
     * Knock commands: with knock_commands set in the web config, buttond
     * holds a waked event subscription, turns waked's knock detector on and
     * acts on knock_detected (see knock_event()).
     */
    const char *timer_sock;      /* timerd: dismiss_all for a knock */
    int knock_enabled;           /* from the web config */
    /* "sound_events" in the web config: waked's smoke alarm detector is
       switched on and its T3 events go to Home Assistant's sound event
       entity, beside soundd's classifier. */
    int smoke_enabled;
    int knock_sent, smoke_sent;  /* what waked was last told */
    int knock_fd;                /* waked subscription; -1 when closed */
    int knock_ready;             /* the subscribe reply has been read */
    char knock_rx[1024];
    size_t knock_rx_n;
    long long knock_retry_ms;
};

static volatile sig_atomic_t stop_requested;
static void write_capability_status(const struct context *ctx);

static void on_signal(int signo)
{
    (void)signo;
    stop_requested = 1;
}

static long long monotonic_ms(void)
{
    struct timespec ts;

    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
        return 0;
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static unsigned int environment_unsigned(const char *name, unsigned int fallback,
                                         unsigned int minimum,
                                         unsigned int maximum)
{
    const char *value = getenv(name);
    char *end;
    unsigned long parsed;

    if (!value || !value[0])
        return fallback;
    errno = 0;
    parsed = strtoul(value, &end, 10);
    if (errno || *end || parsed < minimum || parsed > maximum)
        return fallback;
    return (unsigned int)parsed;
}

/* ---------------------------- Device discovery -------------------------- */

static void recompute_capabilities(struct context *ctx)
{
    size_t i;

    ctx->volume_capable = 0;
    ctx->mute_capable = 0;
    ctx->action_capable = 0;
    for (i = 0; i < ctx->device_count; i++) {
        ctx->volume_capable |= ctx->devices[i].volume_capable;
        ctx->mute_capable |= ctx->devices[i].mute_capable;
        ctx->action_capable |= ctx->devices[i].action_capable;
    }
}

static int device_path_watched(const struct context *ctx, const char *path)
{
    size_t i;

    for (i = 0; i < ctx->device_count; i++)
        if (!strcmp(ctx->devices[i].path, path))
            return 1;
    return 0;
}

static int device_is_interesting(int fd, char *name, size_t name_size,
                                 int *volume_capable, int *mute_capable,
                                 int *action_capable)
{
    unsigned long ev_bits[NBITS(EV_MAX)];
    unsigned long key_bits[NBITS(KEY_MAX)];

    memset(ev_bits, 0, sizeof(ev_bits));
    memset(key_bits, 0, sizeof(key_bits));
    if (ioctl(fd, EVIOCGBIT(0, sizeof(ev_bits)), ev_bits) < 0 ||
        !TEST_BIT(EV_KEY, ev_bits))
        return 0;
    if (ioctl(fd, EVIOCGBIT(EV_KEY, sizeof(key_bits)), key_bits) < 0)
        return 0;
    if (!TEST_BIT(KEY_VOLUMEUP, key_bits) &&
        !TEST_BIT(KEY_VOLUMEDOWN, key_bits) &&
        !TEST_BIT(KEY_MUTE, key_bits) &&
        !TEST_BIT(KEY_MICMUTE, key_bits) &&
        !TEST_BIT(KEY_POWER, key_bits) &&
        !TEST_BIT(KEY_HELP, key_bits))
        return 0;
    if (volume_capable)
        *volume_capable = TEST_BIT(KEY_VOLUMEUP, key_bits) ||
                          TEST_BIT(KEY_VOLUMEDOWN, key_bits);
    if (mute_capable)
        *mute_capable = TEST_BIT(KEY_MUTE, key_bits) ||
                        TEST_BIT(KEY_MICMUTE, key_bits) ||
                        TEST_BIT(KEY_POWER, key_bits);
    if (action_capable)
        *action_capable = TEST_BIT(KEY_HELP, key_bits);
    if (ioctl(fd, EVIOCGNAME(name_size), name) < 0)
        snprintf(name, name_size, "unknown");
    name[name_size - 1] = '\0';
    return 1;
}

static void discover(struct context *ctx)
{
    DIR *dir = opendir(INPUT_DIR);
    struct dirent *entry;

    if (!dir) {
        le_log_debug("buttond: unable to open %s: %s", INPUT_DIR,
                     strerror(errno));
        return;
    }
    while ((entry = readdir(dir)) != NULL &&
           ctx->device_count < MAX_DEVICES) {
        char path[286];
        char name[64] = "";
        int fd;
        int volume_capable = 0;
        int mute_capable = 0;
        int action_capable = 0;

        if (strncmp(entry->d_name, "event", 5) != 0)
            continue;
        if (snprintf(path, sizeof(path), "%s/%s", INPUT_DIR, entry->d_name) >=
            (int)sizeof(path))
            continue;
        if (device_path_watched(ctx, path))
            continue;
        fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0) {
            le_log_debug("buttond: %s not readable: %s", path,
                         strerror(errno));
            continue;
        }
        if (!device_is_interesting(fd, name, sizeof(name),
                                   &volume_capable, &mute_capable,
                                   &action_capable)) {
            close(fd);
            continue;
        }
        ctx->devices[ctx->device_count].fd = fd;
        snprintf(ctx->devices[ctx->device_count].name,
                 sizeof(ctx->devices[ctx->device_count].name), "%s", name);
        snprintf(ctx->devices[ctx->device_count].path,
                 sizeof(ctx->devices[ctx->device_count].path), "%s", path);
        ctx->devices[ctx->device_count].volume_capable = volume_capable;
        ctx->devices[ctx->device_count].mute_capable = mute_capable;
        ctx->devices[ctx->device_count].action_capable = action_capable;
        ctx->device_count++;
        le_log_info("buttond: watching %s [%s]", path, name);
    }
    closedir(dir);
    recompute_capabilities(ctx);
    /*
     * The rescan runs every RESCAN_INTERVAL_MS whether or not anything moved,
     * so announcing the count each pass put a line in the ring buffer every
     * five seconds and evicted everything worth reading -- during one
     * microphone investigation the log held 128 entries and almost all of them
     * were this. Say it when it changes, which is the only time it is news.
     */
    if (ctx->device_count != ctx->logged_device_count) {
        le_log_info("buttond: %zu input device(s) with volume or mute keys",
                    ctx->device_count);
        ctx->logged_device_count = ctx->device_count;
    }
    write_capability_status(ctx);
}

static void write_capability_status(const struct context *ctx)
{
    FILE *file;
    int fd;
    int connected = ctx && ctx->device_count > 0;

    if (!ctx)
        return;
    (void)mkdir("/run/libreecho", 0755);
    file = fopen(STATUS_TMP_PATH, "w");
    if (!file)
        return;
    /*
     * privacy_observed is the observed kernel privacy latch, reported so the UI
     * can say whether the mute button's lamp is lit. The latch is the only
     * truthful source for that lamp when software cannot drive it, which is what
     * lamp_control below reports; -1 means "not read yet" or "unreadable",
     * which is not the same as "released" and must not be reported as if it were.
     */
    fprintf(file, "schema=1\nstate=%s\nvolume=%d\nmicrophone_mute=%d\naction=%d\n"
                  "privacy_state=%d\nlamp_control=%d\n",
            connected ? "connected" : "unavailable",
            connected && ctx->volume_capable,
            connected && ctx->mute_capable,
            connected && ctx->action_capable,
            ctx->privacy_observed,
            /*
             * Published as observed: -1 until a write has tested the control (or
             * when it has never been reachable), 1 when the kernel accepted one,
             * 0 when the control is absent or refused. Reporting -1 as 0 would
             * describe an image that has the control as lacking it before
             * anything has tried it, which is what the API's null is for.
             */
            ctx->lamp_supported);
    fflush(file);
    fd = fileno(file);
    if (fd >= 0)
        (void)fsync(fd);
    fclose(file);
    (void)rename(STATUS_TMP_PATH, STATUS_PATH);
}

static void remove_device(struct context *ctx, size_t index)
{
    size_t i;

    close(ctx->devices[index].fd);
    for (i = index + 1; i < ctx->device_count; i++)
        ctx->devices[i - 1] = ctx->devices[i];
    --ctx->device_count;
    recompute_capabilities(ctx);
    ctx->held_key = 0;
    /* A release that can no longer arrive must not turn into a long press. */
    ctx->action_long_at_ms = 0;
    ctx->action_long_fired = 0;
    ctx->rescan_requested = 1;
    write_capability_status(ctx);
}

/* ------------------------------ Adapter calls --------------------------- */

static int audio_call(struct context *ctx, const char *cmd, const char *args,
                      char *out, size_t out_size)
{
    struct le_adapter *adapter;
    int result;

    adapter = le_adapter_connect(ctx->audio_sock, CONNECT_TIMEOUT_MS);
    if (!adapter)
        return LE_ADAPTER_ERR_CONNECT;
    result = le_adapter_call(adapter, cmd, args, out, out_size);
    le_adapter_close(adapter);
    return result;
}

/*
 * While an alarm rings, the action button is its snooze, whatever sound or
 * noise the button is otherwise set to. Returns 1 when an alarm was snoozed.
 * With nothing ringing the press falls through to the normal action, and an
 * unreachable timer daemon does the same.
 */
static int alarm_snooze_press(void)
{
    struct le_adapter *adapter;
    char data[128];
    int snoozed = 0;
    int result;

    adapter = le_adapter_connect(TIMER_SOCK_PATH, CONNECT_TIMEOUT_MS);
    if (!adapter)
        return 0;
    result = le_adapter_call(adapter, "snooze", "{}", data, sizeof(data));
    le_adapter_close(adapter);
    if (result != LE_ADAPTER_OK || json_get_int(data, "snoozed", &snoozed) < 1)
        return 0;
    return snoozed > 0;
}

static int refresh_audio(struct context *ctx)
{
    char data[2048];
    int volume, muted;

    if (audio_call(ctx, "status", NULL, data, sizeof(data)) != LE_ADAPTER_OK ||
        json_get_int(data, "volume", &volume) < 1) {
        ctx->volume = -1;
        ctx->muted = -1;
        return -1;
    }
    ctx->volume = volume < 0 ? 0 : volume > 100 ? 100 : volume;
    ctx->muted = json_get_bool(data, "muted", &muted) > 0 ? muted : -1;
    return 0;
}

/*
 * The mute indicator has to persist. show_meter() clears itself after
 * METER_DEFAULT_HOLD_MS, so a muted microphone looked identical to a working
 * one a second and a half later -- which is exactly how a muted device gets
 * mistaken for a broken one. Hold a steady ring under our own owner instead,
 * and stop only that owner on unmute so we cannot clear someone else's
 * pattern.
 */
/* The mute button's hardware lamp/privacy latch is owned by the kernel key
 * handler. Userspace only synchronizes audiod and the ring; it must not write
 * privacy_trigger or shutdown_dialog_state, which would race the kernel
 * workqueue and could toggle or clear hardware privacy unexpectedly. */

/*
 * Audible feedback for a press. The buttons sit on top of the device, where
 * whoever is pressing them cannot see the ring, so a silent press is
 * indistinguishable from one that did not register.
 *
 * Direction lives in the interval rather than the pitch: rising to go up or
 * to leave mute, falling to go down or to enter it. Best effort -- feedback
 * must never be the reason an action does not happen, so a failure here is
 * not propagated.
 */
/*
 * The cue setting lives in the web config rather than a file of its own: it
 * is a user preference the UI already owns, and adding a second file would
 * mean two things to keep in step and another entry in the /data contract.
 * Re-read on the status tick so a change from the UI takes effect without a
 * restart. Anything unreadable leaves the current value alone -- a missing
 * config must not silence a device that was chirping a moment ago.
 */
static void refresh_tone_setting(struct context *ctx)
{
    char buffer[8192];
    char value_text[192];
    FILE *file;
    size_t len;
    int value;

    file = fopen(LE_BUTTOND_CONFIG, "re");
    if (!file)
        return;
    len = fread(buffer, 1, sizeof(buffer) - 1, file);
    fclose(file);
    buffer[len] = '\0';
    if (json_get_bool(buffer, "button_tones", &value) > 0)
        ctx->tones = value ? 1 : 0;
    if (json_get_int(buffer, "button_action_brightness", &value) > 0 &&
        value >= 0 && value <= 100)
        ctx->action_brightness = (unsigned int)value;
    if (json_get_int(buffer, "button_mute_brightness", &value) > 0 &&
        value >= 0 && value <= 100 && ctx->mute_brightness != (unsigned int)value) {
        ctx->mute_brightness = (unsigned int)value;
        ctx->indicated_mute = -1; /* Reapply changed brightness at this status tick. */
    }
    if (json_get_bool(buffer, "knock_commands", &value) > 0)
        ctx->knock_enabled = value ? 1 : 0;
    value = 0;
    (void)json_get_bool(buffer, "sound_events", &value);
    ctx->smoke_enabled = value ? 1 : 0;
    (void)json_get_string(buffer, "button_action", ctx->action,
                          sizeof(ctx->action));
    (void)json_get_string(buffer, "button_action_long", ctx->action_long,
                          sizeof(ctx->action_long));
    /* The sleep-sound action was removed; a configuration that still names
       it gets the defaults back rather than a button that does nothing. */
    if (!strcmp(ctx->action, "noise"))
        strcpy(ctx->action, "sound");
    if (!strcmp(ctx->action_long, "noise"))
        strcpy(ctx->action_long, "same");
    /*
     * Re-read every tick like the rest, so curating the list in the UI takes
     * effect on the next press. The rotation index is deliberately not reset
     * when the list changes: restarting at the first sound every time someone
     * toggles an entry would make the button feel stuck on one sound.
     */
    /*
     * Absent is not the same as empty. A config written before this setting
     * existed has no such key, and treating that as "every sound switched
     * off" would silence a button that used to work -- it would look like a
     * regression to anyone who upgraded. Only an explicitly present key
     * changes the list; otherwise the default rotation seeded at startup
     * stands.
     */
    if (json_get_string(buffer, "button_action_sounds", value_text,
                        sizeof(value_text)) == 1)
        snprintf(ctx->action_sounds, sizeof(ctx->action_sounds), "%s",
                 value_text);
}

/*
 * Pick the next sound from the curated list and copy it into out.
 *
 * Returns 0 when the list is empty, which is a valid configuration: the user
 * has switched every sound off. The caller distinguishes that from a failure
 * so the button can stay silent without logging a warning on every press.
 */
static int action_next_sound(struct context *ctx, char *out, size_t out_size)
{
    const char *p = ctx->action_sounds;
    unsigned int count = 0;
    unsigned int wanted;
    unsigned int seen = 0;

    while (*p) {
        while (*p == ',' || *p == ' ')
            ++p;
        if (!*p)
            break;
        ++count;
        while (*p && *p != ',')
            ++p;
    }
    if (count == 0)
        return 0;

    wanted = ctx->action_index % count;
    p = ctx->action_sounds;
    while (*p) {
        const char *start;
        size_t len;

        while (*p == ',' || *p == ' ')
            ++p;
        if (!*p)
            break;
        start = p;
        while (*p && *p != ',')
            ++p;
        len = (size_t)(p - start);
        if (seen == wanted) {
            if (len >= out_size)
                len = out_size - 1;
            memcpy(out, start, len);
            out[len] = '\0';
            ctx->action_index = (ctx->action_index + 1U) % count;
            return 1;
        }
        ++seen;
    }
    return 0;
}

static void play_cue(struct context *ctx, unsigned int first_hz,
                     unsigned int second_hz, unsigned int ms)
{
    if (!ctx->tones)
        return;
    struct le_adapter *adapter;
    char args[64];

    adapter = le_adapter_connect(ctx->audio_sock, CONNECT_TIMEOUT_MS);
    if (!adapter)
        return;
    snprintf(args, sizeof(args),
             "{\"first_hz\":%u,\"second_hz\":%u,\"ms\":%u}",
             first_hz, second_hz, ms);
    (void)le_adapter_call(adapter, "cue", args, NULL, 0);
    le_adapter_close(adapter);
}

/*
 * Bundled sounds, for the action button. Best effort like the cues: audio
 * that will not play must never stop the button doing its job.
 */
static void play_sample(struct context *ctx, const char *name)
{
    struct le_adapter *adapter;
    char args[96];

    adapter = le_adapter_connect(ctx->audio_sock, CONNECT_TIMEOUT_MS);
    if (!adapter)
        return;
    snprintf(args, sizeof(args), "{\"name\":\"%s\"}", name);
    (void)le_adapter_call(adapter, "sample", args, NULL, 0);
    le_adapter_close(adapter);
}

/*
 * While a voice request is in progress the action button cancels it (#404),
 * at any stage: listening, thinking or replying. esphomed publishes whether a
 * request is in progress and takes one "cancel" datagram; the ring and the HA
 * pipeline are its to settle. Anything missing -- no satellite, no request, a
 * stale status from a stopped daemon -- returns 0 and the press does its usual
 * job, so the button can never go dead because of this.
 */
static int voice_request_cancel(const struct context *ctx)
{
    char status[512];
    struct sockaddr_un address;
    int fd, busy = 0;
    ssize_t n;
    size_t length;

    if (!ctx->esphome_status || !ctx->esphome_control)
        return 0;
    fd = open(ctx->esphome_status, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0)
        return 0;
    n = read(fd, status, sizeof(status) - 1);
    close(fd);
    if (n <= 0)
        return 0;
    status[n] = '\0';
    if (json_get_bool(status, "in_progress", &busy) <= 0 || !busy)
        return 0;
    length = strlen(ctx->esphome_control);
    if (!length || length >= sizeof(address.sun_path))
        return 0;
    fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd < 0)
        return 0;
    memset(&address, 0, sizeof(address));
    address.sun_family = AF_UNIX;
    memcpy(address.sun_path, ctx->esphome_control, length + 1);
    n = sendto(fd, "cancel", 6, MSG_DONTWAIT | MSG_NOSIGNAL,
               (struct sockaddr *)&address, sizeof(address));
    close(fd);
    return n == 6;
}

/*
 * Inbox: while Home Assistant has notifications waiting for this Echo,
 * esphomed's status carries "inbox" above 0 and a short press reads them:
 * one "inbox" datagram, and esphomed fires the Inbox event for Home Assistant
 * to speak them. As with the cancel above, anything missing -- no status, a
 * stopped esphomed, nothing waiting -- returns 0 and the press does its usual
 * job.
 */
static int inbox_read(const struct context *ctx)
{
    char status[640];
    struct sockaddr_un address;
    int fd, waiting = 0;
    ssize_t n;
    size_t length;

    if (!ctx->esphome_status || !ctx->esphome_control)
        return 0;
    fd = open(ctx->esphome_status, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0)
        return 0;
    n = read(fd, status, sizeof(status) - 1);
    close(fd);
    if (n <= 0)
        return 0;
    status[n] = '\0';
    if (json_get_int(status, "inbox", &waiting) <= 0 || waiting <= 0)
        return 0;
    length = strlen(ctx->esphome_control);
    if (!length || length >= sizeof(address.sun_path))
        return 0;
    fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd < 0)
        return 0;
    memset(&address, 0, sizeof(address));
    address.sun_family = AF_UNIX;
    memcpy(address.sun_path, ctx->esphome_control, length + 1);
    n = sendto(fd, "inbox", 5, MSG_DONTWAIT | MSG_NOSIGNAL,
               (struct sockaddr *)&address, sizeof(address));
    close(fd);
    return n == 5;
}

#define CUE_LOW_HZ   660U
#define CUE_HIGH_HZ  990U
#define CUE_MUTE_HZ  440U

/*
 * A short flourish on the ring while the action cue plays, so the press is
 * visible as well as audible. Its own owner, so stopping it cannot clear a
 * pattern belonging to the wake word or the mute indicator.
 */
static void action_flourish(struct context *ctx)
{
    struct le_adapter *adapter;
    char args[128];

    adapter = le_adapter_connect(ctx->led_sock, CONNECT_TIMEOUT_MS);
    if (!adapter)
        return;
    snprintf(args, sizeof(args),
             "{\"name\":\"flash\",\"owner\":\"action\","
             "\"r\":255,\"g\":170,\"b\":0,\"brightness\":%u,"
             "\"repeats\":3}", ctx->action_brightness);
    (void)le_adapter_call(adapter, "pattern", args, NULL, 0);
    le_adapter_close(adapter);
}

enum { PAUSED_NONE, PAUSED_RADIO, PAUSED_SENDSPIN };

static int adapter_call_at(const char *sock, const char *cmd, const char *args,
                           char *out, size_t out_size)
{
    struct le_adapter *adapter;
    int result;

    if (!sock)
        return LE_ADAPTER_ERR_CONNECT;
    adapter = le_adapter_connect(sock, CONNECT_TIMEOUT_MS);
    if (!adapter)
        return LE_ADAPTER_ERR_CONNECT;
    result = le_adapter_call(adapter, cmd, args, out, out_size);
    le_adapter_close(adapter);
    return result;
}

/*
 * A press the button could not act on still gets an answer: one low, level
 * tone and the ring flash, so it is not mistaken for a button that did not
 * register. Level rather than rising or falling, so it cannot be read as a
 * volume or mute cue.
 */
static void action_refused(struct context *ctx)
{
    play_cue(ctx, CUE_MUTE_HZ, CUE_MUTE_HZ, 160U);
    action_flourish(ctx);
}

/*
 * Action "listen": push-to-talk (#372). waked publishes a wake event exactly
 * as if the wake word had been heard, so whichever pipeline is active --
 * on-device, Home Assistant or a live session -- starts a turn, and waked
 * draws the listening ring itself. A muted microphone would send silence, so
 * the press is refused instead of starting a turn that cannot hear anything.
 */
static int action_listen(struct context *ctx)
{
    if (refresh_audio(ctx) == 0 && ctx->muted > 0) {
        le_log_info("buttond: microphone is muted; start listening refused");
        action_refused(ctx);
        return -1;
    }
    if (adapter_call_at(ctx->wake_sock, "listen", NULL, NULL, 0) !=
        LE_ADAPTER_OK) {
        le_log_warn("buttond: wake service unavailable; start listening ignored");
        action_refused(ctx);
        return -1;
    }
    le_log_info("buttond: action button started listening");
    return 0;
}

/*
 * Action "playpause" (#372): toggle what LibreEcho itself is playing.
 *
 * Internet radio pauses and resumes through radiod (the same control Home
 * Assistant's media player uses). Music Assistant plays over Sendspin, whose
 * server takes transport requests: the press pauses a playing queue and starts
 * a stopped one. Bluetooth is driven from the phone -- LibreEcho is the speaker
 * and cannot send it transport commands -- so with only that playing, or
 * nothing at all, the press is refused audibly.
 *
 * Returns 1 when something was paused, 2 resumed, 0 when nothing could be
 * toggled, and -1 when a daemon refused.
 */
/*
 * Music Assistant plays to this speaker over Sendspin, and the Sendspin
 * companion can ask the server to play, pause or skip the queue. *playing is
 * whether the speaker's group is playing; control names one transport request
 * ("play", "next", ...) and *offered whether the server supports it. Returns 0
 * when no server is connected or the companion is not running.
 */
static int sendspin_status(struct context *ctx, int *playing,
                           const char *control, int *offered)
{
    char data[1024], playback[16], quoted[20];
    const char *controls, *end;
    int connected = 0;

    *playing = 0;
    *offered = 0;
    if (adapter_call_at(ctx->sendspin_sock, "status", NULL, data,
                        sizeof(data)) != LE_ADAPTER_OK)
        return 0;
    if (json_get_top_level_bool(data, strlen(data), "connected", &connected) < 1 ||
        !connected)
        return 0;
    *playing = json_get_string(data, "playback", playback, sizeof(playback)) > 0 &&
               !strcmp(playback, "playing");
    controls = strstr(data, "\"controls\":[");
    end = controls ? strchr(controls, ']') : NULL;
    snprintf(quoted, sizeof(quoted), "\"%s\"", control);
    if (end) {
        const char *hit = strstr(controls, quoted);
        *offered = hit && hit < end;
    }
    return 1;
}

static int sendspin_transport(struct context *ctx, const char *action)
{
    char args[48];

    snprintf(args, sizeof(args), "{\"action\":\"%s\"}", action);
    return adapter_call_at(ctx->sendspin_sock, "transport", args, NULL, 0) ==
           LE_ADAPTER_OK ? 0 : -1;
}

/*
 * Actions "next" and "previous": skip in the Music Assistant queue. Returns 1
 * when the request was sent, 0 when no server offers it, -1 when it failed.
 */
static int action_skip(struct context *ctx, const char *direction)
{
    int playing, offered;

    if (!sendspin_status(ctx, &playing, direction, &offered) || !offered) {
        le_log_info("buttond: %s: no Music Assistant queue to skip in",
                    direction);
        return 0;
    }
    if (sendspin_transport(ctx, direction) < 0)
        return -1;
    le_log_info("buttond: action button skipped to the %s track", direction);
    return 1;
}

static int action_play_pause(struct context *ctx)
{
    char data[2048];
    int radio_known, playing = 0, paused = 0;
    int sendspin, sendspin_playing = 0, sendspin_play = 0;

    radio_known = adapter_call_at(ctx->radio_sock, "status", NULL, data,
                                  sizeof(data)) == LE_ADAPTER_OK;
    if (radio_known) {
        (void)json_get_top_level_bool(data, strlen(data), "playing", &playing);
        (void)json_get_top_level_bool(data, strlen(data), "paused", &paused);
    }
    if (playing) {
        if (adapter_call_at(ctx->radio_sock, "pause", NULL, NULL, 0) !=
            LE_ADAPTER_OK)
            return -1;
        ctx->paused_source = PAUSED_RADIO;
        le_log_info("buttond: action button paused the radio");
        return 1;
    }
    /* Music Assistant over Sendspin: the server pauses the whole queue. */
    sendspin = sendspin_status(ctx, &sendspin_playing, "play", &sendspin_play);
    if (sendspin && sendspin_playing) {
        if (sendspin_transport(ctx, "toggle") < 0)
            return -1;
        ctx->paused_source = PAUSED_SENDSPIN;
        le_log_info("buttond: action button paused Music Assistant");
        return 1;
    }
    /* A paused radio comes before a Music Assistant queue this button did not
       pause; the queue it did pause comes before the radio. */
    if (paused && !(ctx->paused_source == PAUSED_SENDSPIN && sendspin_play)) {
        if (adapter_call_at(ctx->radio_sock, "resume", NULL, NULL, 0) !=
            LE_ADAPTER_OK)
            return -1;
        ctx->paused_source = PAUSED_NONE;
        le_log_info("buttond: action button resumed the radio");
        return 2;
    }
    if (sendspin && sendspin_play) {
        if (sendspin_transport(ctx, "play") < 0)
            return -1;
        ctx->paused_source = PAUSED_NONE;
        le_log_info("buttond: action button started Music Assistant");
        return 2;
    }
    ctx->paused_source = PAUSED_NONE;
    le_log_info("buttond: play/pause: nothing LibreEcho can pause or resume "
                "(Bluetooth is controlled from the phone)");
    return 0;
}

/*
 * One action-button behaviour, by its saved name. which says what kind of
 * press it was, for the log.
 */
static void run_action(struct context *ctx, const char *action,
                       const char *which)
{
    char sound[64];

    le_log_info("buttond: action button %s (%s)", which, action);
    /* Alarm snooze (#445): a press while an alarm rings snoozes it, ahead of
       every other behaviour (a long press keeps its own action). */
    if (strcmp(which, "long press") && alarm_snooze_press()) {
        le_log_info("buttond: action button snoozed a ringing alarm");
        action_flourish(ctx);
        return;
    }
    if (!strcmp(action, "disabled"))
        return;
    if (voice_request_cancel(ctx)) {
        le_log_info("buttond: action button cancelled the voice request");
        return;
    }
    /* A long press keeps its own action (usually listen). */
    if (strcmp(which, "long press") && inbox_read(ctx)) {
        le_log_info("buttond: action button reads the inbox");
        action_flourish(ctx);
        return;
    }
    if (!strcmp(action, "listen")) {
        /* On success waked draws the listening ring; a flourish over it
           would read as something else. */
        (void)action_listen(ctx);
        return;
    }
    if (!strcmp(action, "playpause")) {
        if (action_play_pause(ctx) > 0)
            action_flourish(ctx);
        else
            action_refused(ctx);
        return;
    }
    if (!strcmp(action, "next") || !strcmp(action, "previous")) {
        if (action_skip(ctx, action) > 0)
            action_flourish(ctx);
        else
            action_refused(ctx);
        return;
    }
    if (strcmp(action, "sound")) {
        le_log_warn("buttond: action \"%s\" is not a known behaviour", action);
        return;
    }
    /*
     * Rotate through the curated list so repeated presses do not sound like
     * a stuck machine. An empty list is a deliberate choice -- every sound
     * switched off -- so it still flashes the ring to acknowledge the press
     * and says nothing about it. Bundled PCM rather than synthesised: the
     * files ship in the image and survive the /data contract. All are low and
     * falling, longer than any acknowledgement, so none can be mistaken for a
     * volume cue.
     */
    if (!action_next_sound(ctx, sound, sizeof(sound))) {
        action_flourish(ctx);
        return;
    }
    play_sample(ctx, sound);
    action_flourish(ctx);
}

/* ------------------------------ knock commands ------------------------------ */

#define KNOCK_RETRY_MS 2000

/* Sends one "<kind> <type>" datagram to esphomed's button event socket. */
static void publish_event(struct context *ctx, const char *kind, const char *type)
{
    char message[48];
    struct sockaddr_un address;
    size_t path_len;
    int n;
    int fd;

    if (!ctx->event_sock || !ctx->event_sock[0])
        return;
    n = snprintf(message, sizeof(message), "%s %s", kind, type);
    path_len = strlen(ctx->event_sock);
    if (n < 0 || (size_t)n >= sizeof(message) ||
        path_len >= sizeof(address.sun_path))
        return;
    fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0)
        return;
    memset(&address, 0, sizeof(address));
    address.sun_family = AF_UNIX;
    memcpy(address.sun_path, ctx->event_sock, path_len + 1);
    (void)sendto(fd, message, (size_t)n, MSG_DONTWAIT,
                 (struct sockaddr *)&address,
                 (socklen_t)(offsetof(struct sockaddr_un, sun_path) + path_len + 1));
    close(fd);
}

/* Reports a knock to esphomed as "knock <type>". */
static void publish_knock(struct context *ctx, unsigned int knocks)
{
    publish_event(ctx, "knock", knocks >= 3U ? "triple_knock" : "double_knock");
}

/* Silences every ringing timer and alarm, local or Home Assistant's. */
static int knock_dismiss_ringing(struct context *ctx)
{
    char data[128];
    int dismissed = 0;

    if (adapter_call_at(ctx->timer_sock, "dismiss_all", "{}", data,
                        sizeof(data)) != LE_ADAPTER_OK ||
        json_get_int(data, "dismissed", &dismissed) < 1)
        return 0;
    return dismissed > 0;
}

/*
 * A double knock does the most useful thing for the moment: silence a ringing
 * timer or alarm, else end the voice reply that is playing, else play/pause
 * like the Action button. Nothing to do is silent -- a refused tone for what
 * may have been a stray thump would be worse than nothing. Three or more
 * knocks only go to Home Assistant, for automations. Every knock is reported
 * there whatever it did locally.
 */
static void knock_event(struct context *ctx, unsigned int knocks)
{
    le_log_info("buttond: %u knocks", knocks);
    publish_knock(ctx, knocks);
    if (knocks != 2U)
        return;
    if (knock_dismiss_ringing(ctx)) {
        le_log_info("buttond: knock silenced a ringing timer or alarm");
        action_flourish(ctx);
        return;
    }
    if (voice_request_cancel(ctx)) {
        le_log_info("buttond: knock cancelled the voice request");
        return;
    }
    if (action_play_pause(ctx) > 0)
        action_flourish(ctx);
}

static void knock_close(struct context *ctx)
{
    if (ctx->knock_fd >= 0)
        close(ctx->knock_fd);
    ctx->knock_fd = -1;
    ctx->knock_ready = 0;
    ctx->knock_rx_n = 0;
}

/*
 * Keeps waked's detector and the subscription in step with the setting.
 * set_knock is sent on every (re)subscribe, so a waked restart -- which
 * forgets it -- is followed within KNOCK_RETRY_MS. Turning the setting off
 * closes the subscription and switches the detector off.
 */
/* Tells waked which of its detectors buttond wants; 0 when both calls landed. */
static int detectors_sync(struct context *ctx)
{
    int ok = 1;

    if (ctx->knock_sent != ctx->knock_enabled) {
        if (adapter_call_at(ctx->wake_sock, "set_knock",
                            ctx->knock_enabled ? "{\"enabled\":true}"
                                               : "{\"enabled\":false}",
                            NULL, 0) == LE_ADAPTER_OK)
            ctx->knock_sent = ctx->knock_enabled;
        else
            ok = 0;
    }
    if (ctx->smoke_sent != ctx->smoke_enabled) {
        if (adapter_call_at(ctx->wake_sock, "set_smoke_alarm",
                            ctx->smoke_enabled ? "{\"enabled\":true}"
                                               : "{\"enabled\":false}",
                            NULL, 0) == LE_ADAPTER_OK)
            ctx->smoke_sent = ctx->smoke_enabled;
        else
            ok = 0;
    }
    return ok ? 0 : -1;
}

static void knock_maintain(struct context *ctx, long long now_ms)
{
    struct sockaddr_un address;
    static const char request[] =
        "{\"v\":1,\"id\":1,\"cmd\":\"subscribe\",\"args\":{}}\n";
    size_t length;
    int fd;

    if (!ctx->knock_enabled && !ctx->smoke_enabled) {
        if (ctx->knock_fd >= 0) {
            knock_close(ctx);
            (void)detectors_sync(ctx);
            le_log_info("buttond: waked detectors off");
        }
        return;
    }
    if (ctx->knock_fd >= 0) {
        /* A setting changed while subscribed: tell waked at once. */
        if ((ctx->knock_sent != ctx->knock_enabled ||
             ctx->smoke_sent != ctx->smoke_enabled) &&
            now_ms >= ctx->knock_retry_ms) {
            ctx->knock_retry_ms = now_ms + KNOCK_RETRY_MS;
            (void)detectors_sync(ctx);
        }
        return;
    }
    if (now_ms < ctx->knock_retry_ms)
        return;
    ctx->knock_retry_ms = now_ms + KNOCK_RETRY_MS;
    length = ctx->wake_sock ? strlen(ctx->wake_sock) : 0;
    if (!length || length >= sizeof(address.sun_path))
        return;
    /* A (re)subscribe follows a waked start or restart, which has both
       detectors off; switch on only what the settings ask for. */
    ctx->knock_sent = ctx->smoke_sent = 0;
    if (detectors_sync(ctx))
        return;
    fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0)
        return;
    memset(&address, 0, sizeof(address));
    address.sun_family = AF_UNIX;
    memcpy(address.sun_path, ctx->wake_sock, length + 1);
    if (connect(fd, (struct sockaddr *)&address, sizeof(address)) < 0 ||
        send(fd, request, sizeof(request) - 1, MSG_NOSIGNAL) !=
            (ssize_t)(sizeof(request) - 1) ||
        fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) | O_NONBLOCK) < 0) {
        close(fd);
        return;
    }
    ctx->knock_fd = fd;
    ctx->knock_ready = 0;
    ctx->knock_rx_n = 0;
    le_log_info("buttond: waked detectors on (knock %s, smoke alarm %s)",
                ctx->knock_enabled ? "on" : "off",
                ctx->smoke_enabled ? "on" : "off");
}

/* One line from waked: the subscribe reply, then events. */
static void knock_line(struct context *ctx, const char *line)
{
    char event[32];
    unsigned int knocks = 0;
    int ok = 0;

    if (!ctx->knock_ready) {
        if (json_get_bool(line, "ok", &ok) < 1 || !ok) {
            le_log_warn("buttond: waked refused the knock subscription");
            knock_close(ctx);
            return;
        }
        ctx->knock_ready = 1;
        return;
    }
    if (json_get_string(line, "event", event, sizeof(event)) < 1)
        return;
    if (!strcmp(event, "smoke_alarm_detected")) {
        /* The DSP T3 detector feeds the same sound event entity as soundd's
           classifier; esphomed reports one smoke_alarm per cooldown. */
        if (ctx->smoke_enabled) {
            le_log_info("buttond: smoke alarm pattern heard");
            publish_event(ctx, "sound", "smoke_alarm");
        }
        return;
    }
    if (!ctx->knock_enabled || strcmp(event, "knock_detected") ||
        json_get_uint(line, "knocks", &knocks) < 1 || knocks < 2U)
        return;
    knock_event(ctx, knocks);
}

static void knock_read(struct context *ctx)
{
    for (;;) {
        char *end;
        ssize_t n;

        if (ctx->knock_fd < 0)
            return;
        n = recv(ctx->knock_fd, ctx->knock_rx + ctx->knock_rx_n,
                 sizeof(ctx->knock_rx) - 1 - ctx->knock_rx_n, MSG_DONTWAIT);
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR))
            return;
        if (n <= 0) {
            le_log_warn("buttond: waked closed the knock subscription");
            knock_close(ctx);
            return;
        }
        ctx->knock_rx_n += (size_t)n;
        ctx->knock_rx[ctx->knock_rx_n] = '\0';
        while ((end = strchr(ctx->knock_rx, '\n')) != NULL) {
            size_t used = (size_t)(end - ctx->knock_rx) + 1U;

            *end = '\0';
            knock_line(ctx, ctx->knock_rx);
            if (ctx->knock_fd < 0)
                return;
            memmove(ctx->knock_rx, ctx->knock_rx + used,
                    ctx->knock_rx_n - used + 1U);
            ctx->knock_rx_n -= used;
        }
        /* A line longer than the buffer is no event of ours; start over. */
        if (ctx->knock_rx_n == sizeof(ctx->knock_rx) - 1U)
            ctx->knock_rx_n = 0;
    }
}

static int action_long_configured(const struct context *ctx)
{
    return ctx->action_long[0] && strcmp(ctx->action_long, "same");
}

/*
 * The action button's key events. With no long-press action configured the
 * button acts on the press, exactly as before #372. With one, the press only
 * starts the clock: a release before ACTION_LONG_PRESS_MS is a short press,
 * and holding past it runs the long action at once, without waiting for the
 * release. The kernel's autorepeat (value 2) never acts.
 */
static void action_key(struct context *ctx, int value, long long now_ms)
{
    if (value == 2)
        return;
    if (value == 1) {
        if (!action_long_configured(ctx)) {
            run_action(ctx, ctx->action, "press");
            return;
        }
        ctx->action_long_at_ms = now_ms + ACTION_LONG_PRESS_MS;
        if (!ctx->action_long_at_ms)
            ctx->action_long_at_ms = 1;
        ctx->action_long_fired = 0;
        return;
    }
    if (ctx->action_long_at_ms && !ctx->action_long_fired)
        run_action(ctx, ctx->action, "short press");
    ctx->action_long_at_ms = 0;
    ctx->action_long_fired = 0;
}

/* Called from the main loop: run the long action once the hold is long. */
static void action_long_poll(struct context *ctx, long long now_ms)
{
    if (!ctx->action_long_at_ms || ctx->action_long_fired ||
        now_ms < ctx->action_long_at_ms)
        return;
    ctx->action_long_fired = 1;
    run_action(ctx, ctx->action_long, "long press");
}

/*
 * Whether a failed lamp write settles the question for good.
 *
 * A write the kernel refuses is an answer -- but only -EOPNOTSUPP is a permanent
 * one: it is the driver declining this control on this board on purpose
 * (amz_privacy: a board whose hardware latch owns the line, where driving the
 * request line could hold a state the driver never records). A deferral (EBUSY,
 * the request is recorded and applied when the line is free) is not an answer at
 * all, and neither is an error the daemon might never see again; those keep the
 * probe alive.
 */
static int lamp_failure_is_final(int err)
{
    return err == EOPNOTSUPP;
}

/*
 * Remember and publish what software can do with the lamp.
 *
 * /buttons reads the status file, which is otherwise only written on the
 * five-second heartbeat, and the heartbeat writes it before the mute indicator
 * runs -- so a capability the first lamp write has just learned has to be
 * published here or the API serves the previous answer for a cycle.
 */
static void set_lamp_capability(struct context *ctx, int supported)
{
    if (ctx->lamp_supported == supported)
        return;
    ctx->lamp_supported = supported;
    write_capability_status(ctx);
}

/*
 * Drive the kernel's mute lamp, when this image has the control.
 *
 * Best effort on purpose: an image without the attribute, or a kernel that
 * refuses the write because the physical latch owns the lamp, must not stop the
 * software mute or the ring. The outcome is remembered so the status file can
 * say whether software can light the lamp at all, which is what the UI needs in
 * order to describe it honestly.
 */
static void write_mute_lamp(struct context *ctx, int muted)
{
    const char *value = muted ? "1" : "0";
    ssize_t written;
    int failed;
    int fd;

    /*
     * A probe the kernel settled for good is not repeated; one that only failed
     * because the attribute was not there yet is, once the retry window passes.
     */
    if (ctx->lamp_supported == 0 &&
        (ctx->lamp_retry_at_ms == 0 || monotonic_ms() < ctx->lamp_retry_at_ms))
        return;
    fd = open(BUTTOND_MUTE_LAMP_PATH, O_WRONLY | O_CLOEXEC
#ifdef O_NOFOLLOW
              | O_NOFOLLOW
#endif
    );
    if (fd < 0) {
        /*
         * The attribute is missing (an image from before the control, or a
         * driver that has not bound yet) or this daemon may not write it (the
         * mode is group-writable, so the service user's groups matter). Either
         * way software cannot light the lamp now and the answer is reported as
         * unsupported -- but it is not treated as final, because the driver can
         * appear later and only the kernel refusing a write settles it.
         */
        if (ctx->lamp_supported > 0 || errno != ENOENT)
            le_log_info("buttond: mute lamp control is not usable: %s",
                        strerror(errno));
        set_lamp_capability(ctx, 0);
        ctx->lamp_retry_at_ms = monotonic_ms() + LAMP_PROBE_RETRY_MS;
        return;
    }
    written = write(fd, value, 1);
    /*
     * errno says nothing unless the write itself failed. A short write is
     * possible (a store() that consumed nothing) and can leave errno holding
     * whatever an earlier call set, so reading it here would let a stale
     * -EOPNOTSUPP settle a probe this write never refused -- and stop the retry
     * that a control which is still there deserves.
     */
    failed = written < 0 ? errno : 0;
    close(fd);
    if (written == 1) {
        ctx->lamp_warned = 0;
        ctx->lamp_retry_at_ms = 0;
        set_lamp_capability(ctx, 1);
        return;
    }
    if (!ctx->lamp_warned) {
        if (failed == EBUSY)
            le_log_warn("buttond: mute lamp write deferred (the latch owns it?)");
        else if (failed != 0)
            le_log_warn("buttond: mute lamp write refused: %s", strerror(failed));
        else
            le_log_warn("buttond: mute lamp write was short");
    }
    ctx->lamp_warned = 1;
    if (failed == EBUSY) {
        /*
         * A deferral is not an answer: the kernel has the request recorded and
         * applies it once the latch releases the line, so it says nothing about
         * what software can do here. The capability keeps the answer it already
         * had -- unknown until a write tests the control, which the API reports
         * as null, and still true once one has been accepted.
         */
        return;
    }
    /* Refused: the one answer that is a definite "no" is what the API reports as
       false. A permanent refusal ends the probing; anything else is retried. */
    set_lamp_capability(ctx, 0);
    ctx->lamp_retry_at_ms = lamp_failure_is_final(failed)
                                ? 0
                                : monotonic_ms() + LAMP_PROBE_RETRY_MS;
}

static void mute_indicator(struct context *ctx, int muted)
{
    struct le_adapter *adapter;
    char args[96];

    /* The lamp is the kernel's and needs no daemon, so it goes first: it must
       not be skipped because the ring could not be reached. */
    write_mute_lamp(ctx, muted);
    adapter = le_adapter_connect(ctx->led_sock, CONNECT_TIMEOUT_MS);
    if (!adapter) {
        if (!ctx->indicator_warned)
            le_log_warn("buttond: LED daemon unavailable; mute indicator not shown");
        ctx->indicator_warned = 1;
        return;
    }
    if (muted)
        /* repeats is required by the daemon even for a pattern that does not
           repeat; 0 means "no limit", which is what a state indicator wants.
           Omitting it had the call rejected outright. */
        snprintf(args, sizeof(args),
                 "{\"name\":\"solid\",\"owner\":\"mute\","
                 "\"r\":255,\"g\":0,\"b\":0,\"brightness\":%u,"
                 "\"repeats\":0}", ctx->mute_brightness);
    else
        snprintf(args, sizeof(args),
                 "{\"name\":\"stop\",\"owner\":\"mute\"}");
    /* The kernel owns the physical mute lamp; this daemon owns only the
       software mute state and the ring indicator. */
    if (le_adapter_call(adapter, "pattern", args, NULL, 0) != LE_ADAPTER_OK) {
        if (!ctx->indicator_warned)
            le_log_warn("buttond: mute indicator %s rejected by the LED daemon",
                        muted ? "on" : "off");
        ctx->indicator_warned = 1;
    } else {
        ctx->indicator_warned = 0;
        if (ctx->indicated_mute != (muted ? 1 : 0))
            le_log_info("buttond: mute indicator %s", muted ? "on" : "off");
        ctx->indicated_mute = muted ? 1 : 0;
    }
    le_adapter_close(adapter);
}

/*
 * privacy_state is the read-only state exported by the kernel privacy driver.
 * Try the current 0.14 path first, then the older platform-device spelling;
 * neither path is writable by buttond.
 */
static int read_privacy_state(int *state)
{
    static const char *const paths[] = {
        BUTTOND_PRIVACY_STATE_PATH,
        BUTTOND_PRIVACY_STATE_FALLBACK_PATH,
    };
    size_t i;

    for (i = 0; i < sizeof(paths) / sizeof(paths[0]); i++) {
        char buffer[32];
        char *p;
        ssize_t n;
        int fd;

        fd = open(paths[i], O_RDONLY | O_CLOEXEC);
        if (fd < 0)
            continue;
        n = read(fd, buffer, sizeof(buffer) - 1);
        close(fd);
        if (n <= 0)
            continue;
        buffer[n] = '\0';
        p = buffer;
        while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')
            ++p;
        if (*p != '0' && *p != '1')
            continue;
        *state = *p - '0';
        return 1;
    }
    return 0;
}

static int set_software_mute(struct context *ctx, int muted)
{
    char args[48];

    if (ctx->muted < 0 && refresh_audio(ctx) != 0)
        return -1;
    if (ctx->muted == muted)
        return 0;
    snprintf(args, sizeof(args), "{\"muted\":%s}", muted ? "true" : "false");
    if (audio_call(ctx, "set_mute", args, NULL, 0) != LE_ADAPTER_OK)
        return -1;
    ctx->muted = muted;
    mute_indicator(ctx, muted);
    return 0;
}

/*
 * Synchronize software mute to kernel privacy transitions. The initial zero
 * is intentionally non-authoritative: the API may have restored a separate
 * software mute before buttond started. Once a state has been observed,
 * changes in either direction are authoritative. An asserted latch is also
 * enforced while steady, so an API unmute cannot defeat hardware privacy.
 */
/*
 * The status file is otherwise written on the five-second heartbeat, and both
 * pages read it once, so an observation that changes has to be published now:
 * waiting for the heartbeat reportedly left /api/v1/buttons serving the previous
 * lamp for up to five seconds.
 */
static void publish_latch_observation(struct context *ctx, int observed)
{
    if (!ctx || ctx->privacy_observed == observed)
        return;
    ctx->privacy_observed = observed;
    write_capability_status(ctx);
}

static int sync_privacy_state(struct context *ctx)
{
    int state;

    if (!read_privacy_state(&state)) {
        /*
         * No reading at all: publish "unknown" rather than leaving the last
         * value looking fresh. The heartbeat rewrites this status file, so a
         * stale value here keeps claiming a lamp nobody can see.
         */
        publish_latch_observation(ctx, -1);
        return 0;
    }
    if (!ctx->privacy_state_seen) {
        ctx->privacy_state_seen = 1;
        ctx->privacy_state = state;
        publish_latch_observation(ctx, state);
        if (state)
            return set_software_mute(ctx, 1);
        return 0;
    }
    if (state == ctx->privacy_state) {
        publish_latch_observation(ctx, state);
        if (state && ctx->muted != 1)
            return set_software_mute(ctx, 1);
        return 0;
    }
    /*
     * The latch is the kernel's own state and is true whether or not audiod can
     * be told, so publish it before synchronizing: a sync that fails must not
     * leave the reported lamp behind. privacy_state still advances only on a
     * successful sync, so the transition itself is retried while steady.
     */
    publish_latch_observation(ctx, state);
    if (set_software_mute(ctx, state) != 0)
        return -1;
    ctx->privacy_state = state;
    play_cue(ctx, state ? CUE_LOW_HZ : CUE_MUTE_HZ,
             state ? CUE_MUTE_HZ : CUE_LOW_HZ, 90U);
    return 0;
}

static void show_meter(struct context *ctx, unsigned int value, unsigned int r,
                       unsigned int g, unsigned int b)
{
    struct le_adapter *adapter;
    char args[192];

    adapter = le_adapter_connect(ctx->led_sock, CONNECT_TIMEOUT_MS);
    if (!adapter) {
        le_log_debug("buttond: LED daemon unavailable; no visual feedback");
        return;
    }
    snprintf(args, sizeof(args),
             "{\"value\":%u,\"r\":%u,\"g\":%u,\"b\":%u,\"brightness\":%u,"
             "\"hold_ms\":%u,\"owner\":\"" METER_OWNER "\"}",
             value, r, g, b, ctx->brightness, ctx->hold_ms);
    (void)le_adapter_call(adapter, "meter", args, NULL, 0);
    le_adapter_close(adapter);
}

/* ------------------------------- Actions -------------------------------- */

static void adjust_volume(struct context *ctx, int direction)
{
    char args[64];
    int target;

    if (ctx->volume < 0 && refresh_audio(ctx) != 0) {
        le_log_warn("buttond: audio daemon unavailable; volume key ignored");
        return;
    }
    target = ctx->volume + direction * (int)ctx->step;
    if (target < 0)
        target = 0;
    if (target > 100)
        target = 100;
    snprintf(args, sizeof(args), "{\"volume\":%d}", target);
    if (audio_call(ctx, "set_volume", args, NULL, 0) != LE_ADAPTER_OK) {
        le_log_warn("buttond: set_volume %d failed", target);
        ctx->volume = -1;
        return;
    }
    ctx->volume = target;
    le_log_info("buttond: volume %s -> %d",
                direction > 0 ? "up" : "down", target);
    /*
     * Warm white for a normal level, amber as it approaches full, so the
     * top of the range is distinguishable without counting pixels.
     */
    if (target >= 90)
        show_meter(ctx, (unsigned int)target, 255, 140, 0);
    else
        show_meter(ctx, (unsigned int)target, 120, 200, 255);
}

static void toggle_mute(struct context *ctx)
{
    char args[48];
    int target;

    if (ctx->muted < 0 && refresh_audio(ctx) != 0) {
        le_log_warn("buttond: audio daemon unavailable; mute key ignored");
        return;
    }
    target = ctx->muted > 0 ? 0 : 1;
    snprintf(args, sizeof(args), "{\"muted\":%s}", target ? "true" : "false");
    if (audio_call(ctx, "set_mute", args, NULL, 0) != LE_ADAPTER_OK) {
        le_log_warn("buttond: set_mute failed");
        ctx->muted = -1;
        return;
    }
    ctx->muted = target;
    le_log_info("buttond: microphone %s", target ? "muted" : "unmuted");
    /* Falling into mute, rising out of it -- the same grammar as the volume
       cues, so the direction is recognisable without hearing the pitch. The
       cue plays before the indicator so the sound is not delayed behind a
       daemon that may be slow to answer. */
    play_cue(ctx, target ? CUE_LOW_HZ : CUE_MUTE_HZ,
             target ? CUE_MUTE_HZ : CUE_LOW_HZ, 90U);
    mute_indicator(ctx, target);
    if (!target && (ctx->volume >= 0 || refresh_audio(ctx) == 0))
        show_meter(ctx, (unsigned int)ctx->volume, 120, 200, 255);
}

/*
 * Report one gesture to libreecho-esphomed, which forwards it to Home
 * Assistant as an event (#394). Best effort and fire-and-forget: a daemon
 * that is not listening must never delay or change the local response to a
 * button, so every failure here is silent.
 */
static void publish_button_event(const struct context *ctx,
                                 const struct button_gesture_event *event)
{
    char message[48];
    struct sockaddr_un address;
    size_t path_len;
    int n;
    int fd;

    if (!ctx->event_sock || !ctx->event_sock[0])
        return;
    n = snprintf(message, sizeof(message), "%s %s",
                 button_gesture_button_name(event->button),
                 button_gesture_kind_name(event->kind));
    path_len = strlen(ctx->event_sock);
    if (n < 0 || (size_t)n >= sizeof(message) ||
        path_len >= sizeof(address.sun_path))
        return;
    fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0)
        return;
    memset(&address, 0, sizeof(address));
    address.sun_family = AF_UNIX;
    memcpy(address.sun_path, ctx->event_sock, path_len + 1);
    (void)sendto(fd, message, (size_t)n, MSG_DONTWAIT,
                 (struct sockaddr *)&address,
                 (socklen_t)(offsetof(struct sockaddr_un, sun_path) + path_len + 1));
    close(fd);
}

static void publish_pending_gestures(struct context *ctx)
{
    struct button_gesture_event event;

    while (button_gesture_expire(&ctx->gestures, monotonic_ms(), &event))
        publish_button_event(ctx, &event);
}

/* Which gesture button a key belongs to; -1 for keys that are not buttons. */
static int gesture_button_for_key(int code)
{
    switch (code) {
    case KEY_VOLUMEUP:
        return BUTTON_GESTURE_VOLUME_UP;
    case KEY_VOLUMEDOWN:
        return BUTTON_GESTURE_VOLUME_DOWN;
    case KEY_MUTE:
    case KEY_POWER:
    case KEY_MICMUTE:
        return BUTTON_GESTURE_MICROPHONE_MUTE;
    case KEY_HELP:
        return BUTTON_GESTURE_ACTION;
    default:
        return -1;
    }
}

static void handle_key(struct context *ctx, int code, int value)
{
    /* value: 0 release, 1 press, 2 kernel autorepeat. */
    {
        int button = gesture_button_for_key(code);
        struct button_gesture_event event;

        /* Reporting only: the local handling below runs exactly as before. */
        if (button >= 0 &&
            button_gesture_key(&ctx->gestures, button, value, monotonic_ms(),
                               &event))
            publish_button_event(ctx, &event);
    }
    /* value: 0 release, 1 press, 2 kernel autorepeat. The action button
       acts on its release too, when a long press is configured. */
    if (code == KEY_HELP) {
        action_key(ctx, value, monotonic_ms());
        return;
    }
    if (value == 0) {
        if (ctx->held_key == code)
            ctx->held_key = 0;
        return;
    }
    switch (code) {
    case KEY_VOLUMEUP:
        if (value == 1) {
            (void)refresh_audio(ctx);
            /* Only on the press: holding to run the volume up should not
               machine-gun the cue over the level it is meant to describe. */
            play_cue(ctx, CUE_LOW_HZ, CUE_HIGH_HZ, 90U);
        }
        adjust_volume(ctx, 1);
        break;
    case KEY_VOLUMEDOWN:
        if (value == 1) {
            (void)refresh_audio(ctx);
            play_cue(ctx, CUE_HIGH_HZ, CUE_LOW_HZ, 90U);
        }
        adjust_volume(ctx, -1);
        break;
    /*
     * KEY_POWER is the microphone-mute button on radar_puffin. Measured, not
     * assumed: pressing mute ten times produced exactly ten KEY_POWER events
     * on mtk-pmic-keys and nothing on any other code, while volume up and down
     * report their own codes normally. The board has no separate power button,
     * so there is nothing else this key could mean.
     *
     * Without this the press was delivered to us and silently discarded, which
     * looks exactly like dead hardware -- it cost an evening of hunting for a
     * GPIO that was never missing.
     */
    /*
     * The action button, on GPIO36 as KEY_HELP. It reported nothing at all
     * until the device tree declared that pin: the vendor puts it on the
     * keypad matrix and mediatek,mt8163-keypad has no driver here. Its
     * events are dispatched to action_key() above, release included.
     */
    /*
     * KEY_MICMUTE belongs here too: on a board whose mute key is
     * KEY_MICMUTE, it drives the same kernel privacy latch that
     * sync_privacy_state already follows.
     * Toggling software mute independently made the two handlers fight: the
     * poll asserted mute while the key released it, and the key's last word
     * arrived after the latch dropped, leaving the capture switch off.
     */
    case KEY_MUTE:
    case KEY_MICMUTE:
    case KEY_POWER:
        if (value == 1) {
            int state;
            (void)refresh_audio(ctx);
            if (read_privacy_state(&state))
                (void)sync_privacy_state(ctx);
            else
                toggle_mute(ctx);
        }
        return;              /* mute does not repeat while held */
    default:
        return;
    }
    if (value == 1) {
        ctx->held_key = code;
        ctx->next_repeat_ms = monotonic_ms() + REPEAT_DELAY_MS;
    }
}

int main(int argc, char **argv)
{
    struct context ctx;
    struct sigaction sa;
    long long next_rescan_ms;
    long long next_status_ms;
    size_t i;

    memset(&ctx, 0, sizeof(ctx));
    le_log_init("buttond", argc, argv);
    ctx.audio_sock = getenv("LE_AUDIO_SOCK");
    if (!ctx.audio_sock || !ctx.audio_sock[0])
        ctx.audio_sock = LE_ADAPTER_AUDIO_SOCK;
    ctx.led_sock = getenv("LE_LED_SOCK");
    if (!ctx.led_sock || !ctx.led_sock[0])
        ctx.led_sock = LE_ADAPTER_LED_SOCK;
    ctx.esphome_status = ESPHOME_STATUS_PATH;
    ctx.esphome_control = ESPHOME_CONTROL_PATH;
    ctx.wake_sock = getenv("LE_WAKE_SOCK");
    if (!ctx.wake_sock || !ctx.wake_sock[0])
        ctx.wake_sock = LE_ADAPTER_WAKEWORD_SOCK;
    ctx.timer_sock = getenv("LE_TIMER_SOCK");
    if (!ctx.timer_sock || !ctx.timer_sock[0])
        ctx.timer_sock = TIMER_SOCK_PATH;
    ctx.knock_fd = -1;
    ctx.radio_sock = getenv("LE_RADIO_SOCK");
    if (!ctx.radio_sock || !ctx.radio_sock[0])
        ctx.radio_sock = LE_ADAPTER_RADIO_SOCK;
    ctx.sendspin_sock = getenv("LE_SENDSPIN_SOCK");
    if (!ctx.sendspin_sock || !ctx.sendspin_sock[0])
        ctx.sendspin_sock = LE_SENDSPIN_CONTROL_SOCK;
    ctx.event_sock = getenv("LE_BUTTON_EVENT_SOCK");
    if (!ctx.event_sock || !ctx.event_sock[0])
        ctx.event_sock = LE_ADAPTER_BUTTON_EVENT_SOCK;
    button_gestures_init(&ctx.gestures);
    ctx.volume = -1;
    ctx.muted = -1;
    ctx.privacy_state = -1;
    ctx.privacy_state_seen = 0;
    ctx.privacy_observed = -1;
    ctx.lamp_supported = -1;
    ctx.lamp_retry_at_ms = 0;
    ctx.indicated_mute = -1;
    ctx.audio_poll_warned = 0;
    ctx.tones = 1;
    strcpy(ctx.action, "sound");
    strcpy(ctx.action_long, "same");
    /* The rotation the button had before it was configurable. A config that
       carries the setting replaces this on the first status tick. */
    strcpy(ctx.action_sounds, "action-1,action-2,action-3");
    ctx.action_brightness = 70U;
    ctx.mute_brightness = 60U;
    ctx.step = environment_unsigned("LE_BUTTON_VOLUME_STEP", DEFAULT_STEP,
                                    1, 50);
    ctx.hold_ms = environment_unsigned("LE_BUTTON_METER_HOLD_MS",
                                       DEFAULT_HOLD_MS, 200, 10000);
    ctx.brightness = environment_unsigned("LE_BUTTON_METER_BRIGHTNESS", 70,
                                          1, 100);

    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_signal;
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);

    refresh_tone_setting(&ctx);
    discover(&ctx);
    if (!ctx.device_count)
        le_log_warn("buttond: no input device reports volume or mute keys yet; "
                    "rescanning every %d ms", RESCAN_INTERVAL_MS);
    next_rescan_ms = monotonic_ms() + RESCAN_INTERVAL_MS;
    next_status_ms = monotonic_ms() + RESCAN_INTERVAL_MS;
    write_capability_status(&ctx);
    (void)refresh_audio(&ctx);
    (void)sync_privacy_state(&ctx);

    while (!stop_requested) {
        struct pollfd fds[MAX_DEVICES + 1];
        size_t knock_slot;
        int timeout = -1;
        int ready;

        for (i = 0; i < ctx.device_count; i++) {
            fds[i].fd = ctx.devices[i].fd;
            fds[i].events = POLLIN;
            fds[i].revents = 0;
        }
        knock_maintain(&ctx, monotonic_ms());
        knock_slot = ctx.device_count;
        fds[knock_slot].fd = ctx.knock_fd;
        fds[knock_slot].events = POLLIN;
        fds[knock_slot].revents = 0;
        timeout = (int)buttond_poll_timeout_ms(monotonic_ms(), next_status_ms,
                                               next_rescan_ms,
                                               ctx.next_repeat_ms,
                                               (int)ctx.device_count,
                                               ctx.held_key);
        /* Observe a deferred kernel toggle promptly, not at the 5s heartbeat. */
        if (timeout < 0 || timeout > PRIVACY_POLL_MS)
            timeout = PRIVACY_POLL_MS;
        /* Bounded so a knock subscription is retried while nothing else
           happens. */
        if ((ctx.knock_enabled || ctx.smoke_enabled) && ctx.knock_fd < 0 &&
            (timeout < 0 || timeout > KNOCK_RETRY_MS))
            timeout = KNOCK_RETRY_MS;
        ready = poll(fds, (nfds_t)ctx.device_count + 1U, timeout);
        if (ready < 0) {
            if (errno == EINTR)
                continue;
            le_log_error("buttond: poll failed: %s", strerror(errno));
            break;
        }
        (void)sync_privacy_state(&ctx);
        if (fds[knock_slot].revents)
            knock_read(&ctx);
        action_long_poll(&ctx, monotonic_ms());
        publish_pending_gestures(&ctx);
        if (monotonic_ms() >= next_status_ms) {
            write_capability_status(&ctx);
            /* The ring must follow the mute state however it changed -- the
               API and the boot-time restore both bypass the key handler. */
            refresh_tone_setting(&ctx);
            if (refresh_audio(&ctx) != 0) {
                if (!ctx.audio_poll_warned) {
                    le_log_warn("buttond: audio daemon unreachable; the mute "
                                "indicator cannot follow the API");
                    ctx.audio_poll_warned = 1;
                }
            } else {
                ctx.audio_poll_warned = 0;
            }
            (void)sync_privacy_state(&ctx);
            /* Reassert the persistent underlay after a ledd restart too. */
            if (ctx.muted >= 0)
                mute_indicator(&ctx, ctx.muted);
            next_status_ms = monotonic_ms() + RESCAN_INTERVAL_MS;
        }
        if (!ready && buttond_repeat_due(monotonic_ms(),
                                         ctx.next_repeat_ms,
                                         ctx.held_key)) {
            handle_key(&ctx, ctx.held_key, 2);
            ctx.next_repeat_ms = monotonic_ms() + REPEAT_INTERVAL_MS;
            continue;
        }
        if (ctx.rescan_requested || monotonic_ms() >= next_rescan_ms) {
            ctx.rescan_requested = 0;
            discover(&ctx);
            next_rescan_ms = monotonic_ms() + RESCAN_INTERVAL_MS;
            continue;
        }
        for (i = 0; i < ctx.device_count; i++) {
            struct input_event events[16];
            ssize_t n;
            size_t k;

            if (fds[i].revents & (POLLHUP | POLLERR | POLLNVAL)) {
                le_log_warn("buttond: input device %s disconnected",
                            ctx.devices[i].name);
                remove_device(&ctx, i);
                --i;
                continue;
            }
            if (!(fds[i].revents & POLLIN))
                continue;
            n = read(ctx.devices[i].fd, events, sizeof(events));
            if (n < (ssize_t)sizeof(events[0]))
                continue;
            for (k = 0; k < (size_t)n / sizeof(events[0]); k++) {
                if (events[k].type != EV_KEY)
                    continue;
                handle_key(&ctx, events[k].code, events[k].value);
            }
        }
    }

    for (i = 0; i < ctx.device_count; i++)
        close(ctx.devices[i].fd);
    if (ctx.knock_fd >= 0) {
        knock_close(&ctx);
        ctx.knock_enabled = ctx.smoke_enabled = 0;
        (void)detectors_sync(&ctx);
    }
    le_log_info("buttond: stopped");
    return 0;
}
