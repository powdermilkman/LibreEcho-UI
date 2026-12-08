/*
 * Timer and alarm daemon.
 *
 * Owns the schedule, rings when something comes due, and stops when told.
 * The scheduling rules are in timer_schedule.c so they can be tested without
 * clocks or sockets; this file is the part that talks to the world.
 *
 * Ringing is a repeated two-tone cue on audiod rather than a bundled sound
 * file. Raw PCM barely compresses and every second of it is about 96 KB of
 * boot image, which is a poor trade for a tone the device can synthesise.
 *
 * "Stop" dismisses every ringing timer and nothing else. Cancelling a timer
 * that has not gone off is a separate command, because someone silencing an
 * alarm at 07:00 has not asked to lose the 07:15 one.
 */

#define _POSIX_C_SOURCE 200809L

#include "adapter.h"
#include "timer_schedule.h"
#include "../json.h"
#include "../log.h"
#include "../timezone.h"
#include "../dnd.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define TIMER_SOCK "/run/libreecho/timer.sock"
#define STATE_PATH "/data/libreecho/config/timers"
#define TTS_SOCK LE_ADAPTER_TTS_SOCK
#define MAX_CLIENTS 4
/* Also the longest idle sleep, so a zone change is noticed within
   LE_TIMEZONE_RECHECK_SECONDS plus a little. */
#define POLL_CAP_MS (LE_TIMEZONE_RECHECK_SECONDS * 1000)
#define RESTORE_RETRY_MS 1000
#define AUDIO_TIMEOUT_MS 1000
#define LED_TIMEOUT_MS 1000
/* Owner's sunrise lead time (UI #447): a single decimal minute count. Kept in
   its own file so the alarm record format does not change. */
#define SUNRISE_STATE_PATH "/data/libreecho/config/timers-sunrise"

/* The ring: a two-tone cue every RING_PERIOD_MS. Long enough to be a pattern
   rather than a siren, short enough that a room notices. */
#define RING_PERIOD_MS 2000
#define RING_LOW_HZ 880
#define RING_HIGH_HZ 1320
#define RING_CUE_MS 250

/* A reminder is spoken, not rung. The chime is the same cue, then the speech
   starts after the two tones have finished so the words are not talked over. */
#define REMINDER_CHIME_GAP_MS 600
#define REMINDER_TEXT_MAX (LE_TIMER_LABEL_MAX + 32)

/* HA owns remote expiry. This table is separate from the persisted local
   schedule and cannot consume local timer/alarm slots or synthesize a due time. */
#define REMOTE_TIMER_MAX 8
#define REMOTE_TIMER_ID_MAX 64
#define REMOTE_TIMER_NAME_MAX 49
struct remote_timer {
    enum le_timer_state state;
    char external_id[REMOTE_TIMER_ID_MAX];
    char name[REMOTE_TIMER_NAME_MAX];
    unsigned int total_seconds;
    unsigned int seconds_left;
    int is_active;
    long long ring_started_ms;
    /* When seconds_left was received (monotonic), for the ring's countdown. */
    long long updated_ms;
};

enum { MUSIC_NONE, MUSIC_WAITING, MUSIC_PLAYING, MUSIC_FALLBACK };

struct context {
    struct le_timer_set timers;
    struct remote_timer remote_timers[REMOTE_TIMER_MAX];
    const char *socket_path;
    const char *state_path;
    const char *audio_sock;
    const char *tts_socket;
    int listen_fd;
    int clients[MAX_CLIENTS];
    long long next_ring_ms;
    /* The last ring was the owner's own sound (#410); stop it on dismissal,
       because unlike the 250 ms cue it can still be playing. */
    int custom_ring;
    int dirty;
    int state_loaded;
    /* The state path was atomically replaced, but its final durability step
       failed. A retry must not treat the new file as the old backup source. */
    int state_commit_pending;
    /* Sunrise wake light (UI #447): minutes before an alarm, 0 when off. */
    int sunrise_minutes;
    const char *sunrise_path;
    const char *led_sock;
    /* The alarm whose fade is running, and the due instant the fade was
       started for. A snooze, reschedule or cancel ends the fade. */
    int sunrise_active;
    unsigned int sunrise_id;
    long long sunrise_due;
    /* Stop word: waked runs its stop model while this holds it, which is
       while anything rings. The hold is renewed every 20 s because waked
       lets one lapse after 60 s. */
    const char *wake_sock;
    int stop_held;
    long long stop_refresh_ms;
    long long stop_retry_ms;
    /* What the ring last showed (led_timer_tick): kind 0 none, 1 countdown,
       2 ringing; for a countdown the end (or the frozen time left when
       paused), its total and whether it is paused. */
    int led_kind;
    int led_paused;
    long long led_end_ms;
    long long led_total_ms;
    long long led_retry_ms;
    long long led_sent_ms;
    /* Wake-up alarm extras (timerd_alarm.inc). */
    const char *alarm_settings_path;
    const char *alarm_status_path;
    const char *dnd_path;
    int alarm_volume;
    int alarm_ramp;
    int alarm_snooze;
    int ramp_state; /* 0 idle, 1 ramping, 2 the owner took over the volume */
    int ramp_saved;
    int ramp_last;
    int ramp_target;
    long long ramp_start_ms;
    long long ramp_next_ms;
    int music_state;
    long long music_since_ms;
    unsigned int alarm_event_seq;
    struct alarm_event_slot {
        unsigned int seq;
        const char *type;
        unsigned int id;
        char tag[LE_TIMER_TAG_MAX];
    } alarm_events[8];
    int alarm_status_written;
    char alarm_status_last[4096];
};

static volatile sig_atomic_t stop_requested;

#ifdef LE_TIMERD_TESTING
static long long le_timerd_test_monotonic_ms;
static int le_timerd_test_monotonic_enabled;
static int le_timerd_test_block_audio_ms;
static int le_timerd_test_fail_chmod;
static int le_timerd_test_fail_parent_fsync;
#endif

static void on_signal(int signo)
{
    (void)signo;
    stop_requested = 1;
}

static long long monotonic_ms(void)
{
    struct timespec ts;

#ifdef LE_TIMERD_TESTING
    if (le_timerd_test_monotonic_enabled)
        return le_timerd_test_monotonic_ms;
#endif
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
        return 0;
    return (long long)ts.tv_sec * 1000LL + ts.tv_nsec / 1000000LL;
}

static long long wall_epoch(void)
{
    return (long long)time(NULL);
}

/* ------------------------------ time zone ------------------------------- */

/* Follow the configured zone (timezone.h) and, when it changed, move every
   pending wall-clock alarm and reminder to the same local time in the new
   zone. A one-off alarm is saved as a "v4 alarm" record with days 0 so its
   local time survives a restart; a daemon without that field reads it as the
   plain one-off it always was. */
static void zone_follow(struct context *ctx)
{
    int moved;

    if (!le_timezone_follow(NULL))
        return;
    moved = le_timer_rezone(&ctx->timers, wall_epoch());
    le_log_info("timerd: time zone changed; rescheduled %d alarm(s)", moved);
    if (moved)
        ctx->dirty = 1;
}

/* ------------------------------ persistence ----------------------------- */

/*
 * One record per line: "v3 kind id due_epoch @hex:label_bytes". A repeating
 * alarm is "v4 alarm id due_epoch days hour minute @hex:label_bytes": the
 * repeat mask and wall-clock time are stored because a snoozed alarm's due
 * instant no longer says what time the alarm is set for. Older v2 and
 * whitespace-delimited records without the v2 marker are still accepted when
 * loading. Encoding new labels removes the whitespace ambiguity in the
 * original format and preserves every byte of the label across a restart.
 *
 * Countdowns are stored as a wall-clock instant even though they run on the
 * monotonic clock, because the monotonic clock restarts at boot and a stored
 * monotonic value would mean nothing afterwards. That conversion needs a
 * credible wall clock. Until that clock exists, state restoration and saves
 * are deferred so a boot-time epoch cannot discard or rewrite the schedule.
 */
static int path_suffix(char *out, size_t size, const char *path,
                       const char *suffix)
{
    int written;

    written = snprintf(out, size, "%s%s", path, suffix);
    return written < 0 || (size_t)written >= size ? -1 : 0;
}

static int state_hex_value(char c)
{
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    if (c >= 'A' && c <= 'F')
        return c - 'A' + 10;
    return -1;
}

static int state_encode_label(char *out, size_t size, const char *label)
{
    static const char hex[] = "0123456789abcdef";
    size_t i;
    size_t length = label ? strlen(label) : 0;

    if (length >= LE_TIMER_LABEL_MAX || size < 6 + length * 2)
        return -1;
    memcpy(out, "@hex:", 5);
    for (i = 0; i < length; ++i) {
        unsigned char byte = (unsigned char)label[i];
        out[5 + i * 2] = hex[byte >> 4];
        out[6 + i * 2] = hex[byte & 15];
    }
    out[5 + length * 2] = '\0';
    return 0;
}

static int state_decode_label(const char *text, char *out, size_t size)
{
    size_t i;
    size_t length;

    if (!text || !out || size == 0)
        return -1;
    if (strncmp(text, "@hex:", 5)) {
        length = strlen(text);
        if (length >= size)
            return -1;
        memcpy(out, text, length + 1);
        return 0;
    }
    length = strlen(text + 5);
    if ((length & 1) || length / 2 >= size)
        return -1;
    for (i = 0; i < length; i += 2) {
        int high = state_hex_value(text[5 + i]);
        int low = state_hex_value(text[5 + i + 1]);
        if (high < 0 || low < 0)
            return -1;
        out[i / 2] = (char)((high << 4) | low);
    }
    out[length / 2] = '\0';
    return 1;
}

/* Parse the fixed header without letting scanf consume label whitespace. The
   legacy format has one separator after the due time, so every additional
   space is part of the label. V2 labels are encoded and may safely skip all
   formatting whitespace before the @hex: value. */
