#define _POSIX_C_SOURCE 200809L

#include "knock_detector.h"

#include <math.h>
#include <string.h>

#define LE_KNOCK_MIN_NOISE 4.0f
#define LE_KNOCK_NOISE_FALL 0.10f
#define LE_KNOCK_NOISE_RISE 0.01f
#define LE_KNOCK_FRAME_MS 10U

/* Goertzel centres in Hz. A 10 ms frame gives 100 Hz bins. */
static const float knock_low_hz[LE_KNOCK_LOW_BANDS] = {
    100.0f, 200.0f, 300.0f, 500.0f
};
static const float knock_high_hz[LE_KNOCK_HIGH_BANDS] = {
    1500.0f, 2500.0f, 4000.0f, 6000.0f
};

void le_knock_tuning_defaults(struct le_knock_tuning *tuning)
{
    tuning->onset_ratio = 12.0f;
    tuning->min_energy = 10000.0f;
    tuning->crest_min = 2.0f;
    tuning->low_ratio_min = 4.0f;
    tuning->decay_ratio = 0.25f;
    tuning->watch_frames = 6U;
    tuning->gap_min_ms = 120U;
    tuning->gap_max_ms = 600U;
}

static void reset_sequence(struct le_knock_detector *detector)
{
    detector->frames = 0;
    detector->noise_energy = LE_KNOCK_MIN_NOISE;
    detector->watching = 0;
    detector->watch_peak_energy = 0.0f;
    detector->watch_peak_frame = 0;
    detector->watch_start_frame = 0;
    detector->count = 0;
    detector->first_frame = 0;
    detector->last_frame = 0;
}

void le_knock_detector_init(struct le_knock_detector *detector)
{
    memset(detector, 0, sizeof(*detector));
    le_knock_tuning_defaults(&detector->tuning);
    reset_sequence(detector);
}

void le_knock_detector_set_enabled(struct le_knock_detector *detector,
                                   int enabled)
{
    reset_sequence(detector);
    detector->enabled = enabled ? 1 : 0;
}

int le_knock_detector_set_tuning(struct le_knock_detector *detector,
                                 const struct le_knock_tuning *t)
{
    if (!(t->onset_ratio >= 1.0f && t->onset_ratio <= 1000.0f) ||
        !(t->min_energy >= 0.0f && t->min_energy <= 1.0e9f) ||
        !(t->crest_min >= 1.0f && t->crest_min <= 20.0f) ||
        !(t->low_ratio_min >= 0.1f && t->low_ratio_min <= 1000.0f) ||
        !(t->decay_ratio > 0.0f && t->decay_ratio < 1.0f) ||
        t->watch_frames < 1U || t->watch_frames > 50U ||
        t->gap_min_ms < LE_KNOCK_FRAME_MS || t->gap_max_ms > 2000U ||
        t->gap_min_ms >= t->gap_max_ms)
        return -1;
    detector->tuning = *t;
    reset_sequence(detector);
    return 0;
}

static float goertzel(const int16_t *samples, float hz)
{
    const float coefficient =
        2.0f * cosf(2.0f * 3.14159265f * hz / (float)LE_KNOCK_RATE);
    float s1 = 0.0f;
    float s2 = 0.0f;
    size_t n;

    for (n = 0; n < LE_KNOCK_FRAME_SAMPLES; ++n) {
        const float s0 = (float)samples[n] + coefficient * s1 - s2;

        s2 = s1;
        s1 = s0;
    }
    return s1 * s1 + s2 * s2 - coefficient * s1 * s2;
}

/* Low band power over high band power; only paid for onset frames. */
static float low_ratio(const int16_t *samples)
{
    float low = 0.0f;
    float high = 0.0f;
    unsigned int band;

    for (band = 0; band < LE_KNOCK_LOW_BANDS; ++band)
        low += goertzel(samples, knock_low_hz[band]);
    for (band = 0; band < LE_KNOCK_HIGH_BANDS; ++band)
        high += goertzel(samples, knock_high_hz[band]);
    if (high < 1.0f)
        high = 1.0f;
    return low / high;
}

