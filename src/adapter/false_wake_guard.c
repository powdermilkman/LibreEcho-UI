#include "false_wake_guard.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

void le_false_wake_guard_init(struct le_false_wake_guard *guard)
{
    memset(guard, 0, sizeof(*guard));
}

void le_false_wake_guard_set_enabled(struct le_false_wake_guard *guard,
                                     int enabled)
{
    le_false_wake_guard_init(guard);
    guard->enabled = enabled ? 1 : 0;
}

static int clipped_sample(int value)
{
    return value >= LE_FW_CLIP_SAMPLE || value <= -LE_FW_CLIP_SAMPLE;
}

void le_false_wake_guard_observe(struct le_false_wake_guard *guard,
                                 const int16_t *raw, size_t count)
{
    unsigned int clipped = 0;
    size_t i;

    if (!guard->enabled || !raw)
        return;
    for (i = 0; i < count; ++i)
        clipped += (unsigned int)clipped_sample(raw[i]);
    guard->history[guard->history_position] = clipped;
    if (++guard->history_position == LE_FW_HISTORY_FRAMES)
        guard->history_position = 0;
    if (guard->history_count < LE_FW_HISTORY_FRAMES)
        ++guard->history_count;
}

static int compare_float(const void *a, const void *b)
{
    float x = *(const float *)a, y = *(const float *)b;

    return (x > y) - (x < y);
}

int le_false_wake_guard_evaluate(struct le_false_wake_guard *guard,
                                 const int16_t *clean, size_t count,
                                 float score,
                                 struct le_false_wake_result *result)
{
    float rms[LE_FW_WINDOW_FRAMES], sorted[LE_FW_WINDOW_FRAMES];
    size_t frames, f, n, clipped = 0;
    unsigned int clipped_raw = 0, i;
    double energy_sum = 0.0;
    float peak = 0.0f, median;

    memset(result, 0, sizeof(*result));
    if (!guard->enabled || !clean)
        return 0;
    /* Judge the last second only. */
    frames = count / LE_FW_FRAME_SAMPLES;
    if (frames > LE_FW_WINDOW_FRAMES) {
        clean += (frames - LE_FW_WINDOW_FRAMES) * LE_FW_FRAME_SAMPLES;
        frames = LE_FW_WINDOW_FRAMES;
    }
    if (frames == 0)
        return 0;
    for (f = 0; f < frames; ++f) {
        const int16_t *frame = clean + f * LE_FW_FRAME_SAMPLES;
        double energy = 0.0;

        for (n = 0; n < LE_FW_FRAME_SAMPLES; ++n) {
            clipped += (size_t)clipped_sample(frame[n]);
            energy += (double)frame[n] * (double)frame[n];
        }
        energy_sum += energy;
        rms[f] = (float)sqrt(energy / LE_FW_FRAME_SAMPLES);
        sorted[f] = rms[f];
        if (rms[f] > peak)
            peak = rms[f];
    }
    qsort(sorted, frames, sizeof(sorted[0]), compare_float);
    median = sorted[frames / 2];
    for (f = 0; f < frames; ++f)
        if (rms[f] * 3.1623f >= peak)
            ++result->loud_frames;
    for (i = 0; i < guard->history_count; ++i)
        clipped_raw += guard->history[i];

    result->rms = (float)sqrt(energy_sum / (double)(frames *
                                                    LE_FW_FRAME_SAMPLES));
    result->clean_clip_ratio =
        (float)clipped / (float)(frames * LE_FW_FRAME_SAMPLES);
    result->raw_clip_ratio = guard->history_count
        ? (float)clipped_raw /
              (float)(guard->history_count * LE_FW_FRAME_SAMPLES)
        : 0.0f;
    result->transient_ratio = median > 0.0f ? peak / median
                                            : (peak > 0.0f ? 1e6f : 0.0f);
    result->clipped = result->raw_clip_ratio > LE_FW_CLIP_RATIO ||
                      result->clean_clip_ratio > LE_FW_CLIP_RATIO;
    result->transient = result->transient_ratio > LE_FW_TRANSIENT_RATIO &&
                        result->loud_frames <= LE_FW_TRANSIENT_FRAMES &&
                        score < LE_FW_STRONG_SCORE;
    result->quiet = result->rms < LE_FW_QUIET_RMS;
    result->reject = result->clipped || result->transient || result->quiet;
    return result->reject;
}

const char *le_false_wake_reason(const struct le_false_wake_result *result)
{
    return result->clipped ? "clipped"
           : result->transient ? "transient"
           : result->quiet ? "quiet" : "none";
}
