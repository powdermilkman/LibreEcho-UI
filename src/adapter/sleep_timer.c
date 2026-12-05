#include "sleep_timer.h"

#include <stddef.h>

void le_sleep_init(struct le_sleep *s)
{
    s->state = LE_SLEEP_IDLE;
    s->end_ms = 0;
    s->fade_ms = 0;
    s->start_volume = -1;
    s->hold_until = 0;
}

int le_sleep_restore_volume(const struct le_sleep *s)
{
    if (s->state != LE_SLEEP_FADING && s->state != LE_SLEEP_HOLDING)
        return -1;
    return s->start_volume;
}

int le_sleep_start(struct le_sleep *s, uint64_t now, int minutes, int fade_seconds, int *restore)
{
    if (restore != NULL)
        *restore = -1;
    if (minutes < 1 || minutes > LE_SLEEP_MINUTES_MAX || fade_seconds < 0 || fade_seconds > LE_SLEEP_FADE_MAX_SECONDS)
        return -1;
    if (restore != NULL)
        *restore = le_sleep_restore_volume(s);
    le_sleep_init(s);
    s->state = LE_SLEEP_COUNTING;
    s->end_ms = now + (uint64_t)minutes * 60000U;
    s->fade_ms = (uint32_t)fade_seconds * 1000U;
    if ((uint64_t)s->fade_ms > (uint64_t)minutes * 60000U)
        s->fade_ms = (uint32_t)minutes * 60000U;
    return 0;
}

int le_sleep_cancel(struct le_sleep *s)
{
    int restore = le_sleep_restore_volume(s);
    le_sleep_init(s);
    return restore;
}

enum le_sleep_step le_sleep_tick(struct le_sleep *s, uint64_t now, int current_volume, int playing, int *restore)
{
    if (restore != NULL)
        *restore = -1;
    switch (s->state) {
    case LE_SLEEP_COUNTING:
        if (now + s->fade_ms < s->end_ms)
            return LE_SLEEP_NONE;
        s->state = LE_SLEEP_FADING;
        s->start_volume = current_volume < 0 ? 0 : current_volume > 100 ? 100 : current_volume;
        return LE_SLEEP_FADE_BEGIN;
    case LE_SLEEP_FADING:
        if (now < s->end_ms)
            return LE_SLEEP_NONE;
        s->state = LE_SLEEP_HOLDING;
        s->hold_until = now + LE_SLEEP_HOLD_MAX_MS;
        return LE_SLEEP_FINISH;
    case LE_SLEEP_HOLDING:
        if (playing && now < s->hold_until)
            return LE_SLEEP_NONE;
        if (restore != NULL)
            *restore = s->start_volume;
        le_sleep_init(s);
        return LE_SLEEP_RELEASE;
    default:
        return LE_SLEEP_NONE;
    }
}

/* Share of the fade still to go, 1 at its start and 0 at its end. */
static double remaining(const struct le_sleep *s, uint64_t now)
{
    if (s->fade_ms == 0 || now >= s->end_ms)
        return 0.0;
    uint64_t left = s->end_ms - now;
    if (left >= s->fade_ms)
        return 1.0;
    return (double)left / (double)s->fade_ms;
}

int le_sleep_volume(const struct le_sleep *s, uint64_t now)
{
    if (s->state == LE_SLEEP_HOLDING)
        return 0;
    if (s->state != LE_SLEEP_FADING)
        return -1;
    double r = remaining(s, now);
    /* start * (1 - x)^2 where x is the share done: r = 1 - x. */
    return (int)(s->start_volume * r * r + 0.5);
}

int le_sleep_glow(const struct le_sleep *s, uint64_t now)
{
    if (s->state != LE_SLEEP_FADING)
        return 0;
    int g = (int)(LE_SLEEP_GLOW_START * remaining(s, now) + 0.5);
    return g < 1 ? 1 : g;
}

int le_sleep_minutes_left(const struct le_sleep *s, uint64_t now)
{
    if (s->state != LE_SLEEP_COUNTING && s->state != LE_SLEEP_FADING)
        return 0;
    if (now >= s->end_ms)
        return 0;
    return (int)((s->end_ms - now + 59999U) / 60000U);
}