static void frame_features(const int16_t *samples, float *energy,
                           float *crest)
{
    float sum = 0.0f;
    float peak = 0.0f;
    size_t n;

    for (n = 0; n < LE_KNOCK_FRAME_SAMPLES; ++n) {
        const float value = (float)samples[n];
        const float magnitude = value < 0.0f ? -value : value;

        sum += value * value;
        if (magnitude > peak)
            peak = magnitude;
    }
    *energy = sum / (float)LE_KNOCK_FRAME_SAMPLES;
    *crest = *energy > 0.0f ? peak / sqrtf(*energy) : 0.0f;
}

/* Ends the sequence; reports it when it held at least two knocks. */
static int finish(struct le_knock_detector *detector,
                  struct le_knock_event *event)
{
    unsigned int count = detector->count;

    detector->count = 0;
    if (count < 2U)
        return 0;
    event->detection_sample =
        detector->first_frame * LE_KNOCK_FRAME_SAMPLES;
    event->knocks = count > LE_KNOCK_MAX_COUNT ? LE_KNOCK_MAX_COUNT : count;
    return 1;
}

int le_knock_detector_process(struct le_knock_detector *detector,
                              const int16_t *samples,
                              struct le_knock_event *event)
{
    const struct le_knock_tuning *t = &detector->tuning;
    const uint64_t gap_min = t->gap_min_ms / LE_KNOCK_FRAME_MS;
    const uint64_t gap_max = t->gap_max_ms / LE_KNOCK_FRAME_MS;
    uint64_t frame;
    float energy;
    float crest;
    int accepted = 0;
    uint64_t accepted_frame = 0;

    if (!detector->enabled)
        return 0;
    frame = detector->frames++;
    frame_features(samples, &energy, &crest);

    if (detector->watching) {
        if (energy > detector->watch_peak_energy) {
            detector->watch_peak_energy = energy;
            detector->watch_peak_frame = frame;
        } else if (energy <= detector->watch_peak_energy * t->decay_ratio) {
            accepted = 1;
            accepted_frame = detector->watch_peak_frame;
            detector->watching = 0;
        }
        if (detector->watching &&
            frame - detector->watch_start_frame >= t->watch_frames) {
            /* Sustained: speech, music or a long rumble, not a knock. The
               sound is the room now, so the floor jumps to it; otherwise
               the slow rise would let the same sound start a new watch
               every few frames and its end would read as a decay. */
            detector->watching = 0;
            if (energy > detector->noise_energy)
                detector->noise_energy = energy;
        }
    } else if ((!detector->count ||
                frame - detector->last_frame >= gap_min) &&
               energy >= detector->noise_energy * t->onset_ratio &&
               energy >= t->min_energy &&
               crest >= t->crest_min &&
               low_ratio(samples) >= t->low_ratio_min) {
        detector->watching = 1;
        detector->watch_start_frame = frame;
        detector->watch_peak_energy = energy;
        detector->watch_peak_frame = frame;
    }

    if (!detector->watching && !accepted) {
        const float rate = energy < detector->noise_energy
            ? LE_KNOCK_NOISE_FALL : LE_KNOCK_NOISE_RISE;

        detector->noise_energy += (energy - detector->noise_energy) * rate;
        if (detector->noise_energy < LE_KNOCK_MIN_NOISE)
            detector->noise_energy = LE_KNOCK_MIN_NOISE;
    }

    if (accepted) {
        ++detector->accepted_count;
        if (!detector->count)
            detector->first_frame = accepted_frame;
        if (detector->count < LE_KNOCK_MAX_COUNT + 1U)
            ++detector->count;
        detector->last_frame = accepted_frame;
        return 0;
    }
    if (detector->count && !detector->watching &&
        frame - detector->last_frame > gap_max)
        return finish(detector, event);
    return 0;
}