static int state_parse_header(const char *line, char *kind, size_t kind_size,
                              unsigned int *restore_id, long long *due,
                              size_t *label_offset, int *format)
{
    const char *cursor = line;
    const char *token;
    char *number_end;
    size_t length;

    if (!line || !kind || kind_size == 0 || !restore_id || !due ||
        !label_offset || !format)
        return -1;
    while (*cursor && isspace((unsigned char)*cursor))
        ++cursor;
    *format = 0;
    *restore_id = 0;
    if ((!strncmp(cursor, "v2", 2) || !strncmp(cursor, "v3", 2)) &&
        isspace((unsigned char)cursor[2])) {
        *format = cursor[1] - '0';
        cursor += 2;
        while (*cursor && isspace((unsigned char)*cursor))
            ++cursor;
    }
    token = cursor;
    while (*cursor && !isspace((unsigned char)*cursor))
        ++cursor;
    length = (size_t)(cursor - token);
    if (!length || length >= kind_size)
        return -1;
    memcpy(kind, token, length);
    kind[length] = '\0';
    if (!*cursor)
        return -1;
    while (*cursor && isspace((unsigned char)*cursor))
        ++cursor;
    if (*format == 3) {
        unsigned long value;

        errno = 0;
        value = strtoul(cursor, &number_end, 10);
        if (errno == ERANGE || number_end == cursor || value == 0 ||
            value > UINT_MAX || (*number_end && !isspace((unsigned char)*number_end)))
            return -1;
        *restore_id = (unsigned int)value;
        cursor = number_end;
        while (*cursor && isspace((unsigned char)*cursor))
            ++cursor;
    }
    errno = 0;
    *due = strtoll(cursor, &number_end, 10);
    if (errno == ERANGE || number_end == cursor)
        return -1;
    if (*number_end && !isspace((unsigned char)*number_end))
        return -1;
    if (!*number_end) {
        *label_offset = (size_t)(number_end - line);
    } else if (*format >= 2) {
        while (*number_end && isspace((unsigned char)*number_end))
            ++number_end;
        *label_offset = (size_t)(number_end - line);
    } else {
        /* Consume exactly the format separator; preserve label whitespace. */
        *label_offset = (size_t)(number_end + 1 - line);
    }
    return 0;
}

static int fsync_parent(const char *path)
{
    char parent[256];
    char *slash;
    int fd;
    int result;

    if (strlen(path) >= sizeof(parent))
        return -1;
    strcpy(parent, path);
    slash = strrchr(parent, '/');
    if (!slash)
        strcpy(parent, ".");
    else if (slash == parent)
        parent[1] = '\0';
    else
        *slash = '\0';
    fd = open(parent, O_RDONLY | O_DIRECTORY);
    if (fd < 0)
        return -1;
    result = fsync(fd);
    close(fd);
    return result;
}

static int state_load_at(struct context *ctx, long long now_ms,
                         long long now_epoch);

enum state_save_result {
    STATE_SAVE_FAILED = 0,
    STATE_SAVE_OK = 1,
    STATE_SAVE_COMMITTED_DURABILITY_FAILED = 2
};

static int state_finalize(const char *path)
{
#ifdef LE_TIMERD_TESTING
    if (le_timerd_test_fail_chmod) {
        le_timerd_test_fail_chmod = 0;
        errno = EIO;
        return -1;
    }
#endif
    if (chmod(path, 0600) != 0)
        return -1;
#ifdef LE_TIMERD_TESTING
    if (le_timerd_test_fail_parent_fsync) {
        le_timerd_test_fail_parent_fsync = 0;
        errno = EIO;
        return -1;
    }
#endif
    return fsync_parent(path);
}

static enum state_save_result state_save_at(struct context *ctx,
                                            long long now_ms,
                                            long long now_epoch)
{
    char temporary[256], backup[256], backup_temporary[256];
    int fd;
    FILE *file;
    size_t i;

    /* Every save path must complete deferred restoration first. */
    if (!ctx->state_loaded) {
        if (!state_load_at(ctx, now_ms, now_epoch))
            return STATE_SAVE_FAILED;
        ctx->state_loaded = 1;
    }
    if (!ctx->state_path || !ctx->state_path[0])
        return STATE_SAVE_OK;
    /* Never replace a persisted countdown while the wall clock is invalid:
       its monotonic deadline cannot be converted safely yet. */
    if (now_epoch < LE_TIMER_CLOCK_VALID_EPOCH)
        return STATE_SAVE_FAILED;
    if (path_suffix(temporary, sizeof(temporary), ctx->state_path, ".tmp") < 0 ||
        path_suffix(backup, sizeof(backup), ctx->state_path, ".bak") < 0 ||
        path_suffix(backup_temporary, sizeof(backup_temporary), backup,
                    ".tmp") < 0)
        return STATE_SAVE_FAILED;

    fd = open(temporary, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0 || fchmod(fd, 0600) < 0) {
        if (fd >= 0)
            close(fd);
        le_log_warn("timerd: cannot write %s: %s", temporary,
                    strerror(errno));
        return STATE_SAVE_FAILED;
    }
    file = fdopen(fd, "w");
    if (!file) {
        close(fd);
        unlink(temporary);
        return STATE_SAVE_FAILED;
    }
    for (i = 0; i < LE_TIMER_MAX; ++i) {
        const struct le_timer *timer = &ctx->timers.timers[i];
        char encoded_label[6 + LE_TIMER_LABEL_MAX * 2];
        long long due;

        if (timer->state == LE_TIMER_STATE_FREE)
            continue;
        /* A ringing timer is not saved: it has already gone off, and coming
           back from a reboot still ringing would be a surprise, not a
           service. */
        if (timer->state == LE_TIMER_STATE_RINGING)
            continue;
        if (timer->kind == LE_TIMER_ALARM) {
            due = timer->due_epoch;
        } else {
            if (now_epoch < LE_TIMER_CLOCK_VALID_EPOCH)
                continue;
            due = now_epoch + (timer->due_monotonic_ms - now_ms) / 1000LL;
        }
        /* v5 reminders are unknown to older daemons, which skip the line. */
        if (state_encode_label(encoded_label, sizeof(encoded_label),
                               timer->label) < 0 ||
            (timer->kind == LE_TIMER_ALARM && timer->reminder
                 ? fprintf(file, "v5 reminder %u %lld %u %d %d %s\n", timer->id,
                           due, timer->repeat_days, timer->hour, timer->minute,
                           encoded_label)
                 : timer->kind == LE_TIMER_ALARM &&
                   (timer->repeat_days || (timer->local_time && !timer->snoozed))
                 ? fprintf(file, "v4 alarm %u %lld %u %d %d %s\n", timer->id,
                           due, timer->repeat_days, timer->hour, timer->minute,
                           encoded_label)
                 : fprintf(file, "v3 %s %u %lld %s\n",
                           timer->kind == LE_TIMER_ALARM ? "alarm" : "countdown",
                           timer->id, due, encoded_label)) < 0) {
            fclose(file);
            unlink(temporary);
            return STATE_SAVE_FAILED;
        }
    }
    if (fflush(file) != 0 || fsync(fileno(file)) != 0 ||
        fchmod(fileno(file), 0600) != 0) {
        le_log_warn("timerd: cannot flush %s", temporary);
        fclose(file);
        unlink(temporary);
        return STATE_SAVE_FAILED;
    }
    if (fclose(file) != 0) {
        unlink(temporary);
        return STATE_SAVE_FAILED;
    }
    /* Snapshot the old file before replacing it. Keeping the old inode as a
       hard link makes the backup atomic and avoids a window without one. */
    if (!ctx->state_commit_pending && access(ctx->state_path, F_OK) == 0) {
        (void)unlink(backup_temporary);
        if (chmod(ctx->state_path, 0600) != 0 ||
            link(ctx->state_path, backup_temporary) != 0 ||
            rename(backup_temporary, backup) != 0) {
            le_log_warn("timerd: cannot preserve %s: %s", backup,
                        strerror(errno));
            unlink(backup_temporary);
            unlink(temporary);
            return STATE_SAVE_FAILED;
        }
        if (fsync_parent(ctx->state_path) != 0) {
            le_log_warn("timerd: cannot sync backup %s: %s", backup,
                        strerror(errno));
            unlink(temporary);
            return STATE_SAVE_FAILED;
        }
    }
    /* Rename over the real file so a crash mid-write cannot leave a partial
       schedule behind. */
    if (rename(temporary, ctx->state_path) != 0) {
        le_log_warn("timerd: cannot replace %s: %s", ctx->state_path,
                    strerror(errno));
        unlink(temporary);
        return STATE_SAVE_FAILED;
    }
    /* The rename is the commit point. From here on, failures are durability
       failures for the new state, not permission to create a new backup from
       it on retry. */
    ctx->state_commit_pending = 1;
    if (state_finalize(ctx->state_path) != 0) {
        le_log_warn("timerd: cannot finalize %s: %s",
                    ctx->state_path, strerror(errno));
        return STATE_SAVE_COMMITTED_DURABILITY_FAILED;
    }
    ctx->state_commit_pending = 0;
    return STATE_SAVE_OK;
}

static enum state_save_result state_save(struct context *ctx)
{
    return state_save_at(ctx, monotonic_ms(), wall_epoch());
}

static void alarm_meta_save(const struct context *ctx);

static void save_if_dirty(struct context *ctx, long long now_ms,
                          long long now_epoch)
{
    enum state_save_result result;

    if (!ctx->dirty)
        return;
    if (ctx->state_loaded)
        alarm_meta_save(ctx);
    result = state_save_at(ctx, now_ms, now_epoch);
    if (result == STATE_SAVE_OK)
        ctx->dirty = 0;
    else if (result == STATE_SAVE_COMMITTED_DURABILITY_FAILED)
        ctx->state_commit_pending = 1;
}

