#ifndef LE_FALSE_WAKE_GUARD_H
#define LE_FALSE_WAKE_GUARD_H

#include <stddef.h>
#include <stdint.h>

/*
 * False-wake guard for libreecho-waked, after the stock front end's
 * FalseWWPrevention (it names rawMicClipped, afeOutClipped and fast/slow
 * variance thresholds).  A detection is refused when the second before it
 * was clipped (at the microphone, before the deferred gain, or in the
 * cleaned stream the model heard), when it is one short thump far above the
 * rest of that second (a door, a hand on the device), or when that second is
 * digitally silent.
 *
 * The thump rule differs from the upstream draft (LibreEcho-UI #567), which
 * compared the loudest and quietest frames: with AEC3's noise suppressor the
 * gaps between words are near zero, so every real wake word would have looked
 * "wild".  Here a transient must also be short: a wake phrase keeps many
 * frames near its peak, a knock only a few.  A strong score always survives
 * that rule.
 */

#define LE_FW_FRAME_SAMPLES 160U
/* 800 ms of per-frame microphone clipping counts. */
#define LE_FW_HISTORY_FRAMES 80U
/* The cleaned window judged before a detection: one second. */
#define LE_FW_WINDOW_FRAMES 100U
#define LE_FW_CLIP_SAMPLE 32700
/* Share of clipped samples in a window that counts as overload. */
#define LE_FW_CLIP_RATIO 0.02f
/* Loudest frame over the window's median frame that marks a transient. */
#define LE_FW_TRANSIENT_RATIO 50.0f
/* At most this many frames within 10 dB of the loudest one: a thump. */
#define LE_FW_TRANSIENT_FRAMES 5U
/* Window RMS (16-bit counts) below this is silence. */
#define LE_FW_QUIET_RMS 4.0f
/* A detection at or above this score survives the transient rule. */
#define LE_FW_STRONG_SCORE 0.90f

struct le_false_wake_result {
    float raw_clip_ratio;
    float clean_clip_ratio;
    float rms;
    float transient_ratio;
    unsigned int loud_frames;
    int clipped;
    int transient;
    int quiet;
    int reject;
};

struct le_false_wake_guard {
    int enabled;
    unsigned int history[LE_FW_HISTORY_FRAMES];
    unsigned int history_position;
    unsigned int history_count;
};

void le_false_wake_guard_init(struct le_false_wake_guard *guard);
void le_false_wake_guard_set_enabled(struct le_false_wake_guard *guard,
                                     int enabled);
/* Count microphone clipping, once per 10 ms frame, before any gain. */
void le_false_wake_guard_observe(struct le_false_wake_guard *guard,
                                 const int16_t *raw, size_t count);
/*
 * Judge a detection against the microphone clipping history and the cleaned
 * audio before it.  Returns 1 to refuse, 0 to let it through; result is
 * filled either way.
 */
int le_false_wake_guard_evaluate(struct le_false_wake_guard *guard,
                                 const int16_t *clean, size_t count,
                                 float score,
                                 struct le_false_wake_result *result);
const char *le_false_wake_reason(const struct le_false_wake_result *result);

#endif
