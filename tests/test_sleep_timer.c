/*
 * Regression contract for the sleep timer's timing: argument limits, when the
 * fade starts, the quadratic volume curve, the glow, the pause, holding the
 * volume at 0 until playback stops, and what volume comes back.
 */

#include "adapter/sleep_timer.h"

#include <stdio.h>
#include <stdlib.h>

static void require_condition(int condition, const char *message)
{
    if (!condition) {
        fprintf(stderr, "sleep timer regression: %s\n", message);
        exit(1);
    }
}

#define MIN 60000ULL

int main(void)
{
    struct le_sleep s;
    int restore = 0;
    le_sleep_init(&s);

    /* Limits. */
    require_condition(le_sleep_start(&s, 0, 0, 120, &restore) < 0, "0 minutes refused");
    require_condition(le_sleep_start(&s, 0, LE_SLEEP_MINUTES_MAX + 1, 120, &restore) < 0, "too many minutes refused");
    require_condition(le_sleep_start(&s, 0, 10, -1, &restore) < 0, "negative fade refused");
    require_condition(le_sleep_start(&s, 0, 10, LE_SLEEP_FADE_MAX_SECONDS + 1, &restore) < 0, "long fade refused");
    require_condition(s.state == LE_SLEEP_IDLE, "refused start leaves it idle");
    require_condition(le_sleep_cancel(&s) == -1, "cancel when idle restores nothing");

    /* 30 minutes, 120 s fade, starting at t = 1000. */
    uint64_t t0 = 1000;
    require_condition(le_sleep_start(&s, t0, 30, 120, &restore) == 0 && restore == -1, "start");
    require_condition(le_sleep_minutes_left(&s, t0) == 30, "30 minutes left");
    require_condition(le_sleep_minutes_left(&s, t0 + 1) == 30, "rounds up");
    require_condition(le_sleep_minutes_left(&s, t0 + 60001) == 29, "29 minutes left");
    require_condition(le_sleep_volume(&s, t0) == -1 && le_sleep_glow(&s, t0) == 0, "no fade while counting");
    require_condition(le_sleep_tick(&s, t0 + 28 * MIN - 1, 50, 1, &restore) == LE_SLEEP_NONE, "no fade before 28 min");
    /* Volume changed during the countdown: the fade starts from the new level. */
    require_condition(le_sleep_tick(&s, t0 + 28 * MIN, 40, 1, &restore) == LE_SLEEP_FADE_BEGIN, "fade begins at 28 min");
    require_condition(s.start_volume == 40, "fade starts from the volume at fade begin");
    require_condition(le_sleep_volume(&s, t0 + 28 * MIN) == 40, "full volume at fade start");
    require_condition(le_sleep_glow(&s, t0 + 28 * MIN) == LE_SLEEP_GLOW_START, "full glow at fade start");
    /* Halfway: 40 * 0.25 = 10. */
    require_condition(le_sleep_volume(&s, t0 + 29 * MIN) == 10, "quadratic curve halfway");
    require_condition(le_sleep_glow(&s, t0 + 29 * MIN) == 15, "glow halfway");
    require_condition(le_sleep_glow(&s, t0 + 30 * MIN - 1) == 1, "glow never below 1 while fading");
    {
        int last = 101;
        for (uint64_t t = t0 + 28 * MIN; t < t0 + 30 * MIN; t += 1000) {
            int v = le_sleep_volume(&s, t);
            require_condition(v <= last && v >= 0, "volume never rises during the fade");
            last = v;
        }
    }
    require_condition(le_sleep_tick(&s, t0 + 29 * MIN, 99, 1, &restore) == LE_SLEEP_NONE, "fading carries on");
    require_condition(s.start_volume == 40, "start volume read only once");
    require_condition(le_sleep_tick(&s, t0 + 30 * MIN, 0, 1, &restore) == LE_SLEEP_FINISH, "finish at 30 min");
    require_condition(le_sleep_volume(&s, t0 + 30 * MIN) == 0, "volume held at 0");
    require_condition(le_sleep_minutes_left(&s, t0 + 30 * MIN) == 0, "no minutes left while holding");
    /* Still playing: hold until it stops or the hold limit passes. */
    require_condition(le_sleep_tick(&s, t0 + 30 * MIN + 1000, 0, 1, &restore) == LE_SLEEP_NONE, "holds while playing");
    require_condition(le_sleep_tick(&s, t0 + 30 * MIN + 2000, 0, 0, &restore) == LE_SLEEP_RELEASE && restore == 40, "release restores the old volume");
    require_condition(s.state == LE_SLEEP_IDLE, "idle after release");

    /* Hold limit when playback never reports stopped. */
    require_condition(le_sleep_start(&s, 0, 1, 0, &restore) == 0, "1 minute, no fade");
    require_condition(le_sleep_tick(&s, MIN - 1, 70, 1, &restore) == LE_SLEEP_NONE, "nothing before the end");
    require_condition(le_sleep_tick(&s, MIN, 70, 1, &restore) == LE_SLEEP_FADE_BEGIN, "zero fade begins at the end");
    require_condition(le_sleep_volume(&s, MIN) == 0, "zero fade is silent at once");
    require_condition(le_sleep_tick(&s, MIN, 70, 1, &restore) == LE_SLEEP_FINISH, "then finishes");
    require_condition(le_sleep_tick(&s, MIN + LE_SLEEP_HOLD_MAX_MS - 1, 0, 1, &restore) == LE_SLEEP_NONE, "hold before limit");
    require_condition(le_sleep_tick(&s, MIN + LE_SLEEP_HOLD_MAX_MS, 0, 1, &restore) == LE_SLEEP_RELEASE && restore == 70, "hold limit releases");

    /* A fade longer than the timer starts at once. */
    require_condition(le_sleep_start(&s, 0, 1, 600, &restore) == 0 && s.fade_ms == 60000U, "fade clamped to the timer");
    require_condition(le_sleep_tick(&s, 0, 60, 1, &restore) == LE_SLEEP_FADE_BEGIN, "clamped fade begins at once");

    /* Cancel and change during the fade give the old volume back. */
    require_condition(le_sleep_cancel(&s) == 60 && s.state == LE_SLEEP_IDLE, "cancel while fading restores");
    require_condition(le_sleep_start(&s, 0, 2, 120, &restore) == 0, "restart");
    require_condition(le_sleep_tick(&s, 0, 25, 1, &restore) == LE_SLEEP_FADE_BEGIN, "fade begins");
    require_condition(le_sleep_start(&s, 1000, 45, 120, &restore) == 0 && restore == 25, "change while fading restores");
    require_condition(s.state == LE_SLEEP_COUNTING && le_sleep_minutes_left(&s, 1000) == 45, "changed timer counts again");
    require_condition(le_sleep_cancel(&s) == -1, "cancel while counting restores nothing");

    puts("sleep timer: ok");
    return 0;
}
