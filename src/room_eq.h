#ifndef LE_ROOM_EQ_H
#define LE_ROOM_EQ_H
/*
 * Room equaliser: up to eight peaking filters measured for the room the Echo
 * stands in (web/room-eq.html fits them from a phone recording of a sweep),
 * shared by audiod, the web API and both backends.
 *
 * Values are held as whole steps so no floating point is needed to validate,
 * compare or print them: frequency in 0.1 Hz, Q in 0.01, gain in 0.1 dB.
 * audiod persists the choice and publishes it for the audio engine as
 * <runtime>/room.conf (schema 1, see LibreEcho-Platform speaker_room.h), only
 * while enabled with at least one filter.  The limits here are the engine's.
 */
#include <stddef.h>
#include <stdio.h>
#include <string.h>

#define LE_ROOM_MAX_FILTERS 8
#define LE_ROOM_FC_MIN 200          /* 20.0 Hz */
#define LE_ROOM_FC_MAX 200000       /* 20000.0 Hz */
#define LE_ROOM_Q_MIN 30            /* 0.30 */
#define LE_ROOM_Q_MAX 1600          /* 16.00 */
#define LE_ROOM_GAIN_MIN -150       /* -15.0 dB */
#define LE_ROOM_GAIN_MAX 60         /* +6.0 dB */
#define LE_ROOM_LIST_MAX 256        /* compact list text + NUL */

struct le_room_filter { int fc_tenths, q_hundredths, gain_tenths; };
struct le_room_eq { int enabled, count; struct le_room_filter f[LE_ROOM_MAX_FILTERS]; };

static inline int le_room_filter_valid(const struct le_room_filter *f)
{
    return f->fc_tenths >= LE_ROOM_FC_MIN && f->fc_tenths <= LE_ROOM_FC_MAX &&
           f->q_hundredths >= LE_ROOM_Q_MIN && f->q_hundredths <= LE_ROOM_Q_MAX &&
           f->gain_tenths >= LE_ROOM_GAIN_MIN && f->gain_tenths <= LE_ROOM_GAIN_MAX;
}

static inline int le_room_valid(const struct le_room_eq *r)
{
    int i;

    if (!r || (r->enabled != 0 && r->enabled != 1) || r->count < 0 || r->count > LE_ROOM_MAX_FILTERS)
        return 0;
    for (i = 0; i < r->count; i++)
        if (!le_room_filter_valid(&r->f[i]))
            return 0;
    return 1;
}

/* Whether the engine runs anything: enabled with at least one filter. */
static inline int le_room_active(const struct le_room_eq *r)
{
    return r && r->enabled && r->count > 0;
}

/* One filter as "63.0,4.50,-6.5" (fixed decimals). */
static inline int le_room_filter_text(char *out, size_t size, const struct le_room_filter *f)
{
    int g = f->gain_tenths < 0 ? -f->gain_tenths : f->gain_tenths;
    int n = snprintf(out, size, "%d.%d,%d.%02d,%s%d.%d", f->fc_tenths / 10, f->fc_tenths % 10,
                     f->q_hundredths / 100, f->q_hundredths % 100,
                     f->gain_tenths < 0 ? "-" : "", g / 10, g % 10);

    return n > 0 && (size_t)n < size ? n : -1;
}

/* The compact list "63.0,4.50,-6.5;118.5,2.00,-3.0" ("" for none), used
 * between the web daemon and audiod and in audiod's persisted file. */
static inline int le_room_list(char *out, size_t size, const struct le_room_eq *r)
{
    size_t used = 0;
    int i, n;

    if (!size || !le_room_valid(r))
        return -1;
    out[0] = '\0';
    for (i = 0; i < r->count; i++) {
        if (i) {
            if (used + 1 >= size)
                return -1;
            out[used++] = ';';
            out[used] = '\0';
        }
        n = le_room_filter_text(out + used, size - used, &r->f[i]);
        if (n < 0)
            return -1;
        used += (size_t)n;
    }
    return (int)used;
}

/* Exactly <digits>[.<exactly `decimals` digits>], optionally signed when
 * allow_sign; the value in the smallest step.  Returns bytes used or 0. */
static inline size_t le_room_parse_fixed(const char *s, size_t n, int decimals, int allow_sign, int *out)
{
    size_t i = 0, digits = 0;
    long whole = 0, scale = decimals == 2 ? 100 : 10, frac = 0;
    int negative = 0, d;

    if (i < n && s[i] == '-' && allow_sign)
        negative = 1, i++;
    while (i < n && s[i] >= '0' && s[i] <= '9' && digits < 7)
        whole = whole * 10 + (s[i++] - '0'), digits++;
    if (!digits || (i < n && s[i] >= '0' && s[i] <= '9'))
        return 0;
    if (i < n && s[i] == '.') {
        i++;
        for (d = 0; d < decimals; d++) {
            if (i >= n || s[i] < '0' || s[i] > '9')
                return 0;
            frac = frac * 10 + (s[i++] - '0');
        }
        if (i < n && s[i] >= '0' && s[i] <= '9')
            return 0;
    }
    whole = whole * scale + frac;
    if (whole > 10000000L)
        return 0;
    *out = negative ? -(int)whole : (int)whole;
    return i;
}

/* Strict parse of a compact list (as le_room_list writes it; whole numbers
 * without decimals are also accepted).  Sets count and the filters, not
 * enabled.  0 or -1, leaving *r untouched on failure. */