static int state_load_at(struct context *ctx, long long now_ms,
                         long long now_epoch)
{
    char line[256];
    FILE *file;

    if (!ctx->state_path || !ctx->state_path[0])
        return 1;
    if (now_epoch < LE_TIMER_CLOCK_VALID_EPOCH)
        return 0;
    file = fopen(ctx->state_path, "r");
    if (!file)
        return 1;

    while (fgets(line, sizeof(line), file)) {
        char kind[16];
        long long due = 0;
        char label[LE_TIMER_LABEL_MAX];
        unsigned int id = 0;
        unsigned int restore_id = 0;
        size_t label_offset = 0;
        int format = 0;

        label[0] = '\0';
        if (!strncmp(line, "v4 alarm ", 9) || !strncmp(line, "v5 reminder ", 12)) {
            unsigned int days = 0;
            unsigned int record_id = 0;
            int hour = -1, minute = -1, consumed = 0;
            int reminder = line[1] == '5';
            size_t length;

            if (sscanf(line, reminder ? "v5 reminder %u %lld %u %d %d%n"
                                      : "v4 alarm %u %lld %u %d %d%n",
                       &record_id, &due, &days, &hour, &minute, &consumed) != 5 ||
                consumed <= 0 || !record_id)
                continue;
            if (line[consumed] != ' ')
                continue;
            length = strlen(line + consumed + 1);
            while (length && (line[consumed + length] == '\n' ||
                              line[consumed + length] == '\r'))
                line[consumed + --length + 1] = '\0';
            if (state_decode_label(line + consumed + 1, label, sizeof(label)) < 0)
                continue;
            if ((reminder
                     ? le_timer_restore_reminder(&ctx->timers, record_id, due,
                                                 hour, minute, days, label,
                                                 now_epoch, now_ms, &id)
                     : le_timer_restore_repeat_alarm(&ctx->timers, record_id,
                                                     due, hour, minute, days,
                                                     label, now_epoch, now_ms,
                                                     &id)) != LE_TIMER_OK)
                ++ctx->timers.missed;
            continue;
        }
        if (state_parse_header(line, kind, sizeof(kind), &restore_id, &due,
                               &label_offset, &format) < 0)
            continue;
        if (label_offset < sizeof(line)) {
            size_t length;

            length = strlen(line + label_offset);
            while (length && (line[label_offset + length - 1] == '\n' ||
                              line[label_offset + length - 1] == '\r'))
                line[label_offset + --length] = '\0';
            if (format >= 2) {
                if (state_decode_label(line + label_offset, label,
                                       sizeof(label)) < 0)
                    continue;
            } else {
                if (length >= sizeof(label))
                    continue;
                memcpy(label, line + label_offset, length + 1);
            }
        }

        if (!strcmp(kind, "alarm")) {
            if ((format >= 3
                     ? le_timer_restore_alarm_with_id(&ctx->timers, restore_id,
                                                      due, label, now_epoch,
                                                      now_ms, &id)
                     : le_timer_restore_alarm(&ctx->timers, due, label,
                                              now_epoch, now_ms, &id)) !=
                LE_TIMER_OK)
                ++ctx->timers.missed;
        } else if (!strcmp(kind, "countdown")) {
            /* Restored against the wall clock it was saved with, then handed
               back to the monotonic clock it runs on. The restore API retains
               a slightly overdue record so the scheduler can apply its grace. */
            if ((format >= 3
                     ? le_timer_restore_countdown_with_id(
                           &ctx->timers, restore_id, due, label, now_epoch,
                           now_ms, &id)
                     : le_timer_restore_countdown(&ctx->timers, due, label,
                                                  now_epoch, now_ms, &id)) !=
                LE_TIMER_OK)
                ++ctx->timers.missed;
        }
    }
    fclose(file);
    if (le_timer_active_count(&ctx->timers))
        le_log_info("timerd: restored %d timer(s)",
                    le_timer_active_count(&ctx->timers));
    if (ctx->timers.missed)
        le_log_info("timerd: %u timer(s) came due while the device was down",
                    ctx->timers.missed);
    return 1;
}

static void alarm_meta_load(struct context *ctx);

static int state_load(struct context *ctx)
{
    int result = state_load_at(ctx, monotonic_ms(), wall_epoch());

    if (result) {
        ctx->state_loaded = 1;
        alarm_meta_load(ctx);
    }
    return result;
}

static int remote_ringing_count(const struct context *ctx)
{
    size_t i;
    int count = 0;
    for (i = 0; i < REMOTE_TIMER_MAX; ++i)
        count += ctx->remote_timers[i].state == LE_TIMER_STATE_RINGING;
    return count;
}

static int ringing_count(const struct context *ctx)
{
    return le_timer_ringing_count(&ctx->timers) + remote_ringing_count(ctx);
}

static void remote_ring_expire(struct context *ctx, long long now_ms)
{
    size_t i;
    for (i = 0; i < REMOTE_TIMER_MAX; ++i) {
        struct remote_timer *timer = &ctx->remote_timers[i];
        if (timer->state == LE_TIMER_STATE_RINGING &&
            now_ms - timer->ring_started_ms >= LE_TIMER_RING_SECONDS * 1000LL)
            memset(timer, 0, sizeof(*timer));
    }
}

static int remote_dismiss_all(struct context *ctx)
{
    size_t i;
    int count = 0;
    for (i = 0; i < REMOTE_TIMER_MAX; ++i) {
        if (ctx->remote_timers[i].state != LE_TIMER_STATE_RINGING)
            continue;
        memset(&ctx->remote_timers[i], 0, sizeof(ctx->remote_timers[i]));
        ++count;
    }
    return count;
}

static long long timer_poll_timeout(const struct context *ctx,
                                    long long now_ms, long long now_epoch)
{
    long long timeout = le_timer_poll_timeout_ms(&ctx->timers, now_ms,
                                                 now_epoch, POLL_CAP_MS);

    size_t i;
    for (i = 0; i < REMOTE_TIMER_MAX; ++i) {
        const struct remote_timer *timer = &ctx->remote_timers[i];
        long long remaining;
        if (timer->state != LE_TIMER_STATE_RINGING)
            continue; /* Never poll toward seconds_left: HA sends FINISHED. */
        remaining = timer->ring_started_ms + LE_TIMER_RING_SECONDS * 1000LL - now_ms;
        if (remaining < 0)
            remaining = 0;
        if (remaining < timeout)
            timeout = remaining;
    }

    /* NTP can make the wall clock valid while poll is sleeping. Retry the
       deferred restore promptly instead of waiting for the full cap. */
    if (!ctx->state_loaded && timeout > RESTORE_RETRY_MS)
        timeout = RESTORE_RETRY_MS;
    return timeout;
}

/* ------------------------------ ring display ------------------------------ */

/*
 * The light ring shows the timer that ends soonest as a shrinking arc, and
 * pulses while anything rings (ledd "timer" command). Local countdowns and
 * Home Assistant's voice timers both count; alarms do not, a countdown to
 * 07:00 is not useful on a ring. A paused HA timer is shown frozen, only when
 * nothing is running. timerd sends a new state only when it changes; ledd
 * animates in between. Best effort: without ledd the ring stays as it was.
 */
#define LED_TIMER_RETRY_MS 2000LL
#define LED_TIMER_DRIFT_MS 750LL
/* Re-sent this often while shown, so a restarted ledd picks the timer up again. */
#define LED_TIMER_REFRESH_MS 30000LL

static void led_timer_tick(struct context *ctx, long long now_ms)
{
    int kind = 0, paused = 0;
    long long end_ms = 0, total_ms = 0, best = -1;
    char args[160];
    struct le_adapter *adapter;
    size_t i;

    if (ringing_count(ctx) > 0) {
        kind = 2;
    } else {
        for (i = 0; i < LE_TIMER_MAX; ++i) {
            const struct le_timer *t = &ctx->timers.timers[i];
            long long left;

            if (t->state != LE_TIMER_STATE_PENDING || t->kind != LE_TIMER_COUNTDOWN)
                continue;
            left = t->due_monotonic_ms - now_ms;
            if (left < 0)
                left = 0;
            if (best < 0 || left < best) {
                best = left;
                end_ms = t->due_monotonic_ms;
                total_ms = t->duration_ms > 0 ? t->duration_ms : left;
                paused = 0;
            }
        }
        for (i = 0; i < REMOTE_TIMER_MAX; ++i) {
            const struct remote_timer *t = &ctx->remote_timers[i];
            long long left;

            if (t->state != LE_TIMER_STATE_PENDING || !t->total_seconds)
                continue;
            left = t->seconds_left * 1000LL;
            if (t->is_active) {
                left -= now_ms - t->updated_ms;
                if (left < 0)
                    left = 0;
            }
            /* Running timers come before paused ones. */
            if (best < 0 || (paused && t->is_active) ||
                (paused == !t->is_active && left < best)) {
                best = left;
                paused = !t->is_active;
                end_ms = paused ? left : now_ms + left;
                total_ms = t->total_seconds * 1000LL;
            }
        }
        if (best >= 0)
            kind = 1;
        if (total_ms < 1)
            total_ms = 1;
    }
    if (kind == ctx->led_kind &&
        (kind != 1 ||
         (paused == ctx->led_paused && total_ms == ctx->led_total_ms &&
          llabs(end_ms - ctx->led_end_ms) < LED_TIMER_DRIFT_MS)) &&
        (kind == 0 || now_ms - ctx->led_sent_ms < LED_TIMER_REFRESH_MS))
        return;
    if (ctx->led_retry_ms && now_ms < ctx->led_retry_ms)
        return;
    if (kind == 0)
        snprintf(args, sizeof(args), "{\"active\":false}");
    else if (kind == 2)
        snprintf(args, sizeof(args), "{\"active\":true,\"ringing\":true}");
    else {
        long long left = paused ? end_ms : end_ms - now_ms;

        if (left < 0)
            left = 0;
        if (left > total_ms)
            total_ms = left;
        snprintf(args, sizeof(args),
                 "{\"active\":true,\"remaining_ms\":%lld,\"total_ms\":%lld,\"paused\":%s}",
                 left, total_ms, paused ? "true" : "false");
    }
    adapter = le_adapter_connect(ctx->led_sock, LED_TIMEOUT_MS);
    if (adapter) {
        le_adapter_set_io_timeout(adapter, LED_TIMEOUT_MS);
        if (le_adapter_call(adapter, "timer", args, NULL, 0) == LE_ADAPTER_OK) {
            le_adapter_close(adapter);
            ctx->led_kind = kind;
            ctx->led_paused = paused;
            ctx->led_end_ms = end_ms;
            ctx->led_total_ms = total_ms;
            ctx->led_retry_ms = 0;
            ctx->led_sent_ms = now_ms;
            return;
        }
        le_adapter_close(adapter);
    }
    ctx->led_retry_ms = now_ms + LED_TIMER_RETRY_MS;
}

