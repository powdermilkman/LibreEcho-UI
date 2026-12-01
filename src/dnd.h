#ifndef LE_DND_H
#define LE_DND_H
/*
 * Do not disturb: one mode, one file.
 *
 * Every component that behaves differently while the owner does not want to
 * be disturbed reads the same settings from config/dnd.json and works out
 * from the local time whether the mode is on right now:
 *
 *   audiod    silences chimes, press tones, the wake chirp and voice tones
 *             (timers and alarms are priority and still ring)
 *   esphomed  declines Home Assistant announcements unless they are allowed,
 *             and publishes the mode to Home Assistant
 *   ledd      caps the ring to the quiet brightness, and shows the chosen
 *             ring while quiet (dim, off or a night light) with an optional
 *             front indicator dot
 *   web       edits the settings
 *
 * Nobody owns a clock or tells the others when the schedule starts or ends:
 * each reader evaluates le_dnd_active() itself, so the schedule works with
 * any one daemon down. Writers are the web daemon, esphomed (Home Assistant)
 * and ledd (the one-time migration below); each write is a complete file
 * replaced atomically.
 *
 * A manual change made while the schedule is enabled holds until the next
 * schedule boundary, the way phones do it: switched off at 23:00 inside a
 * 22:00-07:00 window, the mode comes back the next evening at 22:00.
 *
 * Migration: this replaces the do-not-disturb flag file, ledd's night mode
 * (a light-only schedule with its own brightness) and the sleep light. ledd
 * writes dnd.json from those the first time it starts without one; until
 * then le_dnd_load() derives the settings from the flag file alone, so a
 * device that had the old switch on stays quiet across the update.
 *
 * Header-only so the daemons that use it need no new link inputs, like
 * timezone.h. le_dnd_follow() keeps one cache per translation unit.
 */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#ifndef LE_DND_SETTINGS_PATH
#define LE_DND_SETTINGS_PATH "/data/libreecho/config/dnd.json"
#endif
#ifndef LE_DND_LEGACY_FLAG_PATH
#define LE_DND_LEGACY_FLAG_PATH "/data/libreecho/config/do-not-disturb"
#endif

#define LE_DND_RING_DIM 0
#define LE_DND_RING_OFF 1
#define LE_DND_RING_NIGHT_LIGHT 2
#define LE_DND_MANUAL_SCHEDULE (-1)
#define LE_DND_TEXT_MAX 512

struct le_dnd {
    int manual;              /* -1 follow the schedule, 0 off, 1 on */
    long long manual_until;  /* unix seconds the manual choice lasts; 0 = until changed */
    int schedule;            /* daily window enabled */
    int start_minute;        /* minutes after local midnight, 0..1439 */
    int end_minute;
    int ring;                /* LE_DND_RING_* */
    int pulse;               /* night light pulses slowly instead of glowing steadily */
    int quiet_brightness;    /* ring cap while on, 0..100 percent */
    int indicator;           /* front dot shows the mode is on */
    int announcements;       /* Home Assistant announcements still play */
};

/* The settings file: LIBREECHO_DND_PATH when set (tests), else LE_DND_SETTINGS_PATH. */
static inline const char *le_dnd_path(void)
{
    const char *path = getenv("LIBREECHO_DND_PATH");

    return path && path[0] ? path : LE_DND_SETTINGS_PATH;
}

static const char *const le_dnd_ring_names[3] = {"dim", "off", "night_light"};

static inline void le_dnd_defaults(struct le_dnd *d)
{
    memset(d, 0, sizeof(*d));
    d->manual = LE_DND_MANUAL_SCHEDULE;
    d->start_minute = 22 * 60;
    d->end_minute = 7 * 60;
    d->ring = LE_DND_RING_DIM;
    d->quiet_brightness = 12;
    d->indicator = 1;
}

static inline int le_dnd_ring_from_name(const char *name)
{
    int i;

    for (i = 0; i < 3; ++i)
        if (!strcmp(name, le_dnd_ring_names[i]))
            return i;
    return -1;
}

