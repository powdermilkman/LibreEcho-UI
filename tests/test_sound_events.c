/* Sound events decision logic (src/adapter/sound_events.c): loudness gate,
 * window cutting, per-event thresholds, consecutive hits and cooldowns. */
#include "sound_events.h"
#include "voice_stream.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures;
#define CHECK(c, m) do { if (!(c)) { fprintf(stderr, "sound events: %s (line %d)\n", m, __LINE__); failures++; } } while (0)

static float window[LE_SOUND_WINDOW];

/* Feeds `ms` of a constant-amplitude tone-like signal (alternating sign) in
 * 80 ms frames starting at *t; returns the number of windows produced. */
static unsigned feed(struct le_sound_state *s, int amplitude, unsigned ms, unsigned flags, uint64_t *t)
{
    static int16_t frame[1280];
    unsigned produced = 0, i, n;

    for (i = 0; i < 1280; i++)
        frame[i] = (int16_t)(i % 2 ? amplitude : -amplitude);
    for (n = 0; n < ms / 80; n++) {
        produced += (unsigned)le_sound_feed(s, frame, 1280, flags, *t, window);
        *t += 80;
    }
    return produced;
}

static void scores_for(float *scores, unsigned cls, float value)
{
    memset(scores, 0, LE_SOUND_CLASSES * sizeof(float));
    if (cls < LE_SOUND_CLASSES)
        scores[cls] = value;
}

int main(void)
{
    struct le_sound_state s;
    struct le_sound_tuning t;
    float scores[LE_SOUND_CLASSES], score = 0;
    uint64_t now = 1000;
    unsigned w;

    CHECK(!strcmp(le_sound_event_name(LE_SOUND_SMOKE_ALARM), "smoke_alarm"), "names");
    CHECK(le_sound_event_index("glass_breaking") == LE_SOUND_GLASS_BREAKING, "index");
    CHECK(le_sound_event_index("cat") == -1 && le_sound_event_name(99) == NULL, "unknown names");

    /* A steady quiet room: the gate never opens, so nothing is classified. */
    le_sound_init(&s, NULL);
    CHECK(feed(&s, 100, 10000, 0, &now) == 0, "steady room produced windows");
    CHECK(!le_sound_gate_open(&s, now), "gate open in a steady room");

    /* A sound 10 dB+ over the baseline opens the gate: a window at once,
     * then one per 0.5 s while it lasts. */
    w = feed(&s, 2000, 2000, 0, &now);
    CHECK(w >= 3 && w <= 5, "loud sound should give a window per 0.5 s");
    CHECK(le_sound_gate_open(&s, now), "gate should be open during the sound");
    /* Windows hold the newest audio, scaled to [-1, 1]. */
    CHECK(fabsf(fabsf(window[LE_SOUND_WINDOW - 1]) - 2000.0f / 32768.0f) < 1e-6f, "window scaling");

    /* The gate holds 3 s after the last loud block, then closes. */
    w = feed(&s, 100, 2400, 0, &now);
    CHECK(w >= 3, "gate should hold after the sound ends");
    feed(&s, 100, 1600, 0, &now);
    CHECK(!le_sound_gate_open(&s, now), "gate should close after the hold");
    CHECK(feed(&s, 100, 2000, 0, &now) == 0, "closed gate produced windows");

    /* Loud audio below the absolute floor never opens it (-55 dBFS: amplitude ~58). */
    le_sound_init(&s, NULL);
    feed(&s, 2, 5000, 0, &now);
    CHECK(feed(&s, 40, 2000, 0, &now) == 0, "sound under the floor opened the gate");

    /* The device's own playback never counts, however loud. */
    le_sound_init(&s, NULL);
    feed(&s, 100, 5000, 0, &now);
    CHECK(feed(&s, 8000, 3000, LE_VOICE_STREAM_FLAG_PLAYBACK, &now) == 0, "playback produced windows");
    CHECK(!le_sound_gate_open(&s, now), "playback opened the gate");

    /* A sound that never stops raises the baseline and closes the gate in
     * well under three minutes, instead of classifying forever. */
    le_sound_init(&s, NULL);
    feed(&s, 100, 5000, 0, &now);
    feed(&s, 2000, 180000, 0, &now);
    CHECK(!le_sound_gate_open(&s, now) || feed(&s, 2000, 10000, 0, &now) == 0, "steady noise kept the gate open");

    /* Scores: two consecutive windows over threshold report once, then the
     * event is quiet for the cooldown. */
    le_sound_init(&s, NULL);
    scores_for(scores, 393, 0.6f); /* Smoke detector */
    CHECK(le_sound_scores(&s, scores, now, &score) == -1, "one window should not report");
    CHECK(le_sound_scores(&s, scores, now + 500, &score) == LE_SOUND_SMOKE_ALARM, "two windows should report");
    CHECK(fabsf(score - 0.6f) < 1e-6f, "reported score");
    CHECK(le_sound_scores(&s, scores, now + 1000, &score) == -1, "cooldown ignored");
    CHECK(le_sound_scores(&s, scores, now + 1500, &score) == -1, "cooldown ignored");
    CHECK(le_sound_scores(&s, scores, now + 31000, &score) == -1, "streak should restart after a report");
    CHECK(le_sound_scores(&s, scores, now + 31500, &score) == LE_SOUND_SMOKE_ALARM, "reports again after cooldown");

    /* A window under threshold breaks the streak. */
    le_sound_init(&s, NULL);
    scores_for(scores, 70, 0.5f); /* Bark */
    le_sound_scores(&s, scores, now, NULL);
    scores_for(scores, 70, 0.1f);
    le_sound_scores(&s, scores, now + 500, NULL);
    scores_for(scores, 70, 0.5f);
    CHECK(le_sound_scores(&s, scores, now + 1000, NULL) == -1, "broken streak reported");
    CHECK(le_sound_scores(&s, scores, now + 1500, NULL) == LE_SOUND_DOG_BARK, "dog after two windows");

    /* "Glass" alone is clinking dishes, not breaking glass. */
    le_sound_init(&s, NULL);
    scores_for(scores, 435, 0.9f);
    le_sound_scores(&s, scores, now, NULL);
    CHECK(le_sound_scores(&s, scores, now + 500, NULL) == -1, "Glass class reported glass breaking");

    /* Tuning: one hit, a higher threshold. */
    le_sound_tuning_default(&t);
    t.hits = 1;
    t.threshold[LE_SOUND_DOORBELL] = 0.8f;
    le_sound_init(&s, &t);
    scores_for(scores, 350, 0.7f); /* Ding-dong under 0.8 */
    CHECK(le_sound_scores(&s, scores, now, NULL) == -1, "under a raised threshold");
    scores_for(scores, 349, 0.85f);
    CHECK(le_sound_scores(&s, scores, now, NULL) == LE_SOUND_DOORBELL, "one hit with hits=1");

    /* Two events at once: the one furthest over its threshold wins. */
    le_sound_init(&s, NULL);
    scores_for(scores, 20, 0.95f); /* baby, 0.55 over */
    scores[390] = 0.5f;            /* siren, 0.10 over */
    le_sound_scores(&s, scores, now, NULL);
    CHECK(le_sound_scores(&s, scores, now + 500, NULL) == LE_SOUND_BABY_CRYING, "best margin wins");

    if (failures)
        return 1;
    printf("sound events: ok\n");
    return 0;
}