#include "timerd_alarm.inc"

/* -------------------------------- ringing ------------------------------- */

static void audio_cue(struct context *ctx)
{
    struct le_adapter *adapter;
    char args[128];
    char reply[256];
    int result, custom = 0;

#ifdef LE_TIMERD_TESTING
    if (le_timerd_test_block_audio_ms > 0) {
        le_timerd_test_monotonic_ms += le_timerd_test_block_audio_ms;
        le_timerd_test_block_audio_ms = 0;
        return;
    }
#endif
    adapter = le_adapter_connect(ctx->audio_sock, AUDIO_TIMEOUT_MS);
    if (!adapter) {
        le_log_warn("timerd: audio daemon unavailable; timer is silent");
        return;
    }
    le_adapter_set_io_timeout(adapter, AUDIO_TIMEOUT_MS);
    /* The owner's own ring, when one is selected. A sound longer than the
       ring period answers busy and simply rings back to back; only "no
       sound selected" or a failure falls back to the built-in cue. */
    reply[0] = '\0';
    result = alarm_ring_beep_only(ctx) ? LE_ADAPTER_ERR_IO
             : le_adapter_call(adapter, "event_sound", "{\"event\":\"timer\"}",
                               reply, sizeof(reply));
    if (result == LE_ADAPTER_OK &&
        json_get_top_level_bool(reply, strlen(reply), "custom", &custom) == 1 &&
        custom) {
        ctx->custom_ring = 1;
        le_adapter_close(adapter);
        return;
    }
    ctx->custom_ring = 0;
    /* priority: an alarm still rings while do-not-disturb silences chimes. */
    snprintf(args, sizeof(args),
             "{\"first_hz\":%d,\"second_hz\":%d,\"ms\":%d,\"priority\":true,\"ring\":true}",
             RING_LOW_HZ, RING_HIGH_HZ, RING_CUE_MS);
    result = le_adapter_call(adapter, "cue", args, NULL, 0);
    if (result != LE_ADAPTER_OK)
        le_log_warn("timerd: audio cue failed (%d)", result);
    le_adapter_close(adapter);
}

static void audio_ring_stop(struct context *ctx)
{
    struct le_adapter *adapter;

    if (!ctx->custom_ring)
        return;
    ctx->custom_ring = 0;
    adapter = le_adapter_connect(ctx->audio_sock, AUDIO_TIMEOUT_MS);
    if (!adapter)
        return;
    le_adapter_set_io_timeout(adapter, AUDIO_TIMEOUT_MS);
    (void)le_adapter_call(adapter, "event_sound_stop",
                          "{\"event\":\"timer\"}", NULL, 0);
    le_adapter_close(adapter);
}

/* ----------------------------- sunrise light ---------------------------- */

static int sunrise_load(struct context *ctx)
{
    FILE *file = fopen(ctx->sunrise_path, "r");
    int value = 0;

    if (!file) {
        /* Never set: a 15 minute sunrise, the default since wake-up alarms
           (2026-12-08). */
        ctx->sunrise_minutes = 15;
        return 0;
    }
    if (fscanf(file, "%d", &value) != 1 ||
        !le_timer_sunrise_minutes_valid(value)) {
        le_log_warn("timerd: ignoring invalid sunrise setting");
        value = 0;
    }
    fclose(file);
    ctx->sunrise_minutes = value;
    return 0;
}

static int sunrise_save(const struct context *ctx, int minutes)
{
    char temp[256];
    FILE *file;

    if (snprintf(temp, sizeof(temp), "%s.tmp", ctx->sunrise_path) >=
        (int)sizeof(temp))
        return -1;
    file = fopen(temp, "w");
    if (!file)
        return -1;
    if (fprintf(file, "%d\n", minutes) < 0 || fflush(file) != 0 ||
        fsync(fileno(file)) != 0) {
        fclose(file);
        unlink(temp);
        return -1;
    }
    if (fclose(file) != 0 || rename(temp, ctx->sunrise_path) != 0) {
        unlink(temp);
        return -1;
    }
    return 0;
}

/* Best effort: a missing or busy ledd means no fade, never a missed alarm. */
static void sunrise_send(const struct context *ctx, const char *args)
{
    struct le_adapter *adapter;
    int result;

    adapter = le_adapter_connect(ctx->led_sock, LED_TIMEOUT_MS);
    if (!adapter) {
        le_log_warn("timerd: LED daemon unavailable; no sunrise fade");
        return;
    }
    le_adapter_set_io_timeout(adapter, LED_TIMEOUT_MS);
    result = le_adapter_call(adapter, "sunrise", args, NULL, 0);
    if (result != LE_ADAPTER_OK)
        le_log_warn("timerd: sunrise command failed (%d)", result);
    le_adapter_close(adapter);
}

/*
 * Hold the stop word while a timer or alarm rings, so a bare "stop" can end
 * it. Best effort: without waked there is no stop word, and the ring still
 * ends by button, voice or its own limit. Whoever hears the stop sends
 * dismiss_all here.
 */
static void stop_hold_tick(struct context *ctx, long long now_ms)
{
    struct le_adapter *adapter;
    int want = ringing_count(ctx) > 0;
    int result;

    if (want == ctx->stop_held && (!want || now_ms < ctx->stop_refresh_ms))
        return;
    if (now_ms < ctx->stop_retry_ms)
        return;
    adapter = le_adapter_connect(ctx->wake_sock, LED_TIMEOUT_MS);
    if (!adapter) {
        ctx->stop_retry_ms = now_ms + 2000;
        return;
    }
    le_adapter_set_io_timeout(adapter, LED_TIMEOUT_MS);
    result = le_adapter_call(adapter, "set_stop",
                             want ? "{\"owner\":\"timer\",\"active\":true}"
                                  : "{\"owner\":\"timer\",\"active\":false}",
                             NULL, 0);
    le_adapter_close(adapter);
    if (result != LE_ADAPTER_OK) {
        ctx->stop_retry_ms = now_ms + 2000;
        return;
    }
    ctx->stop_held = want;
    ctx->stop_refresh_ms = now_ms + 20000;
}

/*
 * Start the fade when a pending alarm enters its lead window, and end it when
 * that alarm is dismissed, snoozed, cancelled or its ring runs out. A snooze
 * or a repeat moves the due instant, a one-off is cleared: either ends the
 * fade. The fade runs over the whole lead, then holds warm white until then.
 */
static void sunrise_tick(struct context *ctx, long long now_epoch)
{
    if (ctx->sunrise_active) {
        const struct le_timer *timer =
            le_timer_find(&ctx->timers, ctx->sunrise_id);

        if (ctx->sunrise_minutes <= 0 || !timer ||
            timer->due_epoch != ctx->sunrise_due) {
            sunrise_send(ctx, "{\"action\":\"stop\"}");
            ctx->sunrise_active = 0;
        }
        return;
    }
    if (le_timer_sunrise_due(&ctx->timers, now_epoch, ctx->sunrise_minutes,
                             &ctx->sunrise_id, &ctx->sunrise_due)) {
        char args[96];

        snprintf(args, sizeof(args),
                 "{\"action\":\"start\",\"seconds\":%d}",
                 ctx->sunrise_minutes * 60);
        sunrise_send(ctx, args);
        ctx->sunrise_active = 1;
    }
}

static void ring_tick(struct context *ctx, long long now_ms)
{
    remote_ring_expire(ctx, now_ms);
    if (ringing_count(ctx) <= 0) {
        ctx->next_ring_ms = 0;
        ctx->music_state = MUSIC_NONE;
        audio_ring_stop(ctx);
        return;
    }
    if (now_ms < ctx->next_ring_ms)
        return;
    if (!alarm_ring_audible(ctx, now_ms)) {
        /* Music is coming or playing: look again shortly. */
        audio_ring_stop(ctx);
        ctx->next_ring_ms = now_ms + 500;
        return;
    }
    audio_cue(ctx);
    /* audio_cue may block on the adapter socket. Refresh the timestamp so the
       next cue and any save in this cycle use the current monotonic time. */
    now_ms = monotonic_ms();
    ctx->next_ring_ms = now_ms + RING_PERIOD_MS;
}

/*
 * A due reminder is said once and cleared, not rung. The label is read before
 * the dismiss because a one-off reminder leaves the schedule with it, and a
 * repeating one moves to its next occurrence. Speech goes through ttsd, the
 * same path the agent uses; if ttsd is down the reminder is logged and dropped
 * rather than held back.
 */