/* Inside the daily window at this minute of the local day. */
static inline int le_dnd_in_window(const struct le_dnd *d, int minute)
{
    if (!d->schedule || d->start_minute == d->end_minute)
        return 0;
    if (d->start_minute < d->end_minute)
        return minute >= d->start_minute && minute < d->end_minute;
    return minute >= d->start_minute || minute < d->end_minute;
}

static inline int le_dnd_schedule_active(const struct le_dnd *d, time_t now)
{
    struct tm tm;

    if (!d->schedule || !localtime_r(&now, &tm))
        return 0;
    return le_dnd_in_window(d, tm.tm_hour * 60 + tm.tm_min);
}

static inline int le_dnd_active(const struct le_dnd *d, time_t now)
{
    if (d->manual >= 0 && (d->manual_until <= 0 || (long long)now < d->manual_until))
        return d->manual;
    return le_dnd_schedule_active(d, now);
}

/* The next time after now that the schedule starts or ends, or 0 with no schedule. */
static inline time_t le_dnd_next_boundary(const struct le_dnd *d, time_t now)
{
    struct tm base;
    time_t best = 0;
    int k, day;

    if (!d->schedule || d->start_minute == d->end_minute || !localtime_r(&now, &base))
        return 0;
    for (k = 0; k < 2; ++k) {
        int minute = k ? d->end_minute : d->start_minute;

        for (day = 0; day < 3; ++day) {
            struct tm t = base;
            time_t at;

            t.tm_mday += day;
            t.tm_hour = minute / 60;
            t.tm_min = minute % 60;
            t.tm_sec = 0;
            t.tm_isdst = -1;
            at = mktime(&t);
            if (at != (time_t)-1 && at > now) {
                if (!best || at < best)
                    best = at;
                break;
            }
        }
    }
    return best;
}

/* The owner switched the mode on or off now. */
static inline void le_dnd_set(struct le_dnd *d, int on, time_t now)
{
    on = on ? 1 : 0;
    if (d->schedule && d->start_minute != d->end_minute) {
        if (on == le_dnd_schedule_active(d, now)) {
            d->manual = LE_DND_MANUAL_SCHEDULE;
            d->manual_until = 0;
        } else {
            d->manual = on;
            d->manual_until = (long long)le_dnd_next_boundary(d, now);
        }
        return;
    }
    d->manual = on;
    d->manual_until = 0;
}

static inline int le_dnd_format(const struct le_dnd *d, char *out, size_t size)
{
    int n = snprintf(out, size,
        "{\"version\":1,\"manual\":%d,\"manual_until\":%lld,\"schedule\":%s,"
        "\"start_minute\":%d,\"end_minute\":%d,\"ring\":\"%s\",\"pulse\":%s,"
        "\"quiet_brightness\":%d,\"indicator\":%s,\"announcements\":%s}\n",
        d->manual, d->manual_until, d->schedule ? "true" : "false",
        d->start_minute, d->end_minute,
        le_dnd_ring_names[d->ring >= 0 && d->ring < 3 ? d->ring : 0],
        d->pulse ? "true" : "false", d->quiet_brightness,
        d->indicator ? "true" : "false", d->announcements ? "true" : "false");

    return n < 0 || (size_t)n >= size ? -1 : n;
}

/*
 * The value of a top-level member of a flat JSON object, or NULL. dnd.json is
 * only ever written by le_dnd_format(), so nested values and escapes are not
 * expected; anything unexpected makes le_dnd_parse() refuse the file.
 */
static inline const char *le_dnd_member(const char *json, const char *key)
{
    size_t key_len = strlen(key);
    const char *p = json;
    int depth = 0;

    for (; *p; ++p) {
        if (*p == '{' || *p == '[') {
            depth++;
            continue;
        }
        if (*p == '}' || *p == ']') {
            depth--;
            continue;
        }
        if (*p != '"')
            continue;
        {
            const char *start = p + 1, *end = start;

            while (*end && *end != '"')
                end += *end == '\\' && end[1] ? 2 : 1;
            if (!*end)
                return NULL;
            p = end;
            if (depth != 1 || (size_t)(end - start) != key_len || memcmp(start, key, key_len))
                continue;
            ++end;
            while (*end == ' ' || *end == '\t' || *end == '\n' || *end == '\r')
                ++end;
            if (*end != ':')
                continue;
            ++end;
            while (*end == ' ' || *end == '\t' || *end == '\n' || *end == '\r')
                ++end;
            return end;
        }
    }
    return NULL;
}

