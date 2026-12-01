/*
 * Regression contract for the sound activity detector behind the Home
 * Assistant "Sound activity" and "Restlessness" sensors.
 *
 * Signals are synthetic constant-amplitude noise at chosen levels. These cases
 * pin the decision rules (rise over the floor, slow floor rise, hold time,
 * skipped playback, unknown when stale, per-minute restlessness). Thresholds
 * for a real bedroom need a dev Echo.
 */

#include "adapter/sound_activity.h"

#include <stdio.h>
#include <stdlib.h>

#define FRAME 1280U /* 80 ms, as waked delivers it */

static uint32_t random_state = 12345U;
static uint64_t now_ms;

static void require_condition(int condition, const char *message)
{
    if (!condition) {
        fprintf(stderr, "sound activity regression: %s\n", message);
        exit(1);
    }
}

/* Square-ish noise of RMS `level`: random sign, constant magnitude. */
static void feed(struct le_sound_activity *a, int level, unsigned int ms, int usable)
{
    int16_t pcm[FRAME];
    unsigned int frames = ms / 80U, f, i;

    for (f = 0; f < frames; ++f) {
        for (i = 0; i < FRAME; ++i) {
            random_state = random_state * 1103515245U + 12345U;
            pcm[i] = (int16_t)((random_state >> 16) & 1U ? level : -level);
        }
        now_ms += 80U;
        le_sound_activity_feed(a, pcm, FRAME, usable, now_ms);
        (void)le_sound_activity_tick(a, now_ms);
    }
}

static void test_unknown_until_audio(void)
{
    struct le_sound_activity a;

    le_sound_activity_reset(&a);
    now_ms = 1000;
    require_condition(le_sound_activity_state(&a, now_ms) == -1, "unknown before any audio");
    feed(&a, 10, 2000, 1);
    require_condition(le_sound_activity_state(&a, now_ms) == 0, "quiet room reads off");
}

static void test_noise_over_floor_is_active_and_holds(void)
{
    struct le_sound_activity a;

    le_sound_activity_reset(&a);
    now_ms = 1000;
    feed(&a, 10, 5000, 1);           /* about -70 dBFS floor */
    feed(&a, 100, 400, 1);           /* +20 dB rustle */
    require_condition(le_sound_activity_state(&a, now_ms) == 1, "rustle reads on");
    feed(&a, 10, 50000, 1);
    require_condition(le_sound_activity_state(&a, now_ms) == 1, "held for the hold time");
    feed(&a, 10, 12000, 1);
    require_condition(le_sound_activity_state(&a, now_ms) == 0, "off once the hold lapses");
}

static void test_small_change_is_not_active(void)
{
    struct le_sound_activity a;

    le_sound_activity_reset(&a);
    now_ms = 1000;
    feed(&a, 100, 5000, 1);
    feed(&a, 180, 2000, 1);          /* +5 dB: under the 8 dB rise */
    require_condition(le_sound_activity_state(&a, now_ms) == 0, "5 dB change stays off");
}

static void test_too_quiet_is_not_active(void)
{
    struct le_sound_activity a;

    le_sound_activity_reset(&a);
    now_ms = 1000;
    feed(&a, 1, 5000, 1);            /* about -90 dBFS */
    feed(&a, 2, 1000, 1);            /* +6 dB */
    feed(&a, 3, 1000, 1);            /* about -81 dBFS: +9.5 dB but under the absolute minimum */
    require_condition(le_sound_activity_state(&a, now_ms) == 0, "self-noise level stays off");
}

static void test_steady_new_noise_is_absorbed(void)
{
    struct le_sound_activity a;

    le_sound_activity_reset(&a);
    now_ms = 1000;
    feed(&a, 10, 5000, 1);
    feed(&a, 50, 60000, 1);          /* a fan: +14 dB, steady */
    feed(&a, 50, 61000, 1);          /* floor caught up long ago; hold lapses */
    require_condition(le_sound_activity_state(&a, now_ms) == 0, "steady fan absorbed into the floor");
}

static void test_playback_is_skipped(void)
{
    struct le_sound_activity a;

    le_sound_activity_reset(&a);
    now_ms = 1000;
    feed(&a, 10, 5000, 1);
    feed(&a, 3000, 5000, 0);         /* own playback: loud but unusable */
    require_condition(le_sound_activity_state(&a, now_ms) == -1, "own playback is not activity, reads unknown");
    feed(&a, 10, 2000, 1);
    require_condition(le_sound_activity_state(&a, now_ms) == 0, "floor untouched by playback");
}

static void test_restlessness_per_minute(void)
{
    struct le_sound_activity a;
    unsigned int i;

    le_sound_activity_reset(&a);
    now_ms = 1000;
    feed(&a, 10, 5000, 1);
    (void)le_sound_activity_tick(&a, now_ms + LE_SOUND_ACTIVITY_MINUTE_MS); /* close the warm-up minute */
    now_ms += LE_SOUND_ACTIVITY_MINUTE_MS;
    /* Six 400 ms bursts in a minute of quiet: 4 blocks each, or 5 when a burst
     * straddles a block boundary, of 600: 4-5 %. */
    for (i = 0; i < 6; ++i) {
        feed(&a, 100, 400, 1);
        feed(&a, 10, 9600, 1);
    }
    require_condition(a.restless_known, "a full minute of quiet audio is known");
    require_condition(a.restlessness >= 4.0f && a.restlessness <= 5.0f, "restlessness 4-5 %");
    feed(&a, 3000, 40000, 0);
    feed(&a, 10, 20000, 1);
    require_condition(!a.restless_known, "a minute mostly of own playback is unknown");
}

int main(void)
{
    test_unknown_until_audio();
    test_noise_over_floor_is_active_and_holds();
    test_small_change_is_not_active();
    test_too_quiet_is_not_active();
    test_steady_new_noise_is_absorbed();
    test_playback_is_skipped();
    test_restlessness_per_minute();
    puts("sound activity detector: ok");
    return 0;
}
