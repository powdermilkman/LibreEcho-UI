#ifndef LE_SOUND_ACTIVITY_H
#define LE_SOUND_ACTIVITY_H

#include <stdint.h>

/*
 * Sound activity: is anyone moving or making noise near the device, and how
 * restless was the last minute? Built for the esphomed Home Assistant
 * sensors, from the same 16 kHz mono stream the room level sensor reads.
 *
 * The audio is cut into 100 ms blocks. A block is active when it is at least
 * LE_SOUND_ACTIVITY_RISE_DB above a tracked noise floor (and above an absolute
 * minimum, so the quietest rooms do not trigger on self-noise). The floor
 * falls at once to a quieter block and rises slowly, so a fan or fridge that
 * starts up is absorbed within about half a minute, while footsteps, rustling,
 * voices and doors stand out.
 *
 * Blocks the caller marks unusable (the device is playing its own sound, or
 * the microphone is muted) are skipped: they neither count as activity nor
 * move the floor.
 *
 * state(): 1 while an active block was seen within the hold time; otherwise
 * 0 while usable audio is fresh; otherwise -1 (unknown).
 * Restlessness: the share of active blocks over each minute, in percent,
 * known only when at least half of that minute was usable audio.
 *
 * Only these numbers leave the detector. No audio is kept.
 */

#define LE_SOUND_ACTIVITY_RATE 16000U
#define LE_SOUND_ACTIVITY_BLOCK_SAMPLES 1600U
#define LE_SOUND_ACTIVITY_RISE_DB 8.0
#define LE_SOUND_ACTIVITY_MIN_DBFS -80.0
#define LE_SOUND_ACTIVITY_FLOOR_RISE_DB_PER_BLOCK 0.05
#define LE_SOUND_ACTIVITY_HOLD_MS 60000U
#define LE_SOUND_ACTIVITY_STALE_MS 3000U
#define LE_SOUND_ACTIVITY_MINUTE_MS 60000U
#define LE_SOUND_ACTIVITY_MINUTE_MIN_BLOCKS 300U

struct le_sound_activity {
    double sum;
    unsigned int n;
    double floor_db;
    int floor_known;
    int ever_active;
    uint64_t last_active_ms;
    uint64_t last_usable_ms;
    uint64_t minute_start_ms;
    unsigned int minute_blocks;
    unsigned int minute_active;
    int restless_known;
    float restlessness;
};

void le_sound_activity_reset(struct le_sound_activity *a);
/* Feed mono S16 samples captured at now_ms; usable == 0 skips them. */
void le_sound_activity_feed(struct le_sound_activity *a, const int16_t *pcm,
                            unsigned int count, int usable, uint64_t now_ms);
/* 1 active, 0 quiet, -1 unknown. */
int le_sound_activity_state(const struct le_sound_activity *a, uint64_t now_ms);
/* Returns 1 when a minute has closed; restless_known/restlessness then hold
 * that minute's result. Call at least once a second. */
int le_sound_activity_tick(struct le_sound_activity *a, uint64_t now_ms);

#endif
