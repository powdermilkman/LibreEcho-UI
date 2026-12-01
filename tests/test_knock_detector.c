/*
 * Regression contract for the knock detector.
 *
 * The signals are synthetic: a knock is a short low-frequency thump (150 and
 * 320 Hz, decaying with an 8 ms time constant), a clap is a few milliseconds
 * of broadband noise, and voice-like sound is sustained. These cases pin the
 * decision rules (two or three knocks, never one, spacing, clap and sustained
 * sound rejected, off by default, tuning validation). Thresholds in a real
 * room need the dev Echo.
 */

#include "adapter/knock_detector.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define RATE LE_KNOCK_RATE
#define SECONDS 5
#define TOTAL (RATE * SECONDS)
#define MAX_EVENTS 8

static int16_t signal_buffer[TOTAL];
static uint32_t random_state = 4242U;

static void require_condition(int condition, const char *message)
{
    if (!condition) {
        fprintf(stderr, "knock detector regression: %s\n", message);
        exit(1);
    }
}

static float random_unit(void)
{
    random_state = random_state * 1664525U + 1013904223U;
    return ((float)(random_state >> 8) / 8388608.0f) - 1.0f;
}

static void clamp_add(size_t index, float value)
{
    float sum = signal_buffer[index] + value;

    if (sum > 32767.0f) sum = 32767.0f;
    if (sum < -32768.0f) sum = -32768.0f;
    signal_buffer[index] = (int16_t)sum;
}

static void room(float amplitude)
{
    size_t n;

    for (n = 0; n < TOTAL; ++n)
        signal_buffer[n] = (int16_t)(random_unit() * amplitude);
}

static void knock_at(double seconds, float amplitude)
{
    size_t start = (size_t)(seconds * RATE);
    size_t n;

    for (n = 0; n < 40U * RATE / 1000U && start + n < TOTAL; ++n) {
        float t = (float)n / (float)RATE;
        float envelope = expf(-t / 0.008f);

        clamp_add(start + n, amplitude * envelope *
                  (0.7f * sinf(2.0f * 3.14159265f * 150.0f * t) +
                   0.3f * sinf(2.0f * 3.14159265f * 320.0f * t)));
    }
}

static void clap_at(double seconds, float amplitude)
{
    size_t start = (size_t)(seconds * RATE);
    size_t n;

    for (n = 0; n < 4U * RATE / 1000U && start + n < TOTAL; ++n)
        clamp_add(start + n, random_unit() * amplitude *
                  expf(-(float)n / (1.5f * RATE / 1000.0f)));
}

/* A vowel-like sound: 200 Hz with harmonics, held for `length` seconds. */
static void voice_at(double seconds, double length, float amplitude)
{
    size_t start = (size_t)(seconds * RATE);
    size_t n;

    for (n = 0; n < (size_t)(length * RATE) && start + n < TOTAL; ++n) {
        float t = (float)n / (float)RATE;

        clamp_add(start + n, amplitude *
                  (0.5f * sinf(2.0f * 3.14159265f * 200.0f * t) +
                   0.3f * sinf(2.0f * 3.14159265f * 400.0f * t) +
                   0.3f * sinf(2.0f * 3.14159265f * 1200.0f * t) +
                   0.2f * sinf(2.0f * 3.14159265f * 2400.0f * t)));
    }
}

static size_t run(struct le_knock_detector *detector,
                  struct le_knock_event *events)
{
    size_t count = 0;
    size_t frame;

    for (frame = 0; frame + LE_KNOCK_FRAME_SAMPLES <= TOTAL;
         frame += LE_KNOCK_FRAME_SAMPLES) {
        struct le_knock_event event;

        if (le_knock_detector_process(detector, signal_buffer + frame,
                                      &event)) {
            require_condition(count < MAX_EVENTS, "too many events");
            events[count++] = event;
        }
    }
    return count;
}

static struct le_knock_detector fresh(void)
{
    struct le_knock_detector detector;

    le_knock_detector_init(&detector);
    le_knock_detector_set_enabled(&detector, 1);
    return detector;
}

