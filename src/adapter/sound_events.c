/* Sound events decision logic. See sound_events.h. */
#include "sound_events.h"
#include "voice_stream.h"

#include <math.h>
#include <string.h>

static const char *const names[LE_SOUND_EVENTS] = {
    "smoke_alarm", "doorbell", "dog_bark", "baby_crying", "glass_breaking", "siren"
};

/* YAMNet / AudioSet class indices (yamnet_class_map.csv) that make up each
 * event. An event's score is the highest of its classes. "Smoke detector" and
 * "Fire alarm" also catch the beeping of most CO alarms. "Glass" alone fires
 * on clinking dishes, so glass breaking uses "Shatter" only. */
static const unsigned short smoke_classes[] = {393, 394, 0};
static const unsigned short doorbell_classes[] = {349, 350, 0};
static const unsigned short dog_classes[] = {69, 70, 73, 0};
static const unsigned short baby_classes[] = {20, 0};
static const unsigned short glass_classes[] = {437, 0};
static const unsigned short siren_classes[] = {317, 318, 319, 390, 391, 0};
static const unsigned short *const classes[LE_SOUND_EVENTS] = {
    smoke_classes, doorbell_classes, dog_classes, baby_classes, glass_classes, siren_classes
};
static const float default_threshold[LE_SOUND_EVENTS] = {
    0.25f, 0.30f, 0.40f, 0.40f, 0.30f, 0.40f
};

/* The room baseline follows closed-gate blocks over about 30 s (300 blocks)
 * and open-gate blocks at half that rate, so a sound that never stops (a
 * vacuum, a running tap) raises the baseline within a minute or two and the
 * gate closes again instead of classifying it forever. */
#define BASELINE_CLOSED 0.0033f
#define BASELINE_OPEN 0.0017f
#define FLOOR_DB -90.0f

const char *le_sound_event_name(unsigned int event)
{
    return event < LE_SOUND_EVENTS ? names[event] : NULL;
}

int le_sound_event_index(const char *name)
{
    unsigned int i;

    for (i = 0; name && i < LE_SOUND_EVENTS; i++)
        if (!strcmp(name, names[i]))
            return (int)i;
    return -1;
}

void le_sound_tuning_default(struct le_sound_tuning *tuning)
{
    unsigned int i;

    tuning->gate_db = 10.0f;
    tuning->floor_dbfs = -55.0f;
    tuning->hold_ms = 3000U;
    tuning->hop_samples = 8000U;
    tuning->hits = 2U;
    tuning->cooldown_ms = 30000U;
    for (i = 0; i < LE_SOUND_EVENTS; i++)
        tuning->threshold[i] = default_threshold[i];
}

void le_sound_init(struct le_sound_state *state,
                   const struct le_sound_tuning *tuning)
{
    memset(state, 0, sizeof(*state));
    if (tuning)
        state->tuning = *tuning;
    else
        le_sound_tuning_default(&state->tuning);
    state->last_db = FLOOR_DB;
}

void le_sound_retune(struct le_sound_state *state,
                     const struct le_sound_tuning *tuning)
{
    state->tuning = *tuning;
    memset(state->streak, 0, sizeof(state->streak));
}

int le_sound_gate_open(const struct le_sound_state *state, uint64_t now_ms)
{
    return state->open_until_ms && now_ms < state->open_until_ms;
}

static void block_done(struct le_sound_state *state, uint64_t now_ms)
{
    double ms = state->block_sum / (double)state->block_n / (32768.0 * 32768.0);
    float db = ms > 0.0 ? (float)(10.0 * log10(ms)) : FLOOR_DB;
    int open = le_sound_gate_open(state, now_ms);

    if (db < FLOOR_DB)
        db = FLOOR_DB;
    state->last_db = db;
    if (!state->baseline_known) {
        state->baseline_db = db;
        state->baseline_known = 1;
    } else if (db >= state->baseline_db + state->tuning.gate_db &&
               db >= state->tuning.floor_dbfs) {
        if (!open)
            state->since_window = state->tuning.hop_samples;
        state->open_until_ms = now_ms + state->tuning.hold_ms;
    }
    state->baseline_db += (db - state->baseline_db) *
                          (open ? BASELINE_OPEN : BASELINE_CLOSED);
    state->block_sum = 0.0;
    state->block_n = 0;
}

int le_sound_feed(struct le_sound_state *state, const int16_t *samples,
                  size_t count, unsigned int flags, uint64_t now_ms,
                  float *window)
{
    size_t i;
    unsigned int k;

    if (flags & LE_VOICE_STREAM_FLAG_PLAYBACK) {
        /* The device's own sound: no level, no window, no open gate. */
        state->open_until_ms = 0;
        state->block_sum = 0.0;
        state->block_n = 0;
        state->ring_fill = 0;
        memset(state->streak, 0, sizeof(state->streak));
        return 0;
    }
    for (i = 0; i < count; i++) {
        double v = samples[i];

        state->ring[state->ring_next] = samples[i];
        state->ring_next = (state->ring_next + 1U) % LE_SOUND_WINDOW;
        if (state->ring_fill < LE_SOUND_WINDOW)
            state->ring_fill++;
        state->block_sum += v * v;
        if (++state->block_n == LE_SOUND_BLOCK)
            block_done(state, now_ms);
        if (le_sound_gate_open(state, now_ms))
            state->since_window++;
    }
    if (!le_sound_gate_open(state, now_ms)) {
        memset(state->streak, 0, sizeof(state->streak));
        return 0;
    }
    if (state->ring_fill < LE_SOUND_WINDOW ||
        state->since_window < state->tuning.hop_samples)
        return 0;
    state->since_window = 0;
    for (k = 0; k < LE_SOUND_WINDOW; k++)
        window[k] = (float)state->ring[(state->ring_next + k) % LE_SOUND_WINDOW] /
                    32768.0f;
    state->windows++;
    return 1;
}

int le_sound_scores(struct le_sound_state *state, const float *scores,
                    uint64_t now_ms, float *score)
{
    int best = -1;
    float best_margin = 0.0f, best_score = 0.0f;
    unsigned int e;

    for (e = 0; e < LE_SOUND_EVENTS; e++) {
        float s = 0.0f;
        const unsigned short *c;

        for (c = classes[e]; *c; c++)
            if (scores[*c] > s)
                s = scores[*c];
        if (s < state->tuning.threshold[e]) {
            state->streak[e] = 0;
            continue;
        }
        if (now_ms < state->quiet_until_ms[e]) {
            /* Cooling down: a later report needs a fresh run of hits. */
            state->streak[e] = 0;
            continue;
        }
        if (++state->streak[e] < state->tuning.hits)
            continue;
        if (best < 0 || s - state->tuning.threshold[e] > best_margin) {
            best = (int)e;
            best_margin = s - state->tuning.threshold[e];
            best_score = s;
        }
    }
    if (best >= 0) {
        state->quiet_until_ms[best] = now_ms + state->tuning.cooldown_ms;
        state->streak[best] = 0;
        if (score)
            *score = best_score;
    }
    return best;
}