static inline int le_room_parse_list(const char *s, size_t n, struct le_room_eq *r)
{
    struct le_room_eq t;
    size_t i = 0, used;

    memset(&t, 0, sizeof(t));
    t.enabled = r ? r->enabled : 0;
    while (i < n) {
        struct le_room_filter *f;

        if (t.count == LE_ROOM_MAX_FILTERS)
            return -1;
        f = &t.f[t.count];
        if (!(used = le_room_parse_fixed(s + i, n - i, 1, 0, &f->fc_tenths)))
            return -1;
        i += used;
        if (i >= n || s[i++] != ',')
            return -1;
        if (!(used = le_room_parse_fixed(s + i, n - i, 2, 0, &f->q_hundredths)))
            return -1;
        i += used;
        if (i >= n || s[i++] != ',')
            return -1;
        if (!(used = le_room_parse_fixed(s + i, n - i, 1, 1, &f->gain_tenths)))
            return -1;
        i += used;
        if (!le_room_filter_valid(f))
            return -1;
        t.count++;
        if (i < n) {
            if (s[i] != ';' || i + 1 == n)
                return -1;
            i++;
        }
    }
    if (!r)
        return -1;
    *r = t;
    return 0;
}

/* The engine's room.conf body (schema 1). */
static inline int le_room_conf(char *out, size_t size, const struct le_room_eq *r)
{
    size_t used;
    int i, n;

    if (!le_room_valid(r))
        return -1;
    n = snprintf(out, size, "schema=1\nfilters=%d\n", r->count);
    if (n < 0 || (size_t)n >= size)
        return -1;
    used = (size_t)n;
    for (i = 0; i < r->count; i++) {
        char v[40];

        if (le_room_filter_text(v, sizeof(v), &r->f[i]) < 0)
            return -1;
        n = snprintf(out + used, size - used, "peq%d=%s\n", i + 1, v);
        if (n < 0 || (size_t)n >= size - used)
            return -1;
        used += (size_t)n;
    }
    return (int)used;
}

/* The API's "room_eq" object: {"enabled":true,"filters":[{"frequency":63.0,"q":4.5,"gain_db":-6.5}]} */
static inline int le_room_json(char *out, size_t size, const struct le_room_eq *r)
{
    size_t used;
    int i, n;

    if (!le_room_valid(r))
        return -1;
    n = snprintf(out, size, "{\"enabled\":%s,\"active\":%s,\"filters\":[", r->enabled ? "true" : "false",
                 le_room_active(r) ? "true" : "false");
    if (n < 0 || (size_t)n >= size)
        return -1;
    used = (size_t)n;
    for (i = 0; i < r->count; i++) {
        const struct le_room_filter *f = &r->f[i];
        int g = f->gain_tenths < 0 ? -f->gain_tenths : f->gain_tenths;

        n = snprintf(out + used, size - used, "%s{\"frequency\":%d.%d,\"q\":%d.%02d,\"gain_db\":%s%d.%d}",
                     i ? "," : "", f->fc_tenths / 10, f->fc_tenths % 10, f->q_hundredths / 100,
                     f->q_hundredths % 100, f->gain_tenths < 0 ? "-" : "", g / 10, g % 10);
        if (n < 0 || (size_t)n >= size - used)
            return -1;
        used += (size_t)n;
    }
    n = snprintf(out + used, size - used, "]}");
    if (n < 0 || (size_t)n >= size - used)
        return -1;
    return (int)(used + (size_t)n);
}

/* Calibration sweep the device plays (POST /api/v1/audio/room/sweep): an
 * exponential sine sweep repeated with silent gaps, so a phone can average
 * many passes while it moves.  The page regenerates the same sweep from these
 * numbers, so they are the contract between audiod and web/js/room-eq.js. */
#define LE_ROOM_SWEEP_START_HZ 20
#define LE_ROOM_SWEEP_END_HZ 16000
#define LE_ROOM_SWEEP_MS 3000
#define LE_ROOM_SWEEP_GAP_MS 700
#define LE_ROOM_SWEEP_LEAD_MS 1000
#define LE_ROOM_SWEEP_REPEATS_DEFAULT 10
#define LE_ROOM_SWEEP_REPEATS_MAX 16
#define LE_ROOM_SWEEP_LEVEL_DBFS -12
#define LE_ROOM_SWEEP_FADE_MS 20

/* Identifying tone (POST /api/v1/audio/room/ident): when a home has several
 * Echos, every one plays at once a chord of LE_ROOM_IDENT_TONES sine tones
 * from its own interleaved comb between LE_ROOM_IDENT_LOW_HZ and
 * LE_ROOM_IDENT_LOW_HZ + LE_ROOM_IDENT_SPAN_HZ, so the phone can tell them
 * apart by frequency (no clock sync needed) and pick the loudest, the Echo in
 * the room it is in.  Spreading each Echo's tones over three octaves averages
 * out the room's peaks and dips at any one frequency.  Tone k of slot s out
 * of n: LOW + round(SPAN * (k*n + s) / (TONES*n)) Hz; web/js/room-eq-dsp.js
 * (identHz) computes the same. */
#define LE_ROOM_IDENT_TONES 8
#define LE_ROOM_IDENT_SLOTS_MAX 8
#define LE_ROOM_IDENT_LOW_HZ 1000
#define LE_ROOM_IDENT_SPAN_HZ 3000
#define LE_ROOM_IDENT_MS 1500
#define LE_ROOM_IDENT_LEVEL_DBFS -18  /* the whole chord */
#define LE_ROOM_IDENT_FADE_MS 50

static inline int le_room_ident_valid(int slot, int slots)
{
    return slots >= 1 && slots <= LE_ROOM_IDENT_SLOTS_MAX && slot >= 0 && slot < slots;
}

static inline int le_room_ident_hz(int slot, int slots, int tone)
{
    long step = (long)tone * slots + slot, all = (long)LE_ROOM_IDENT_TONES * slots;

    return LE_ROOM_IDENT_LOW_HZ + (int)((LE_ROOM_IDENT_SPAN_HZ * step + all / 2) / all);
}

#endif
