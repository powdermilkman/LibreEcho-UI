#ifndef LE_SOUND_EVENTS_H
#define LE_SOUND_EVENTS_H

#include <stddef.h>
#include <stdint.h>

/*
 * Sound events: household sounds (smoke alarm, doorbell, dog, baby, glass,
 * siren) reported to Home Assistant. soundd reads waked's 16 kHz mono stream
 * and runs an AudioSet classifier (YAMNet: 521 classes, 0.975 s windows) on
 * it, but only while the room is clearly louder than its own recent level.
 *
 * This file is the decision logic, kept free of the model runtime so the host
 * tests can drive it with fake scores:
 *
 *   le_sound_feed()   loudness gate and window cutting, per stream frame
 *   le_sound_scores() per-event thresholds, consecutive hits and cooldowns
 *
 * Gate. Each 100 ms block's level (dBFS) is compared with a slow baseline of
 * the room (an average over about 30 s of blocks taken while the gate was
 * closed). The gate opens when a block is at least gate_db above the baseline
 * and above floor_dbfs, and stays open for hold_ms after the last such
 * block. Audio captured while the device itself plays (the stream's PLAYBACK
 * flag) never counts and closes the gate: the classifier would mostly hear
 * the device's own music. While open, a window of the newest 15600 samples
 * is handed out every hop_samples.
 *
 * All thresholds are first guesses, tunable from the configuration, until
 * they are checked on a real Echo.
 */

#define LE_SOUND_RATE 16000U
#define LE_SOUND_WINDOW 15600U
#define LE_SOUND_CLASSES 521U
#define LE_SOUND_BLOCK 1600U
#define LE_SOUND_EVENTS 6U

enum le_sound_event_id {
    LE_SOUND_SMOKE_ALARM,
    LE_SOUND_DOORBELL,
    LE_SOUND_DOG_BARK,
    LE_SOUND_BABY_CRYING,
    LE_SOUND_GLASS_BREAKING,
    LE_SOUND_SIREN
};

/* Event id as Home Assistant sees it ("smoke_alarm", ...); NULL if out of range. */
const char *le_sound_event_name(unsigned int event);
/* Index for a name, or -1. */
int le_sound_event_index(const char *name);

struct le_sound_tuning {
    float gate_db;          /* above the room baseline; default 10 */
    float floor_dbfs;       /* never open below this; default -55 */
    unsigned int hold_ms;   /* keep classifying after the last loud block; default 3000 */
    unsigned int hop_samples; /* one window per hop while open; default 8000 (0.5 s) */
    unsigned int hits;      /* consecutive windows over threshold; default 2 */
    unsigned int cooldown_ms; /* per event after a report; default 30000 */
    float threshold[LE_SOUND_EVENTS];
};

void le_sound_tuning_default(struct le_sound_tuning *tuning);

struct le_sound_state {
    struct le_sound_tuning tuning;
    int16_t ring[LE_SOUND_WINDOW];
    unsigned int ring_next;
    unsigned int ring_fill;
    double block_sum;
    unsigned int block_n;
    float baseline_db;
    int baseline_known;
    uint64_t open_until_ms;
    unsigned int since_window;
    unsigned int streak[LE_SOUND_EVENTS];
    uint64_t quiet_until_ms[LE_SOUND_EVENTS];
    float last_db;
    uint64_t windows;
};

void le_sound_init(struct le_sound_state *state,
                   const struct le_sound_tuning *tuning);

/* Replace the tuning; keeps the baseline but restarts any hit streak. */
void le_sound_retune(struct le_sound_state *state,
                     const struct le_sound_tuning *tuning);

int le_sound_gate_open(const struct le_sound_state *state, uint64_t now_ms);

/*
 * Feed stream samples. Returns 1 and fills window (LE_SOUND_WINDOW floats in
 * [-1, 1], oldest first) when a window is due, else 0. Call again with the
 * remaining samples: at most one window is produced per call, so pass at
 * most hop_samples at a time (a stream frame is 1280 or fewer).
 */
int le_sound_feed(struct le_sound_state *state, const int16_t *samples,
                  size_t count, unsigned int flags, uint64_t now_ms,
                  float *window);

/*
 * Apply one window's class scores (LE_SOUND_CLASSES). Returns the event to
 * report, or -1. At most one event per window: the one furthest above its
 * threshold. *score gets that event's score.
 */
int le_sound_scores(struct le_sound_state *state, const float *scores,
                    uint64_t now_ms, float *score);

#endif
