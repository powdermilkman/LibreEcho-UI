#ifndef LE_SLEEP_TIMER_H
#define LE_SLEEP_TIMER_H

#include <stdint.h>

/*
 * Sleep timer: "stop the audiobook in 30 minutes". Pure timing logic for
 * esphomed, which owns the volume, the ring and the pause.
 *
 * States: idle, counting (nothing changes yet), fading (the master volume
 * steps down on a quadratic curve, start * (1 - x)^2, and the ring shows a
 * dim glow that dims with it), and holding (playback was paused at the end;
 * the volume stays at 0 until playback has really stopped, then the volume
 * from before the fade comes back so the next play starts at the old level).
 *
 * "minutes" is the time until the pause. The fade is the last fade_seconds
 * of it, so a 30 minute timer with a 120 s fade starts fading at 28 minutes.
 * A fade longer than the timer starts at once.
 *
 * The volume before the fade is read when the fade begins, not when the
 * timer starts, so a volume change during the countdown is respected.
 */

#define LE_SLEEP_MINUTES_MAX 720
#define LE_SLEEP_FADE_MAX_SECONDS 600
#define LE_SLEEP_HOLD_MAX_MS 20000U
#define LE_SLEEP_GLOW_START 30

enum le_sleep_state { LE_SLEEP_IDLE = 0, LE_SLEEP_COUNTING, LE_SLEEP_FADING, LE_SLEEP_HOLDING };
enum le_sleep_step { LE_SLEEP_NONE = 0, LE_SLEEP_FADE_BEGIN, LE_SLEEP_FINISH, LE_SLEEP_RELEASE };

struct le_sleep {
    enum le_sleep_state state;
    uint64_t end_ms;      /* when playback is paused */
    uint32_t fade_ms;
    int start_volume;     /* master volume when the fade began, -1 before */
    uint64_t hold_until;
};

void le_sleep_init(struct le_sleep *s);
/* Starts or changes the timer. Returns -1 for out-of-range arguments (nothing
 * changes). A timer already fading or holding is replaced; *restore is then
 * the volume to put back first, otherwise -1. */
int le_sleep_start(struct le_sleep *s, uint64_t now, int minutes, int fade_seconds, int *restore);
/* Stops the timer. Returns the volume to put back (fading or holding), or -1. */
int le_sleep_cancel(struct le_sleep *s);
/* One step of the clock. current_volume is the master volume now (read only
 * when the fade begins); playing says whether media still plays (read only
 * while holding). FADE_BEGIN: show the glow. FINISH: pause playback (the
 * volume is 0). RELEASE: put back *restore, clear the glow. */
enum le_sleep_step le_sleep_tick(struct le_sleep *s, uint64_t now, int current_volume, int playing, int *restore);
/* The master volume the fade wants now, or -1 when not fading. */
int le_sleep_volume(const struct le_sleep *s, uint64_t now);
/* The glow brightness (1..LE_SLEEP_GLOW_START) while fading, or 0. */
int le_sleep_glow(const struct le_sleep *s, uint64_t now);
/* Whole minutes until the pause, rounded up; 0 when idle or holding. */
int le_sleep_minutes_left(const struct le_sleep *s, uint64_t now);
int le_sleep_restore_volume(const struct le_sleep *s);

#endif