static void announce_reminder(struct context *ctx, unsigned int id,
                              long long now_epoch)
{
    char label[LE_TIMER_LABEL_MAX];
    char text[REMINDER_TEXT_MAX];
    char escaped[REMINDER_TEXT_MAX * 6];
    char args[REMINDER_TEXT_MAX * 6 + 32];
    struct le_timer *timer = le_timer_find(&ctx->timers, id);
    struct le_adapter *tts;
    struct timespec gap = { REMINDER_CHIME_GAP_MS / 1000,
                            (REMINDER_CHIME_GAP_MS % 1000) * 1000000L };
    int rc;

    if (!timer)
        return;
    snprintf(label, sizeof(label), "%s", timer->label);
    (void)le_timer_dismiss_at(&ctx->timers, id, now_epoch);
    ctx->dirty = 1;
    le_log_info("timerd: reminder %u is due", id);

    audio_cue(ctx);
    nanosleep(&gap, NULL);

    snprintf(text, sizeof(text), "Reminder: %s", label[0] ? label : "your reminder");
    json_escape(escaped, sizeof(escaped), text);
    snprintf(args, sizeof(args), "{\"text\":\"%s\"}", escaped);
    tts = le_adapter_connect(ctx->tts_socket, AUDIO_TIMEOUT_MS);
    if (!tts) {
        le_log_warn("timerd: speech daemon unavailable; reminder %u is silent", id);
        return;
    }
    le_adapter_set_io_timeout(tts, AUDIO_TIMEOUT_MS);
    rc = le_adapter_call(tts, "speak", args, NULL, 0);
    if (rc != LE_ADAPTER_OK)
        le_log_warn("timerd: reminder speech failed (%d)", rc);
    le_adapter_close(tts);
}

/* ------------------------------- commands ------------------------------- */

static int timers_json(struct context *ctx, char *out, size_t size)
{
    long long now_ms = monotonic_ms();
    long long now_epoch = wall_epoch();
    size_t used = 0;
    size_t i;
    int first = 1;
    int written;

    written = snprintf(out, size, "{\"timers\":[");
    if (written < 0 || (size_t)written >= size)
        return -1;
    used = (size_t)written;

    for (i = 0; i < LE_TIMER_MAX; ++i) {
        const struct le_timer *timer = &ctx->timers.timers[i];
        char label[LE_TIMER_LABEL_MAX * 2];
        long long remaining;
        int hour;
        int minute;

        if (timer->state == LE_TIMER_STATE_FREE)
            continue;
        if (timer->kind == LE_TIMER_ALARM)
            remaining = timer->due_epoch - now_epoch;
        else
            remaining = (timer->due_monotonic_ms - now_ms) / 1000LL;
        if (remaining < 0)
            remaining = 0;
        json_escape(label, sizeof(label), timer->label);

        if (timer->kind == LE_TIMER_ALARM) {
            /* A repeating alarm reports the time it is set for, not the due
               instant of a snooze. A one-off reports the local time it rings.
               A reminder always carries the time it was set for. */
            if (timer->repeat_days || timer->reminder) {
                hour = timer->hour;
                minute = timer->minute;
            } else {
                time_t at = (time_t)timer->due_epoch;
                struct tm local;

                if (localtime_r(&at, &local)) {
                    hour = local.tm_hour;
                    minute = local.tm_min;
                } else {
                    hour = -1;
                    minute = -1;
                }
            }
        } else {
            hour = -1;
            minute = -1;
        }
        written = snprintf(out + used, size - used,
                           "%s{\"id\":%u,\"kind\":\"%s\",\"state\":\"%s\","
                           "\"seconds_remaining\":%lld,\"label\":\"%s\","
                           "\"repeat_days\":%u,\"hour\":%d,\"minute\":%d}",
                           first ? "" : ",", timer->id,
                           timer->kind != LE_TIMER_ALARM ? "countdown"
                           : timer->reminder ? "reminder" : "alarm",
                           timer->state == LE_TIMER_STATE_RINGING
                               ? "ringing" : "pending",
                           remaining, label,
                           timer->kind == LE_TIMER_ALARM ? timer->repeat_days : 0U,
                           hour, minute);
        if (written < 0 || (size_t)written >= size - used)
            return -1;
        used += (size_t)written;
        first = 0;
    }
    /* Keep the legacy local array and count valid for Local/Custom parsers. */
    written = snprintf(out + used, size - used,
                       "],\"ringing\":%d,\"missed\":%u,\"remote_timers\":[",
                       le_timer_ringing_count(&ctx->timers), ctx->timers.missed);
    if (written < 0 || (size_t)written >= size - used)
        return -1;
    used += (size_t)written;
    first = 1;
    for (i = 0; i < REMOTE_TIMER_MAX; ++i) {
        const struct remote_timer *timer = &ctx->remote_timers[i];
        char name[REMOTE_TIMER_NAME_MAX * 6];
        char external_id[REMOTE_TIMER_ID_MAX * 6];
        if (timer->state == LE_TIMER_STATE_FREE)
            continue;
        json_escape(name, sizeof(name), timer->name);
        json_escape(external_id, sizeof(external_id), timer->external_id);
        written = snprintf(out + used, size - used,
                           "%s{\"kind\":\"remote\",\"external_id\":\"%s\","
                           "\"name\":\"%s\",\"state\":\"%s\",\"total_seconds\":%u,"
                           "\"seconds_left\":%u,\"is_active\":%s}",
                           first ? "" : ",", external_id, name,
                           timer->state == LE_TIMER_STATE_RINGING ? "ringing" :
                               timer->is_active ? "pending" : "paused",
                           timer->total_seconds, timer->seconds_left,
                           timer->is_active ? "true" : "false");
        if (written < 0 || (size_t)written >= size - used)
            return -1;
        used += (size_t)written;
        first = 0;
    }
    written = snprintf(out + used, size - used,
                       "],\"remote_ringing\":%d}", remote_ringing_count(ctx));
    if (written < 0 || (size_t)written >= size - used)
        return -1;
    return 0;
}

static const char *add_error(int result)
{
    switch (result) {
    case LE_TIMER_ERR_FULL:
        return "no free timer slots";
    case LE_TIMER_ERR_RANGE:
        return "time out of range";
    case LE_TIMER_ERR_CLOCK:
        return "clock not synchronised yet";
    default:
        return "cannot add timer";
    }
}

/* Native ESPHome timer event enum: STARTED=0, UPDATED=1, CANCELLED=2,
   FINISHED=3. Validate the entire event before touching state; never truncate
   identifiers or allow a nested/duplicate field to select a different timer. */
static int remote_event(struct context *ctx, const char *args,
                        unsigned long id, char *out, size_t size)
{
    static const char *const keys[] = {
        "event_type", "timer_id", "name", "total_seconds", "seconds_left", "is_active"
    };
    struct remote_timer value;
    struct remote_timer *timer = NULL, *free_timer = NULL;
    long long type, total, left;
    size_t i, length;

    memset(&value, 0, sizeof(value));
    if (!args || !json_valid_object(args, strlen(args)))
        return le_adapter_respond_err(out, size, id, "invalid remote timer event");
    length = strlen(args);
    for (i = 0; i < sizeof(keys) / sizeof(keys[0]); ++i)
        if (json_duplicate_key(args, length, keys[i]))
            return le_adapter_respond_err(out, size, id, "duplicate remote timer field");
    if (json_get_int64_top_level(args, "event_type", &type) != 1 || type < 0 || type > 3 ||
        json_get_string_top_level(args, "timer_id", value.external_id,
                                  sizeof(value.external_id)) != 1 || !value.external_id[0] ||
        json_get_string_top_level(args, "name", value.name, sizeof(value.name)) != 1 ||
        json_get_int64_top_level(args, "total_seconds", &total) != 1 || total < 0 || total > UINT_MAX ||
        json_get_int64_top_level(args, "seconds_left", &left) != 1 || left < 0 || left > total ||
        json_get_top_level_bool(args, length, "is_active", &value.is_active) != 1)
        return le_adapter_respond_err(out, size, id, "invalid remote timer event");
    value.total_seconds = (unsigned int)total;
    value.seconds_left = (unsigned int)left;
    for (i = 0; i < REMOTE_TIMER_MAX; ++i) {
        struct remote_timer *candidate = &ctx->remote_timers[i];
        if (candidate->state == LE_TIMER_STATE_FREE) {
            if (!free_timer)
                free_timer = candidate;
        } else if (!strcmp(candidate->external_id, value.external_id)) {
            timer = candidate;
        }
    }
    if (type != 0 && !timer)
        return le_adapter_respond_err(out, size, id, "no such remote timer");
    if (type == 2) {
        memset(timer, 0, sizeof(*timer));
    } else if (type == 3) {
        /* Repeated FINISHED must not extend the bounded ringing lifetime. */
        if (timer->state != LE_TIMER_STATE_RINGING) {
            value.ring_started_ms = monotonic_ms();
            ctx->next_ring_ms = 0;
        } else {
            value.ring_started_ms = timer->ring_started_ms;
        }
        value.state = LE_TIMER_STATE_RINGING;
        value.is_active = 0;
        *timer = value;
    } else {
        if (!timer)
            timer = free_timer;
        if (!timer)
            return le_adapter_respond_err(out, size, id, "no free remote timer slots");
        /* A late update cannot silence or reset an already finished ring. A
           STARTED event explicitly starts a new lifetime for that same id. */
        if (type == 1 && timer->state == LE_TIMER_STATE_RINGING) {
            value.state = LE_TIMER_STATE_RINGING;
            value.ring_started_ms = timer->ring_started_ms;
            value.is_active = 0;
        } else {
            value.state = LE_TIMER_STATE_PENDING;
        }
        value.updated_ms = monotonic_ms();
        *timer = value;
    }
    return le_adapter_respond_ok(out, size, id, "{}");
}

/* The optional "kind" filter on next and cancel_all: "" matches everything. */
static int kind_valid(const char *kind)
{
    return !kind[0] || !strcmp(kind, "alarm") || !strcmp(kind, "countdown") ||
           !strcmp(kind, "reminder");
}

