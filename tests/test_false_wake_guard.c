/*
 * The false-wake guard's rules on synthetic seconds of audio: a wake phrase
 * over room noise and over noise-suppressed near-silence passes; a thump,
 * clipping (microphone or cleaned) and digital silence are refused; a strong
 * score survives the thump rule.
 */
#include "adapter/false_wake_guard.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define WINDOW (LE_FW_FRAME_SAMPLES * LE_FW_WINDOW_FRAMES)

static int16_t clean[WINDOW];
static uint32_t seed = 777U;
static int failures;

static float unit(void)
{
    seed = seed * 1664525U + 1013904223U;
    return ((float)(seed >> 8) / 8388608.0f) - 1.0f;
}

static void noise(int amplitude)
{
    size_t n;

    for (n = 0; n < WINDOW; ++n)
        clean[n] = (int16_t)(unit() * (float)amplitude);
}

/* A phrase: 300 ms and 400 ms voiced bursts with a gap, like "hey subtlety". */
static void phrase(int amplitude)
{
    size_t n;

    for (n = 0; n < WINDOW; ++n) {
        double t = (double)n / 16000.0;
        int voiced = (t >= 0.25 && t < 0.55) || (t >= 0.62 && t < 1.0);

        if (voiced)
            clean[n] = (int16_t)(clean[n] + amplitude *
                                 sin(6.283185307179586 * 180.0 * t) *
                                 (0.6 + 0.4 * sin(6.283185307179586 * 5.0 * t)));
    }
}

static void expect(const char *name, int got, int want,
                   const struct le_false_wake_result *r)
{
    if (got != want) {
        fprintf(stderr, "false_wake_guard: %s: got %d want %d (%s, ratio %.1f,"
                " loud %u, rms %.1f)\n", name, got, want,
                le_false_wake_reason(r), r->transient_ratio, r->loud_frames,
                r->rms);
        ++failures;
    }
}

int main(void)
{
    struct le_false_wake_guard guard;
    struct le_false_wake_result r;
    int16_t raw[LE_FW_FRAME_SAMPLES];
    unsigned int i;

    le_false_wake_guard_init(&guard);
    memset(clean, 0, sizeof(clean));
    expect("disabled", le_false_wake_guard_evaluate(&guard, clean, WINDOW,
                                                    0.8f, &r), 0, &r);
    le_false_wake_guard_set_enabled(&guard, 1);

    noise(300);
    phrase(6000);
    expect("phrase over room noise",
           le_false_wake_guard_evaluate(&guard, clean, WINDOW, 0.8f, &r), 0,
           &r);
    noise(2);
    phrase(4000);
    expect("phrase over suppressed silence",
           le_false_wake_guard_evaluate(&guard, clean, WINDOW, 0.78f, &r), 0,
           &r);
    /* Longer than a second: only the last second is judged. */
    {
        static int16_t longer[WINDOW * 3];

        memset(longer, 0, sizeof(longer));
        memcpy(longer + WINDOW * 2, clean, sizeof(clean));
        expect("only the last second",
               le_false_wake_guard_evaluate(&guard, longer, WINDOW * 3, 0.8f,
                                            &r), 0, &r);
    }

    noise(300);
    for (i = 0; i < 480; ++i)
        clean[WINDOW - 4000 + i] = (int16_t)((i & 1) ? 20000 : -20000);
    expect("thump", le_false_wake_guard_evaluate(&guard, clean, WINDOW, 0.8f,
                                                 &r), 1, &r);
    expect("thump reason", r.transient, 1, &r);
    expect("thump with a strong score",
           le_false_wake_guard_evaluate(&guard, clean, WINDOW, 0.95f, &r), 0,
           &r);

    memset(clean, 0, sizeof(clean));
    expect("silence", le_false_wake_guard_evaluate(&guard, clean, WINDOW,
                                                   0.99f, &r), 1, &r);
    expect("silence reason", r.quiet, 1, &r);

    noise(300);
    phrase(6000);
    for (i = 0; i < WINDOW / 10; ++i)
        clean[i * 10] = 32767;
    expect("clean clipped", le_false_wake_guard_evaluate(&guard, clean, WINDOW,
                                                         0.99f, &r), 1, &r);
    expect("clean clipped reason", r.clipped, 1, &r);

    noise(300);
    phrase(6000);
    for (i = 0; i < LE_FW_FRAME_SAMPLES; ++i)
        raw[i] = (int16_t)((i & 1) ? 32767 : -32768);
    for (i = 0; i < 10; ++i)
        le_false_wake_guard_observe(&guard, raw, LE_FW_FRAME_SAMPLES);
    expect("microphone clipped",
           le_false_wake_guard_evaluate(&guard, clean, WINDOW, 0.99f, &r), 1,
           &r);
    memset(raw, 0, sizeof(raw));
    for (i = 0; i < LE_FW_HISTORY_FRAMES; ++i)
        le_false_wake_guard_observe(&guard, raw, LE_FW_FRAME_SAMPLES);
    expect("microphone recovered",
           le_false_wake_guard_evaluate(&guard, clean, WINDOW, 0.8f, &r), 0,
           &r);

    if (failures)
        return 1;
    puts("false_wake_guard: ok");
    return 0;
}
