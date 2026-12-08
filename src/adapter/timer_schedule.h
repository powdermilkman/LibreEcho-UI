#ifndef LE_TIMER_SCHEDULE_H
#define LE_TIMER_SCHEDULE_H

/*
 * Timers and alarms.
 *
 * Two kinds, and they do not share a clock. A countdown ("ten minutes from
 * now") is a duration, so it runs on the monotonic clock and is unaffected by
 * the wall clock moving. An alarm ("07:00") is a wall-clock instant, so it
 * runs on the wall clock and has to survive that clock being wrong.
 *
 * That split is not academic on this device. It has no battery-backed RTC:
 * every boot starts near the epoch and jumps years forward the moment NTP
 * lands. A countdown started before that sync would fire instantly if it were
 * stored as a wall-clock instant, and an alarm evaluated before the sync would
 * fire for every past occurrence at once. Hence: countdowns never look at the
 * wall clock, and alarms are not evaluated at all until it is credible.
 */

#include <stddef.h>

#define LE_TIMER_MAX 16
#define LE_TIMER_LABEL_MAX 48

/* A countdown shorter than a second is a mistake, not a request. The upper
   bound is a week: past that a countdown is really an alarm, and keeping it
   bounded keeps a typo from parking an entry forever. */
#define LE_TIMER_MIN_SECONDS 1
#define LE_TIMER_MAX_SECONDS (7 * 24 * 3600)

/* Ringing stops on its own. A device ringing into an empty house until its
   battery-less clock rolls over helps nobody, and the entry has to be cleared
   or it rings again on the next tick. */
#define LE_TIMER_RING_SECONDS 300

/* Snooze delays a ringing alarm by a fixed five minutes. The same length for
   the button and the voice, so "snooze" means one thing on this device. */
#define LE_TIMER_SNOOZE_SECONDS 300

/* Repeat days are a bit mask over tm_wday: bit 0 is Sunday through bit 6
   Saturday. Zero means the alarm is one-off. */
#define LE_TIMER_DAYS_ALL 0x7fU

/* What an alarm plays when it rings. AUTO is the owner's own ring sound when
   one is uploaded, else the two-tone beep (the behaviour before sounds could
   be chosen per alarm). MUSIC waits for Home Assistant to start Music
   Assistant on this Echo and falls back to AUTO when it does not. */
enum le_alarm_sound {
    LE_ALARM_SOUND_AUTO = 0,
    LE_ALARM_SOUND_BEEP,
    LE_ALARM_SOUND_MUSIC
};

/* An opaque id Home Assistant gives an alarm so it can find its own copy
   (owner, music, lights) again: letters, digits, '-' and '_' only. */
#define LE_TIMER_TAG_MAX 24

/* A timer that came due while the device was down still fires, but only if it
   is barely late. Waking the room at 03:00 for a countdown that expired at
   22:00 is worse than missing it, so anything older is dropped and reported
   as missed rather than rung. */
#define LE_TIMER_MISS_GRACE_SECONDS 60

/* Any wall clock earlier than 2020-01-01 is the boot default, not a time. */
#define LE_TIMER_CLOCK_VALID_EPOCH 1577836800LL

enum le_timer_kind {
    LE_TIMER_COUNTDOWN,
    LE_TIMER_ALARM
};

enum le_timer_state {
    LE_TIMER_STATE_FREE = 0,
    LE_TIMER_STATE_PENDING,
    LE_TIMER_STATE_RINGING
};

enum le_timer_result {
    LE_TIMER_OK = 0,
    LE_TIMER_ERR_FULL = -1,
    LE_TIMER_ERR_RANGE = -2,
    LE_TIMER_ERR_NOT_FOUND = -3,
    LE_TIMER_ERR_CLOCK = -4
};

struct le_timer {
    unsigned int id;
    enum le_timer_kind kind;
    enum le_timer_state state;
    /* Countdowns: monotonic milliseconds. Alarms: wall-clock seconds. Only
       the field matching the kind is meaningful. */
    long long due_monotonic_ms;
    long long due_epoch;
    long long ring_started_ms;
    /* Alarms only. A repeating alarm keeps its local hour and minute so it
       still rings at the same wall-clock time after a snooze moved its due
       instant, and after daylight-saving changes. */
    unsigned int repeat_days;
    int hour;
    int minute;
    /* A reminder is an alarm record that is spoken instead of rung: at its
       due time timerd says the label and does not enter the ringing state.
       Reminders always keep hour and minute, repeating or not. */
    int reminder;
    /* A one-off alarm set from a local time of day ("09:00") also keeps hour
       and minute, so le_timer_rezone() can move it when the zone changes.
       Set only for such alarms; repeating alarms and reminders always have
       hour and minute and do not need it. */
    int local_time;
    /* Set when a snooze moved the due instant. A snooze is five minutes from
       a moment, not a wall-clock time, so it must survive a zone change. */
    int snoozed;
    /* Countdowns: the length asked for, for the ring's countdown arc. Not
       persisted; a countdown restored after a restart has 0 here. */
    long long duration_ms;
    char label[LE_TIMER_LABEL_MAX];
    /* Alarms only, set after the alarm is added (le_timer_set_extras) and
       kept by timerd in a file of their own so the record format above does
       not change. ring_seconds 0 means LE_TIMER_RING_SECONDS. */
    int sound;
    int ring_seconds;
    char tag[LE_TIMER_TAG_MAX];
};