/* 1 found and valid, 0 absent, -1 malformed. */
static inline int le_dnd_get_bool(const char *json, const char *key, int *out)
{
    const char *v = le_dnd_member(json, key);

    if (!v)
        return 0;
    if (!strncmp(v, "true", 4)) {
        *out = 1;
        return 1;
    }
    if (!strncmp(v, "false", 5)) {
        *out = 0;
        return 1;
    }
    return -1;
}

static inline int le_dnd_get_ll(const char *json, const char *key, long long min,
                                long long max, long long *out)
{
    const char *v = le_dnd_member(json, key);
    char *end;
    long long n;

    if (!v)
        return 0;
    errno = 0;
    n = strtoll(v, &end, 10);
    if (end == v || errno || n < min || n > max)
        return -1;
    *out = n;
    return 1;
}

static inline int le_dnd_get_int(const char *json, const char *key, int min, int max, int *out)
{
    long long n;
    int rc = le_dnd_get_ll(json, key, min, max, &n);

    if (rc == 1)
        *out = (int)n;
    return rc;
}

static inline int le_dnd_get_ring(const char *json, int *out)
{
    const char *v = le_dnd_member(json, "ring");
    char name[16];
    size_t n = 0;
    int ring;

    if (!v)
        return 0;
    if (*v++ != '"')
        return -1;
    while (v[n] && v[n] != '"' && n < sizeof(name) - 1)
        n++;
    if (v[n] != '"')
        return -1;
    memcpy(name, v, n);
    name[n] = 0;
    ring = le_dnd_ring_from_name(name);
    if (ring < 0)
        return -1;
    *out = ring;
    return 1;
}

/*
 * Apply the members present in json on top of d. With complete set, every
 * member must be present (a stored file); otherwise only the given ones
 * change (an API update). Returns 0, or -1 with d unchanged.
 */
static inline int le_dnd_parse(const char *json, struct le_dnd *d, int complete)
{
    struct le_dnd next = *d;
    int rc = 0, found = 0, r;

#define LE_DND_FIELD(call) do { r = (call); if (r < 0) rc = -1; else found += r; } while (0)
    LE_DND_FIELD(le_dnd_get_int(json, "manual", -1, 1, &next.manual));
    LE_DND_FIELD(le_dnd_get_ll(json, "manual_until", 0, 253402300799LL, &next.manual_until));
    LE_DND_FIELD(le_dnd_get_bool(json, "schedule", &next.schedule));
    LE_DND_FIELD(le_dnd_get_int(json, "start_minute", 0, 1439, &next.start_minute));
    LE_DND_FIELD(le_dnd_get_int(json, "end_minute", 0, 1439, &next.end_minute));
    LE_DND_FIELD(le_dnd_get_ring(json, &next.ring));
    LE_DND_FIELD(le_dnd_get_bool(json, "pulse", &next.pulse));
    LE_DND_FIELD(le_dnd_get_int(json, "quiet_brightness", 0, 100, &next.quiet_brightness));
    LE_DND_FIELD(le_dnd_get_bool(json, "indicator", &next.indicator));
    LE_DND_FIELD(le_dnd_get_bool(json, "announcements", &next.announcements));
#undef LE_DND_FIELD
    if (rc < 0 || (complete && found != 10))
        return -1;
    *d = next;
    return 0;
}

static inline int le_dnd_read_file(const char *path, char *buf, size_t size)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    ssize_t n;

    if (fd < 0)
        return -1;
    n = read(fd, buf, size - 1);
    close(fd);
    if (n < 0)
        return -1;
    buf[n] = 0;
    return (int)n;
}

/* The pre-dnd.json switch: a flag file holding "on". */
static inline int le_dnd_legacy_flag(const char *path)
{
    char text[8];

    if (le_dnd_read_file(path, text, sizeof(text)) <= 0)
        return 0;
    return !strcmp(text, "on\n") || !strcmp(text, "on");
}