/* "alarm" selects alarms only, so cancelling an alarm cannot cancel a
   reminder, and the reverse. */
static int kind_matches(const struct le_timer *timer, const char *kind)
{
    if (!kind[0])
        return 1;
    if (timer->kind != LE_TIMER_ALARM)
        return !strcmp(kind, "countdown");
    return !strcmp(kind, timer->reminder ? "reminder" : "alarm");
}

/* The optional "sound" (auto, beep or music) and "tag" of a new alarm.
   Returns -1 when either is present but invalid. */
static int alarm_extras_parse(const char *args, int *sound, char *tag,
                              size_t tag_size)
{
    char name[16];
    int r;

    *sound = LE_ALARM_SOUND_AUTO;
    tag[0] = '\0';
    if (!args)
        return 0;
    r = json_get_string_top_level(args, "sound", name, sizeof(name));
    if (r < 0 || (r == 1 && (*sound = alarm_sound_from_name(name)) < 0))
        return -1;
    r = json_get_string_top_level(args, "tag", tag, tag_size);
    if (r < 0 || !le_timer_tag_valid(tag))
        return -1;
    return 0;
}

static void alarm_extras_apply(struct context *ctx, unsigned int created,
                               int sound, const char *tag)
{
    if (sound == LE_ALARM_SOUND_AUTO && !tag[0])
        return;
    (void)le_timer_set_extras(&ctx->timers, created, sound,
                              sound == LE_ALARM_SOUND_MUSIC ? MUSIC_RING_SECONDS : 0,
                              tag);
}

