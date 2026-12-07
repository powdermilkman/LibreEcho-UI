#include "sound_activity.h"

#include <math.h>
#include <string.h>

void le_sound_activity_reset(struct le_sound_activity *a)
{
    memset(a, 0, sizeof(*a));
}

static void block_done(struct le_sound_activity *a, uint64_t now_ms)
{
    double ms = a->sum / (double)a->n / (32768.0 * 32768.0);
    double db = ms > 0.0 ? 10.0 * log10(ms) : -120.0;

    a->sum = 0.0;
    a->n = 0;
    a->last_usable_ms = now_ms;
    if (!a->minute_start_ms)
        a->minute_start_ms = now_ms;
    a->minute_blocks++;
    if (!a->floor_known) {
        a->floor_db = db;
        a->floor_known = 1;
        return;
    }
    if (db >= a->floor_db + LE_SOUND_ACTIVITY_RISE_DB &&
        db >= LE_SOUND_ACTIVITY_MIN_DBFS) {
        a->ever_active = 1;
        a->last_active_ms = now_ms;
        a->minute_active++;
    }
    if (db < a->floor_db)
        a->floor_db = db;
    else if (db - a->floor_db > LE_SOUND_ACTIVITY_FLOOR_RISE_DB_PER_BLOCK)
        a->floor_db += LE_SOUND_ACTIVITY_FLOOR_RISE_DB_PER_BLOCK;
    else
        a->floor_db = db;
}

void le_sound_activity_feed(struct le_sound_activity *a, const int16_t *pcm,
                            unsigned int count, int usable, uint64_t now_ms)
{
    unsigned int i;

    if (!usable) {
        /* A block never straddles own playback or a mute. */
        a->sum = 0.0;
        a->n = 0;
        return;
    }
    for (i = 0; i < count; ++i) {
        double v = (double)pcm[i];

        a->sum += v * v;
        if (++a->n == LE_SOUND_ACTIVITY_BLOCK_SAMPLES)
            block_done(a, now_ms);
    }
}

int le_sound_activity_state(const struct le_sound_activity *a, uint64_t now_ms)
{
    if (a->ever_active && now_ms - a->last_active_ms < LE_SOUND_ACTIVITY_HOLD_MS)
        return 1;
    if (a->last_usable_ms && now_ms - a->last_usable_ms <= LE_SOUND_ACTIVITY_STALE_MS)
        return 0;
    return -1;
}

int le_sound_activity_tick(struct le_sound_activity *a, uint64_t now_ms)
{
    if (!a->minute_start_ms)
        return 0;
    if (now_ms - a->minute_start_ms < LE_SOUND_ACTIVITY_MINUTE_MS)
        return 0;
    a->restless_known = a->minute_blocks >= LE_SOUND_ACTIVITY_MINUTE_MIN_BLOCKS;
    a->restlessness = a->restless_known && a->minute_blocks
        ? 100.0f * (float)a->minute_active / (float)a->minute_blocks : 0.0f;
    a->minute_blocks = 0;
    a->minute_active = 0;
    a->minute_start_ms = now_ms;
    return 1;
}