/*
 * Settings from path (NULL: LE_DND_SETTINGS_PATH). Returns 1 when read from
 * the file, 0 when the file is missing and the settings were derived from the
 * old flag file (not migrated yet), -1 when the file is unreadable or invalid
 * (defaults are returned, so the device is not silenced by a corrupt file).
 */
static inline int le_dnd_load(const char *path, struct le_dnd *d)
{
    char text[LE_DND_TEXT_MAX];
    int n;

    le_dnd_defaults(d);
    n = le_dnd_read_file(path ? path : le_dnd_path(), text, sizeof(text));
    if (n < 0) {
        if (errno != ENOENT)
            return -1;
        if (le_dnd_legacy_flag(LE_DND_LEGACY_FLAG_PATH))
            d->manual = 1;
        return 0;
    }
    if (le_dnd_parse(text, d, 1) != 0) {
        le_dnd_defaults(d);
        return -1;
    }
    return 1;
}

/* Atomic replace: temp file, fsync, rename. The temp name is fixed (see ledd's
   persist_state: the /data contract matches names exactly). */
static inline int le_dnd_save(const char *path, const struct le_dnd *d)
{
    char text[LE_DND_TEXT_MAX], temp[512];
    int n = le_dnd_format(d, text, sizeof(text)), fd, ok;

    if (!path)
        path = le_dnd_path();
    if (n < 0 || snprintf(temp, sizeof(temp), "%s.tmp", path) >= (int)sizeof(temp))
        return -1;
    fd = open(temp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0)
        return -1;
    ok = write(fd, text, (size_t)n) == n && fsync(fd) == 0;
    if (close(fd) != 0)
        ok = 0;
    if (!ok || rename(temp, path) != 0) {
        unlink(temp);
        return -1;
    }
    return 0;
}

/*
 * The current settings, re-read when the file changes. Checks the file at
 * most once a second; the returned pointer stays valid for the process.
 * *changed (optional) is set to 1 when the settings differ from the last call.
 */
static struct le_dnd le_dnd_cached;
static int le_dnd_cache_loaded;
static time_t le_dnd_cache_checked;
static struct timespec le_dnd_cache_mtime;
static off_t le_dnd_cache_size = -2;

/* Forget the cache, so the next le_dnd_follow() reads the file (after a write). */
static inline void le_dnd_follow_invalidate(void)
{
    le_dnd_cache_size = -2;
    le_dnd_cache_checked = (time_t)-1;
}

static inline const struct le_dnd *le_dnd_follow(const char *path, int *changed)
{
    struct timespec now;
    struct stat st;
    off_t size = -1;

    if (changed)
        *changed = 0;
    if (clock_gettime(CLOCK_MONOTONIC, &now) != 0)
        now.tv_sec = 0;
    if (le_dnd_cache_loaded && now.tv_sec == le_dnd_cache_checked)
        return &le_dnd_cached;
    le_dnd_cache_checked = now.tv_sec;
    memset(&st, 0, sizeof(st));
    if (stat(path ? path : le_dnd_path(), &st) == 0)
        size = st.st_size;
    if (le_dnd_cache_loaded && size >= 0 && size == le_dnd_cache_size &&
        st.st_mtim.tv_sec == le_dnd_cache_mtime.tv_sec &&
        st.st_mtim.tv_nsec == le_dnd_cache_mtime.tv_nsec)
        return &le_dnd_cached;
    {
        struct le_dnd next;

        (void)le_dnd_load(path, &next);
        if (changed && (!le_dnd_cache_loaded ||
                        memcmp(&next, &le_dnd_cached, sizeof(next))))
            *changed = 1;
        le_dnd_cached = next;
    }
    le_dnd_cache_loaded = 1;
    le_dnd_cache_size = size;
    le_dnd_cache_mtime = st.st_mtim;
    return &le_dnd_cached;
}

/* Whether the mode is on now, from the followed settings. */
static inline int le_dnd_now(void)
{
    return le_dnd_active(le_dnd_follow(NULL, NULL), time(NULL));
}

#endif