static int dispatch(struct context *ctx, const char *cmd, const char *args,
                    unsigned long id, char *out, size_t size)
{
    char data[LE_ADAPTER_MSG_MAX];
    char label[LE_TIMER_LABEL_MAX];
    int value = 0;
    long long wide_value = 0;
    int label_result = 0;

    /* A request that computes a due time must see the current zone. */
    zone_follow(ctx);
    if (!strcmp(cmd, "remote_event"))
        return remote_event(ctx, args, id, out, size);
    if (!strcmp(cmd, "remote_clear")) {
        memset(ctx->remote_timers, 0, sizeof(ctx->remote_timers));
        return le_adapter_respond_ok(out, size, id, "{}");
    }
    if (!strcmp(cmd, "sunrise_get") || !strcmp(cmd, "alarm_settings_get")) {
        (void)alarm_settings_json(ctx, data, sizeof(data));
        return le_adapter_respond_ok(out, size, id, data);
    }
    /* Any of volume (0 = keep the volume as it is, else 1-100), ramp_seconds
       (0-300) and snooze_minutes (1-30); the others keep their values. */
    if (!strcmp(cmd, "alarm_settings_set")) {
        long long v;
        int volume = ctx->alarm_volume, ramp = ctx->alarm_ramp,
            snooze = ctx->alarm_snooze, given = 0, r;

        if (!args)
            return le_adapter_respond_err(out, size, id, "no settings given");
        if ((r = json_get_int64_top_level(args, "volume", &v)) == 1 && v >= 0 && v <= 100) {
            volume = (int)v;
            ++given;
        } else if (r != 0)
            return le_adapter_respond_err(out, size, id, "volume must be 0 to 100");
        if ((r = json_get_int64_top_level(args, "ramp_seconds", &v)) == 1 && v >= 0 &&
            v <= ALARM_RAMP_MAX) {
            ramp = (int)v;
            ++given;
        } else if (r != 0)
            return le_adapter_respond_err(out, size, id, "ramp_seconds must be 0 to 300");
        if ((r = json_get_int64_top_level(args, "snooze_minutes", &v)) == 1 && v >= 1 &&
            v <= ALARM_SNOOZE_MAX) {
            snooze = (int)v;
            ++given;
        } else if (r != 0)
            return le_adapter_respond_err(out, size, id, "snooze_minutes must be 1 to 30");
        if (!given)
            return le_adapter_respond_err(out, size, id, "no settings given");
        if (alarm_settings_save(ctx, volume, ramp, snooze) != 0)
            return le_adapter_respond_err(out, size, id,
                                          "alarm settings could not be saved");
        ctx->alarm_volume = volume;
        ctx->alarm_ramp = ramp;
        ctx->alarm_snooze = snooze;
        (void)alarm_settings_json(ctx, data, sizeof(data));
        return le_adapter_respond_ok(out, size, id, data);
    }
    /* Home Assistant started (playing true) or could not start (false) the
       music for the music alarms ringing now. */
    if (!strcmp(cmd, "alarm_music")) {
        int playing = 0;

        if (!args || json_get_top_level_bool(args, strlen(args), "playing", &playing) != 1)
            return le_adapter_respond_err(out, size, id, "alarm_music requires playing");
        if (!local_alarm_ringing(ctx))
            return le_adapter_respond_ok(out, size, id, "{\"ringing\":false}");
        if (playing && ctx->music_state != MUSIC_FALLBACK) {
            ctx->music_state = MUSIC_PLAYING;
            ctx->music_since_ms = monotonic_ms();
            audio_ring_stop(ctx);
        } else if (!playing) {
            ctx->music_state = MUSIC_FALLBACK;
            ctx->next_ring_ms = 0;
        }
        return le_adapter_respond_ok(out, size, id, "{\"ringing\":true}");
    }
    if (!strcmp(cmd, "sunrise_set")) {
        long long minutes = 0;

        if (!args || json_get_int64_top_level(args, "lead_minutes", &minutes) != 1 ||
            !le_timer_sunrise_minutes_valid(minutes))
            return le_adapter_respond_err(out, size, id,
                "lead_minutes must be 0 or 5 to 30");
        if (sunrise_save(ctx, (int)minutes) != 0)
            return le_adapter_respond_err(out, size, id,
                "sunrise setting could not be saved");
        /* A change to 0 ends a running fade on the next tick. */
        ctx->sunrise_minutes = (int)minutes;
        (void)alarm_settings_json(ctx, data, sizeof(data));
        return le_adapter_respond_ok(out, size, id, data);
    }

    label[0] = '\0';
    if (args)
        label_result = json_get_string(args, "label", label, sizeof(label));
    if (label_result < 0)
        return le_adapter_respond_err(out, size, id,
                                      "label is missing, invalid, or too long");

    if (!strcmp(cmd, "status") || !strcmp(cmd, "list")) {
        /* Reserve the adapter envelope (including a full unsigned-long id).
           Oversize status must return an error, not a truncated/no response. */
        size_t data_size = sizeof(data) - 64;
        if (size < sizeof(data))
            data_size = size > 64 ? size - 64 : 0;
        if (timers_json(ctx, data, data_size) != 0)
            return le_adapter_respond_err(out, size, id, "too many timers");
        return le_adapter_respond_ok(out, size, id, data);
    }

    if (!strcmp(cmd, "add")) {
        unsigned int created = 0;
        int result;

        if (!args || json_get_int64(args, "seconds", &wide_value) != 1)
            return le_adapter_respond_err(out, size, id,
                                          "add requires seconds");
        result = le_timer_add_countdown(&ctx->timers, wide_value, label,
                                        monotonic_ms(), &created);
        if (result != LE_TIMER_OK)
            return le_adapter_respond_err(out, size, id, add_error(result));
        ctx->dirty = 1;
        snprintf(data, sizeof(data), "{\"id\":%u}", created);
        le_log_info("timerd: countdown %u for %lld s", created, wide_value);
        return le_adapter_respond_ok(out, size, id, data);
    }

    /* A weekly alarm: hour, minute and a day mask, bit 0 Sunday. The daemon
       owns the next-occurrence rule so every caller agrees on it. */
    if (!strcmp(cmd, "add_repeat")) {
        unsigned int created = 0;
        int hour = -1, minute = -1, days = 0;
        int result, sound;
        char tag[LE_TIMER_TAG_MAX];

        if (alarm_extras_parse(args, &sound, tag, sizeof(tag)) < 0)
            return le_adapter_respond_err(out, size, id,
                "sound must be auto, beep or music, and tag 0-23 of A-Z a-z 0-9 - _");
        if (!args || json_get_int(args, "hour", &hour) != 1 ||
            json_get_int(args, "minute", &minute) != 1 ||
            json_get_int(args, "days", &days) != 1)
            return le_adapter_respond_err(out, size, id,
                                          "add_repeat requires hour, minute and days");
        result = le_timer_add_repeat_alarm(&ctx->timers, hour, minute,
                                           (unsigned int)days, label,
                                           wall_epoch(), &created);
        if (result != LE_TIMER_OK)
            return le_adapter_respond_err(out, size, id, add_error(result));
        alarm_extras_apply(ctx, created, sound, tag);
        ctx->dirty = 1;
        snprintf(data, sizeof(data), "{\"id\":%u}", created);
        le_log_info("timerd: repeating alarm %u at %02d:%02d days 0x%02x",
                    created, hour, minute, days);
        return le_adapter_respond_ok(out, size, id, data);
    }

    /* Snooze every ringing alarm for the fixed snooze period. Countdowns are
       not snoozed; a countdown that rings is stopped with dismiss. */
    if (!strcmp(cmd, "snooze")) {
        unsigned int ids[LE_TIMER_MAX];
        struct le_timer copies[LE_TIMER_MAX];
        int n = alarm_ringing_ids(ctx, ids, copies);
        int snoozed = le_timer_snooze_ringing_for(&ctx->timers, wall_epoch(),
                                                  ctx->alarm_snooze * 60);

        if (snoozed) {
            ctx->dirty = 1;
            alarm_after_command(ctx, "snoozed", ids, copies, n);
        }
        snprintf(data, sizeof(data), "{\"snoozed\":%d}", snoozed);
        return le_adapter_respond_ok(out, size, id, data);
    }

    /* A spoken reminder at hour:minute, repeating on days (zero for once). */
    if (!strcmp(cmd, "add_reminder")) {
        unsigned int created = 0;
        int hour = -1, minute = -1, days = 0;
        int result;

        if (!args || json_get_int(args, "hour", &hour) != 1 ||
            json_get_int(args, "minute", &minute) != 1 ||
            json_get_int(args, "days", &days) != 1)
            return le_adapter_respond_err(out, size, id,
                                          "add_reminder requires hour, minute and days");
        result = le_timer_add_reminder(&ctx->timers, hour, minute,
                                       (unsigned int)days, label, wall_epoch(),
                                       &created);
        if (result != LE_TIMER_OK)
            return le_adapter_respond_err(out, size, id, add_error(result));
        ctx->dirty = 1;
        snprintf(data, sizeof(data), "{\"id\":%u}", created);
        le_log_info("timerd: reminder %u at %02d:%02d days 0x%02x",
                    created, hour, minute, days);
        return le_adapter_respond_ok(out, size, id, data);
    }

    if (!strcmp(cmd, "add_alarm")) {
        unsigned int created = 0;
        int result, sound;
        char tag[LE_TIMER_TAG_MAX];

        if (alarm_extras_parse(args, &sound, tag, sizeof(tag)) < 0)
            return le_adapter_respond_err(out, size, id,
                "sound must be auto, beep or music, and tag 0-23 of A-Z a-z 0-9 - _");
        /* Or hour and minute: once, at the next such local time. */
        if (args && json_get_int(args, "epoch", &value) < 1) {
            int hour = -1, minute = -1;
            long long due = 0;

            if (json_get_int(args, "hour", &hour) == 1 &&
                json_get_int(args, "minute", &minute) == 1 && hour >= 0 &&
                hour <= 23 && minute >= 0 && minute <= 59) {
                if (le_timer_next_alarm_epoch(wall_epoch(), hour, minute, &due) !=
                    LE_TIMER_OK)
                    return le_adapter_respond_err(out, size, id,
                                                  add_error(LE_TIMER_ERR_CLOCK));
                value = (int)due;
            }
        }
        if (!args || value < 1)
            return le_adapter_respond_err(out, size, id,
                                          "add_alarm requires epoch, or hour and minute");
        result = le_timer_add_alarm(&ctx->timers, value, label, wall_epoch(),
                                    &created);
        if (result != LE_TIMER_OK)
            return le_adapter_respond_err(out, size, id, add_error(result));
        alarm_extras_apply(ctx, created, sound, tag);
        ctx->dirty = 1;
        snprintf(data, sizeof(data), "{\"id\":%u}", created);
        le_log_info("timerd: alarm %u at %d", created, value);
        return le_adapter_respond_ok(out, size, id, data);
    }

    /*
     * Two commands that exist so callers do not have to parse the list and
     * re-derive what the daemon already knows. Voice control needs "cancel
     * everything" and "how long is left", and doing that by scraping the
     * status array in the caller would duplicate the schedule's rules
     * outside the schedule.
     */
    if (!strcmp(cmd, "cancel_all")) {
        size_t i;
        int cancelled = 0;
        char kind[16] = "";
        int kind_result = args ? json_get_string(args, "kind", kind, sizeof(kind)) : 0;

        if (kind_result < 0 || !kind_valid(kind_result == 1 ? kind : ""))
            return le_adapter_respond_err(out, size, id,
                                          "kind must be alarm, countdown or reminder");
        for (i = 0; i < LE_TIMER_MAX; ++i) {
            if (ctx->timers.timers[i].state != LE_TIMER_STATE_PENDING ||
                !kind_matches(&ctx->timers.timers[i], kind_result == 1 ? kind : ""))
                continue;
            memset(&ctx->timers.timers[i], 0,
                   sizeof(ctx->timers.timers[i]));
            ++cancelled;
        }
        if (cancelled)
            ctx->dirty = 1;
        snprintf(data, sizeof(data), "{\"cancelled\":%d}", cancelled);
        return le_adapter_respond_ok(out, size, id, data);
    }

    /* The soonest pending timer, and how many there are. */
    if (!strcmp(cmd, "next")) {
        long long now_ms = monotonic_ms();
        long long now_epoch = wall_epoch();
        long long soonest = -1;
        unsigned int soonest_id = 0;
        char label[LE_TIMER_LABEL_MAX * 2] = "";
        char kind[16] = "";
        int kind_result = args ? json_get_string(args, "kind", kind, sizeof(kind)) : 0;
        int count = 0, countdowns = 0, remote = 0;
        size_t i;

        if (kind_result < 0 || !kind_valid(kind_result == 1 ? kind : ""))
            return le_adapter_respond_err(out, size, id,
                                          "kind must be alarm, countdown or reminder");
        for (i = 0; i < LE_TIMER_MAX; ++i) {
            const struct le_timer *timer = &ctx->timers.timers[i];
            long long remaining;

            if (timer->state != LE_TIMER_STATE_PENDING ||
                !kind_matches(timer, kind_result == 1 ? kind : ""))
                continue;
            ++count;
            if (timer->kind == LE_TIMER_ALARM)
                remaining = timer->due_epoch - now_epoch;
            else
                remaining = (timer->due_monotonic_ms - now_ms) / 1000LL;
            if (remaining < 0)
                remaining = 0;
            if (soonest < 0 || remaining < soonest) {
                soonest = remaining;
                soonest_id = timer->id;
                json_escape(label, sizeof(label), timer->label);
            }
        }
        /* countdowns and remote (Home Assistant timers, any state) let a
           caller such as esphomed's auto restart tell whether a reboot would
           lose a timer; they ignore the kind filter. */
        for (i = 0; i < LE_TIMER_MAX; ++i)
            if (ctx->timers.timers[i].state != LE_TIMER_STATE_FREE &&
                ctx->timers.timers[i].kind != LE_TIMER_ALARM)
                ++countdowns;
        for (i = 0; i < REMOTE_TIMER_MAX; ++i)
            if (ctx->remote_timers[i].state != LE_TIMER_STATE_FREE)
                ++remote;
        snprintf(data, sizeof(data),
                 "{\"count\":%d,\"id\":%u,\"seconds_remaining\":%lld,"
                 "\"label\":\"%s\",\"countdowns\":%d,\"remote\":%d}",
                 count, soonest_id, soonest < 0 ? 0 : soonest, label,
                 countdowns, remote);
        return le_adapter_respond_ok(out, size, id, data);
    }

    if (!strcmp(cmd, "cancel")) {
        size_t i;
        int matches = 0;
        unsigned int matched = 0;
        unsigned int timer_id = 0;
        int id_result = args ? json_get_uint(args, "id", &timer_id) : 0;

        if (id_result < 0 || (id_result > 0 && timer_id == 0))
            return le_adapter_respond_err(
                out, size, id, "cancel id must be a positive integer");
        if (id_result > 0) {
            char kind[16] = "";
            const struct le_timer *target = le_timer_find(&ctx->timers, timer_id);

            /* "kind":"alarm" (Home Assistant's cancel_alarm) never cancels
               a countdown or reminder that happens to have that id. */
            if (args && json_get_string(args, "kind", kind, sizeof(kind)) == 1 &&
                !strcmp(kind, "alarm") && (!target || !is_alarm(target)))
                return le_adapter_respond_err(out, size, id, "no such alarm");
            if (le_timer_cancel_at(&ctx->timers, timer_id, monotonic_ms(),
                                   wall_epoch()) !=
                LE_TIMER_OK)
                return le_adapter_respond_err(out, size, id,
                                              "no such timer");
            ctx->dirty = 1;
            return le_adapter_respond_ok(out, size, id, "{}");
        }
        if (label_result == 1 && label[0]) {
            for (i = 0; i < LE_TIMER_MAX; ++i) {
                if (ctx->timers.timers[i].state != LE_TIMER_STATE_PENDING ||
                    strcmp(ctx->timers.timers[i].label, label))
                    continue;
                ++matches;
                matched = ctx->timers.timers[i].id;
            }
            if (matches != 1)
                return le_adapter_respond_err(
                    out, size, id,
                    matches > 1 ? "timer label is ambiguous"
                                : "no such timer");
            if (le_timer_cancel_at(&ctx->timers, matched, monotonic_ms(),
                                   wall_epoch()) != LE_TIMER_OK)
                return le_adapter_respond_err(out, size, id,
                                              "no such timer");
            ctx->dirty = 1;
            return le_adapter_respond_ok(out, size, id, "{}");
        }
        return le_adapter_respond_err(out, size, id,
                                      "cancel requires id or label");
    }

    /* What "Alexa, stop" reaches. Silences every ring and leaves pending
       timers alone. */
    if (!strcmp(cmd, "dismiss") || !strcmp(cmd, "dismiss_all")) {
        int stopped;
        unsigned int dismiss_id = 0;
        int id_result = args ? json_get_uint(args, "id", &dismiss_id) : 0;
        unsigned int ids[LE_TIMER_MAX];
        struct le_timer copies[LE_TIMER_MAX];
        int n = alarm_ringing_ids(ctx, ids, copies);

        if (id_result < 0 || (id_result > 0 && dismiss_id == 0))
            return le_adapter_respond_err(out, size, id,
                                          "dismiss id must be a positive integer");
        if (id_result > 0)
            stopped = le_timer_dismiss_at(&ctx->timers, dismiss_id, wall_epoch());
        else
            stopped = le_timer_dismiss_all_at(&ctx->timers, wall_epoch()) +
                      remote_dismiss_all(ctx);
        if (stopped) {
            ctx->dirty = 1;
            alarm_after_command(ctx, "stopped", ids, copies, n);
        }
        snprintf(data, sizeof(data), "{\"dismissed\":%d}", stopped);
        return le_adapter_respond_ok(out, size, id, data);
    }

    return le_adapter_respond_err(out, size, id, "unknown command");
}

/* -------------------------------- server -------------------------------- */