struct le_timer_set {
    struct le_timer timers[LE_TIMER_MAX];
    unsigned int next_id;
    /* Timers that came due while the device was down or the clock was wrong.
       Counted rather than rung, so the condition is visible in status. */
    unsigned int missed;
};

void le_timer_set_init(struct le_timer_set *set);

/*
 * Add a countdown of `seconds` from now. `label` may be NULL.
 * Returns LE_TIMER_OK and sets *id, or an error.
 */
int le_timer_add_countdown(struct le_timer_set *set, long long seconds,
                           const char *label, long long now_monotonic_ms,
                           unsigned int *id);

/*
 * Add an alarm at a wall-clock instant. Refused when the clock is not yet
 * credible, or when the instant is in the past: both would fire immediately,
 * which is never what was asked for. An instant on a whole local minute is
 * assumed to come from "HH:MM" (le_timer_next_alarm_epoch) and its local time
 * of day is kept for le_timer_rezone().
 */
int le_timer_add_alarm(struct le_timer_set *set, long long due_epoch,
                       const char *label, long long now_epoch,
                       unsigned int *id);

/*
 * The next local-time occurrence of hour:minute strictly after now_epoch. An
 * instant already passed today means tomorrow, so "07:00" said at 07:30 means
 * the following morning. Uses the libc local zone (TZ), as the rest of the
 * device does. Refused while the clock is not credible.
 */
int le_timer_next_alarm_epoch(long long now_epoch, int hour, int minute,
                              long long *due_epoch);

/*
 * The next local-time occurrence of hour:minute strictly after now_epoch on
 * one of the days in `days` (a LE_TIMER_DAYS_ALL style mask). Searches up to
 * eight local days ahead, recomputing each candidate from the calendar date so
 * the wall-clock time is kept across daylight-saving changes.
 */
int le_timer_next_repeat_epoch(long long now_epoch, int hour, int minute,
                               unsigned int days, long long *due_epoch);

/* Add an alarm that repeats on `days` at hour:minute. Refused while the clock
   is not credible, or when `days` is empty or out of range. */
int le_timer_add_repeat_alarm(struct le_timer_set *set, int hour, int minute,
                              unsigned int days, const char *label,
                              long long now_epoch, unsigned int *id);

/*
 * Add a spoken reminder at hour:minute. `days` is a repeat mask as for alarms;
 * zero means it fires once, at the next occurrence of that time. Refused while
 * the clock is not credible, or when the time or days are out of range.
 */
int le_timer_add_reminder(struct le_timer_set *set, int hour, int minute,
                          unsigned int days, const char *label,
                          long long now_epoch, unsigned int *id);

/* Restore a persisted reminder. Like a repeating alarm, a reminder that came
   due while the device was down is moved on (repeating) or missed (one-off). */
int le_timer_restore_reminder(struct le_timer_set *set,
                              unsigned int restore_id, long long due_epoch,
                              int hour, int minute, unsigned int days,
                              const char *label, long long now_epoch,
                              long long now_monotonic_ms, unsigned int *id);

/* Restore a persisted repeating alarm. A record that came due while the device
   was down is advanced to its next occurrence instead of being reported as
   missed, so a weekday alarm does not vanish after a long power cut. */
int le_timer_restore_repeat_alarm(struct le_timer_set *set,
                                  unsigned int restore_id, long long due_epoch,
                                  int hour, int minute, unsigned int days,
                                  const char *label, long long now_epoch,
                                  long long now_monotonic_ms,
                                  unsigned int *id);

/* Restore a persisted wall-clock due time after the clock becomes valid. A
 * due time may be slightly overdue so le_timer_step() can apply the common
 * miss grace, but stale records are rejected. */
int le_timer_restore_countdown(struct le_timer_set *set, long long due_epoch,
                               const char *label, long long now_epoch,
                               long long now_monotonic_ms, unsigned int *id);
int le_timer_restore_alarm(struct le_timer_set *set, long long due_epoch,
                           const char *label, long long now_epoch,
                           long long now_monotonic_ms, unsigned int *id);
int le_timer_restore_countdown_with_id(struct le_timer_set *set,
                                       unsigned int restore_id,
                                       long long due_epoch, const char *label,
                                       long long now_epoch,
                                       long long now_monotonic_ms,
                                       unsigned int *id);