int main(void)
{
    struct le_knock_event events[MAX_EVENTS];
    struct le_knock_detector detector;
    struct le_knock_tuning tuning;
    size_t count;

    /* Off by default. */
    room(20.0f);
    knock_at(1.0, 9000.0f);
    knock_at(1.3, 9000.0f);
    le_knock_detector_init(&detector);
    require_condition(run(&detector, events) == 0, "off by default");

    /* Two knocks 300 ms apart: one event, two knocks, at the first. */
    detector = fresh();
    count = run(&detector, events);
    require_condition(count == 1 && events[0].knocks == 2,
                      "double knock is one event of two");
    require_condition(events[0].detection_sample >= RATE &&
                      events[0].detection_sample < RATE + RATE / 20,
                      "event points at the first knock");

    /* A single knock (a dropped object, a door) is never reported. */
    room(20.0f);
    knock_at(1.0, 9000.0f);
    detector = fresh();
    require_condition(run(&detector, events) == 0, "single knock ignored");

    /* Three knocks, and four, both report three. */
    room(20.0f);
    knock_at(0.5, 9000.0f);
    knock_at(0.8, 9000.0f);
    knock_at(1.1, 9000.0f);
    knock_at(3.0, 9000.0f);
    knock_at(3.25, 9000.0f);
    knock_at(3.5, 9000.0f);
    knock_at(3.75, 9000.0f);
    detector = fresh();
    count = run(&detector, events);
    require_condition(count == 2 && events[0].knocks == 3 &&
                      events[1].knocks == 3, "three and four knocks");

    /* Knocks a second apart are two singles, not a double. */
    room(20.0f);
    knock_at(1.0, 9000.0f);
    knock_at(2.0, 9000.0f);
    detector = fresh();
    require_condition(run(&detector, events) == 0, "slow knocks ignored");

    /* Two claps are the clap detector's, not knocks. */
    room(20.0f);
    clap_at(1.0, 12000.0f);
    clap_at(1.3, 12000.0f);
    detector = fresh();
    require_condition(run(&detector, events) == 0, "claps rejected");

    /* Held voice-like sound never counts, even when loud. */
    room(20.0f);
    voice_at(0.5, 0.4, 8000.0f);
    voice_at(1.0, 0.4, 8000.0f);
    voice_at(1.5, 0.4, 8000.0f);
    detector = fresh();
    require_condition(run(&detector, events) == 0, "sustained sound rejected");

    /* Too quiet for the absolute floor. */
    room(2.0f);
    knock_at(1.0, 150.0f);
    knock_at(1.3, 150.0f);
    detector = fresh();
    require_condition(run(&detector, events) == 0, "quiet knocks ignored");

    /* Knocks over a steady noisy room still pass the onset test. */
    room(400.0f);
    knock_at(1.0, 12000.0f);
    knock_at(1.3, 12000.0f);
    detector = fresh();
    count = run(&detector, events);
    require_condition(count == 1 && events[0].knocks == 2,
                      "double knock in a noisy room");

    /* Disabling drops a sequence in progress. */
    room(20.0f);
    knock_at(1.0, 9000.0f);
    knock_at(1.3, 9000.0f);
    detector = fresh();
    {
        size_t frame;
        struct le_knock_event event;
        int seen = 0;

        for (frame = 0; frame + LE_KNOCK_FRAME_SAMPLES <= TOTAL;
             frame += LE_KNOCK_FRAME_SAMPLES) {
            if (frame == (size_t)(1.4 * RATE)) {
                le_knock_detector_set_enabled(&detector, 0);
                le_knock_detector_set_enabled(&detector, 1);
            }
            seen += le_knock_detector_process(
                &detector, signal_buffer + frame, &event);
        }
        require_condition(!seen, "toggle drops the pending sequence");
    }

    /* Tuning: a wider gap turns the slow pair into a double. */
    room(20.0f);
    knock_at(1.0, 9000.0f);
    knock_at(2.0, 9000.0f);
    detector = fresh();
    le_knock_tuning_defaults(&tuning);
    tuning.gap_max_ms = 1200U;
    require_condition(le_knock_detector_set_tuning(&detector, &tuning) == 0,
                      "valid tuning accepted");
    count = run(&detector, events);
    require_condition(count == 1 && events[0].knocks == 2, "tuned gap");

    /* Out-of-range tuning is refused and changes nothing. */
    tuning.gap_min_ms = 1500U;
    require_condition(le_knock_detector_set_tuning(&detector, &tuning) < 0,
                      "gap_min over gap_max refused");
    le_knock_tuning_defaults(&tuning);
    tuning.decay_ratio = 1.5f;
    require_condition(le_knock_detector_set_tuning(&detector, &tuning) < 0,
                      "decay ratio refused");
    require_condition(detector.tuning.gap_max_ms == 1200U,
                      "refused tuning leaves the old one");

    puts("knock detector: ok");
    return 0;
}