static void close_client(struct context *ctx, int index)
{
    if (ctx->clients[index] >= 0)
        close(ctx->clients[index]);
    ctx->clients[index] = -1;
}

static void serve_client(struct context *ctx, int index)
{
    char message[LE_ADAPTER_MSG_MAX];
    char response[LE_ADAPTER_MSG_MAX];
    char cmd[64];
    char *args = NULL;
    unsigned long id = 0;
    ssize_t count;
    int length;

    count = read(ctx->clients[index], message, sizeof(message) - 1);
    if (count <= 0) {
        close_client(ctx, index);
        return;
    }
    message[count] = '\0';
    if (le_adapter_parse_request(message, cmd, sizeof(cmd), &args, &id) != 0) {
        length = le_adapter_respond_err(response, sizeof(response), id,
                                        "malformed request");
    } else {
        length = dispatch(ctx, cmd, args, id, response, sizeof(response));
    }
    if (length > 0 && write(ctx->clients[index], response, (size_t)length) < 0)
        close_client(ctx, index);
}

static void accept_client(struct context *ctx)
{
    int fd = le_adapter_accept(ctx->listen_fd);
    int i;

    if (fd < 0)
        return;
    for (i = 0; i < MAX_CLIENTS; ++i) {
        if (ctx->clients[i] < 0) {
            ctx->clients[i] = fd;
            return;
        }
    }
    close(fd);
}

int main(int argc, char **argv)
{
    struct context ctx;
    struct sigaction action;
    int i;

    memset(&ctx, 0, sizeof(ctx));
    ctx.socket_path = TIMER_SOCK;
    ctx.state_path = STATE_PATH;
    ctx.audio_sock = LE_ADAPTER_AUDIO_SOCK;
    ctx.tts_socket = TTS_SOCK;
    ctx.sunrise_path = SUNRISE_STATE_PATH;
    ctx.led_sock = LE_ADAPTER_LED_SOCK;
    ctx.wake_sock = LE_ADAPTER_WAKEWORD_SOCK;
    ctx.alarm_settings_path = ALARM_SETTINGS_PATH;
    ctx.alarm_status_path = ALARM_STATUS_PATH;
    ctx.dnd_path = NULL;
    ctx.ramp_saved = ctx.ramp_last = -1;
    ctx.listen_fd = -1;
    for (i = 0; i < MAX_CLIENTS; ++i)
        ctx.clients[i] = -1;

    le_log_init("timerd", argc, argv);
    for (i = 1; i < argc; ++i) {
        if (!strcmp(argv[i], "--socket") && i + 1 < argc)
            ctx.socket_path = argv[++i];
        else if (!strcmp(argv[i], "--state") && i + 1 < argc)
            ctx.state_path = argv[++i];
        else if (!strcmp(argv[i], "--audio-socket") && i + 1 < argc)
            ctx.audio_sock = argv[++i];
        else if (!strcmp(argv[i], "--tts-socket") && i + 1 < argc)
            ctx.tts_socket = argv[++i];
        else if (!strcmp(argv[i], "--sunrise-state") && i + 1 < argc)
            ctx.sunrise_path = argv[++i];
        else if (!strcmp(argv[i], "--wake-socket") && i + 1 < argc)
            ctx.wake_sock = argv[++i];
        else if (!strcmp(argv[i], "--led-socket") && i + 1 < argc)
            ctx.led_sock = argv[++i];
        else if (!strcmp(argv[i], "--alarm-settings") && i + 1 < argc)
            ctx.alarm_settings_path = argv[++i];
        else if (!strcmp(argv[i], "--alarm-status") && i + 1 < argc)
            ctx.alarm_status_path = argv[++i];
        else if (!strcmp(argv[i], "--dnd") && i + 1 < argc)
            ctx.dnd_path = argv[++i];
        else if (!strcmp(argv[i], "--foreground"))
            continue;
        else if (argv[i][0] == '-' && strncmp(argv[i], "--verbose", 9) &&
                 strncmp(argv[i], "--debug", 7) &&
                 strncmp(argv[i], "--quiet", 7)) {
            fprintf(stderr,
                    "usage: %s [--foreground] [--socket PATH] "
                    "[--state PATH] [--audio-socket PATH] [--tts-socket PATH]\n",
                    argv[0]);
            return 2;
        }
    }

    le_timer_set_init(&ctx.timers);
    (void)sunrise_load(&ctx);
    alarm_settings_load(&ctx);

    ctx.listen_fd = le_adapter_listen(ctx.socket_path);
    if (ctx.listen_fd < 0) {
        le_log_error("timerd: cannot listen on %s: %s", ctx.socket_path,
                     strerror(errno));
        return EXIT_FAILURE;
    }

    memset(&action, 0, sizeof(action));
    action.sa_handler = on_signal;
    sigemptyset(&action.sa_mask);
    sigaction(SIGTERM, &action, NULL);
    sigaction(SIGINT, &action, NULL);
    signal(SIGPIPE, SIG_IGN);

    le_log_info("timerd listening on %s", ctx.socket_path);

    while (!stop_requested) {
        struct pollfd fds[1 + MAX_CLIENTS];
        int slots[1 + MAX_CLIENTS];
        unsigned int fired[LE_TIMER_MAX];
        nfds_t nfds = 1;
        long long now_ms = monotonic_ms();
        long long now_epoch = wall_epoch();
        long long timeout;
        int count;
        int result;
        nfds_t j;

        if (!ctx.state_loaded && now_epoch >= LE_TIMER_CLOCK_VALID_EPOCH)
            (void)state_load(&ctx);
        zone_follow(&ctx);
        {
            /* A ring that ran its course with nobody stopping it is missed. */
            unsigned int was[LE_TIMER_MAX];
            struct le_timer copies[LE_TIMER_MAX];
            int n = alarm_ringing_ids(&ctx, was, copies), k;

            count = le_timer_step(&ctx.timers, now_ms, now_epoch, fired,
                                  LE_TIMER_MAX);
            for (k = 0; k < n; ++k)
                if (!alarm_still_ringing(&ctx, was[k]))
                    alarm_event(&ctx, "missed", &copies[k]);
        }
        if (count > 0) {
            int k;

            for (k = 0; k < count; ++k) {
                const struct le_timer *due;

                if (le_timer_is_reminder(&ctx.timers, fired[k])) {
                    announce_reminder(&ctx, fired[k], now_epoch);
                    continue;
                }
                due = le_timer_find(&ctx.timers, fired[k]);
                if (due && is_alarm(due))
                    alarm_event(&ctx, "ringing", due);
                le_log_info("timerd: timer %u is due", fired[k]);
                /* Ring at once rather than waiting out a period. */
                ctx.next_ring_ms = 0;
            }
            ctx.dirty = 1;
        }
        ring_tick(&ctx, now_ms);
        alarm_ramp_tick(&ctx, monotonic_ms());
        sunrise_tick(&ctx, now_epoch);
        stop_hold_tick(&ctx, monotonic_ms());
        led_timer_tick(&ctx, monotonic_ms());
        /* ring_tick may wait for audiod. Refresh both snapshots before a save
           and before deriving the poll deadline from the schedule. */
        now_ms = monotonic_ms();
        now_epoch = wall_epoch();
        save_if_dirty(&ctx, now_ms, now_epoch);
        if (ctx.state_loaded)
            alarm_status_tick(&ctx);

        fds[0].fd = ctx.listen_fd;
        fds[0].events = POLLIN;
        fds[0].revents = 0;
        slots[0] = -1;
        for (i = 0; i < MAX_CLIENTS; ++i) {
            if (ctx.clients[i] < 0)
                continue;
            fds[nfds].fd = ctx.clients[i];
            fds[nfds].events = POLLIN;
            fds[nfds].revents = 0;
            slots[nfds] = i;
            ++nfds;
        }

        timeout = timer_poll_timeout(&ctx, now_ms, now_epoch);
        if (!ctx.sunrise_active) {
            /* Wake for the start of a fade, not after it. */
            long long until_sunrise = le_timer_sunrise_timeout_ms(
                &ctx.timers, now_epoch, ctx.sunrise_minutes, timeout);

            if (until_sunrise < timeout)
                timeout = until_sunrise;
        }
        if (ctx.led_retry_ms || ctx.led_kind) {
            long long until_led = ctx.led_retry_ms ? ctx.led_retry_ms - now_ms
                                : ctx.led_sent_ms + LED_TIMER_REFRESH_MS - now_ms;

            if (until_led < 0)
                until_led = 0;
            if (until_led < timeout)
                timeout = until_led;
        }
        if (local_alarm_ringing(&ctx) && timeout > ALARM_RAMP_STEP_MS)
            timeout = ALARM_RAMP_STEP_MS;
        if (ringing_count(&ctx) > 0) {
            long long until_ring = ctx.next_ring_ms - now_ms;

            if (until_ring < 0)
                until_ring = 0;
            if (until_ring < timeout)
                timeout = until_ring;
        }

        result = poll(fds, nfds, (int)timeout);
        if (result < 0) {
            if (errno == EINTR)
                continue;
            le_log_error("timerd: poll failed: %s", strerror(errno));
            break;
        }
        if (fds[0].revents & POLLIN)
            accept_client(&ctx);
        for (j = 1; j < nfds; ++j) {
            if (slots[j] >= 0 && ctx.clients[slots[j]] >= 0 &&
                (fds[j].revents & (POLLIN | POLLERR | POLLHUP | POLLNVAL)))
                serve_client(&ctx, slots[j]);
        }
    }

    state_save(&ctx);
    for (i = 0; i < MAX_CLIENTS; ++i)
        close_client(&ctx, i);
    if (ctx.listen_fd >= 0)
        close(ctx.listen_fd);
    unlink(ctx.socket_path);
    le_log_info("timerd stopped");
    return EXIT_SUCCESS;
}