int le_timer_restore_alarm_with_id(struct le_timer_set *set,
                                   unsigned int restore_id, long long due_epoch,
                                   const char *label, long long now_epoch,
                                   long long now_monotonic_ms,
                                   unsigned int *id);

/*
 * The device time zone changed (TZ is already updated). Recompute the due time
 * of every pending alarm and reminder that is defined by a local time of day,
 * keeping hour, minute and repeat days. Countdowns (monotonic), anything
 * ringing, snoozed alarms and one-off alarms without a recorded local time are
 * left alone. Returns how many due times changed; 0 while the clock is not
 * credible.
 */
int le_timer_rezone(struct le_timer_set *set, long long now_epoch);

int le_timer_cancel(struct le_timer_set *set, unsigned int id);
int le_timer_cancel_at(struct le_timer_set *set, unsigned int id,
                       long long now_monotonic_ms, long long now_epoch);

/*
 * Stop a ringing timer. A one-off is cleared; a repeating alarm moves to its
 * next occurrence instead of disappearing. The _at forms take the wall clock
 * for that; the plain forms clear everything and suit one-off entries only.
 * Returns how many were stopped.
 */
int le_timer_dismiss(struct le_timer_set *set, unsigned int id);
int le_timer_dismiss_all(struct le_timer_set *set);
int le_timer_dismiss_at(struct le_timer_set *set, unsigned int id,
                        long long now_epoch);
int le_timer_dismiss_all_at(struct le_timer_set *set, long long now_epoch);

/*
 * Snooze every ringing alarm: it goes back to pending and rings again
 * LE_TIMER_SNOOZE_SECONDS after now_epoch. Countdowns are not snoozed. Returns
 * how many alarms were snoozed.
 */
int le_timer_snooze_ringing(struct le_timer_set *set, long long now_epoch);

/* The same with the owner's snooze length; seconds below 60 or above 3600
   fall back to LE_TIMER_SNOOZE_SECONDS. */
int le_timer_snooze_ringing_for(struct le_timer_set *set, long long now_epoch,
                                int seconds);

/* Sound, ring length (0 = default, else 60 to 1800 s) and tag of an alarm.
   Returns LE_TIMER_ERR_RANGE for a countdown, a reminder, a bad sound, ring
   length or tag. */
int le_timer_set_extras(struct le_timer_set *set, unsigned int id, int sound,
                        int ring_seconds, const char *tag);
int le_timer_tag_valid(const char *tag);

/*
 * Advance the schedule. Newly due timers move to ringing and their ids are
 * written to `fired`; rings that have run their course are cleared.
 * Returns the number of ids written.
 */
int le_timer_step(struct le_timer_set *set, long long now_monotonic_ms,
                  long long now_epoch, unsigned int *fired, size_t fired_max);

/* Whether a fired timer id is a reminder. Reminders are spoken by the caller
   and then dismissed at once, so they never sit in the ringing state. */
int le_timer_is_reminder(const struct le_timer_set *set, unsigned int id);

int le_timer_ringing_count(const struct le_timer_set *set);
int le_timer_active_count(const struct le_timer_set *set);
struct le_timer *le_timer_find(struct le_timer_set *set, unsigned int id);

/*
 * Milliseconds until the next thing this schedule needs to do, capped at
 * `cap_ms`. The caller polls; without this it would either spin or oversleep
 * past a due timer.
 */
long long le_timer_poll_timeout_ms(const struct le_timer_set *set,
                                   long long now_monotonic_ms,
                                   long long now_epoch, long long cap_ms);

/*
 * Sunrise wake light (UI #447). The owner may ask for the LED ring to start a
 * warm fade-up this many minutes before an alarm. 0 is off, the default; any
 * other value must be within the range below.
 */
#define LE_TIMER_SUNRISE_MIN_MINUTES 5
#define LE_TIMER_SUNRISE_MAX_MINUTES 30

/* True for 0 (off) or a lead time within the sunrise range. */
int le_timer_sunrise_minutes_valid(long long minutes);

/*
 * The pending alarm whose sunrise window contains now_epoch: due minus
 * lead_minutes <= now < due. Writes its id and due instant and returns 1, or
 * returns 0 when no alarm is in its window, the lead is off, or the wall clock
 * is not yet credible. Pending alarms only: a ringing alarm is not "before".
 */
int le_timer_sunrise_due(const struct le_timer_set *set, long long now_epoch,
                         int lead_minutes, unsigned int *id,
                         long long *due_epoch);

/*
 * Milliseconds until the next sunrise window opens, capped at cap_ms. Returns
 * cap_ms when no window is pending. Lets the caller wake for the start of a
 * fade instead of sleeping through it.
 */
long long le_timer_sunrise_timeout_ms(const struct le_timer_set *set,
                                      long long now_epoch, int lead_minutes,
                                      long long cap_ms);

#endif
