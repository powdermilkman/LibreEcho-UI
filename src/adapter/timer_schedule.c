#include "timer_schedule.h"

#include <limits.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

static struct le_timer *free_slot(struct le_timer_set *set)
{
    size_t i;

    for (i = 0; i < LE_TIMER_MAX; ++i)
        if (set->timers[i].state == LE_TIMER_STATE_FREE)
            return &set->timers[i];
    return NULL;
}

static void set_label(struct le_timer *timer, const char *label)
{
    if (!label || !label[0]) {
        timer->label[0] = '\0';
        return;
    }
    strncpy(timer->label, label, LE_TIMER_LABEL_MAX - 1);
    timer->label[LE_TIMER_LABEL_MAX - 1] = '\0';
}

void le_timer_set_init(struct le_timer_set *set)
{
    if (!set)
        return;
    memset(set, 0, sizeof(*set));
    /* Ids start at 1 so that 0 is never a valid id and an uninitialised
       variable cannot address a real timer. */
    set->next_id = 1;
}

int le_timer_add_countdown(struct le_timer_set *set, long long seconds,
                           const char *label, long long now_monotonic_ms,
                           unsigned int *id)
{
    struct le_timer *timer;

    if (!set)
        return LE_TIMER_ERR_NOT_FOUND;
    if (seconds < LE_TIMER_MIN_SECONDS || seconds > LE_TIMER_MAX_SECONDS)
        return LE_TIMER_ERR_RANGE;
    timer = free_slot(set);
    if (!timer)
        return LE_TIMER_ERR_FULL;

    memset(timer, 0, sizeof(*timer));
    timer->id = set->next_id++;
    timer->kind = LE_TIMER_COUNTDOWN;
    timer->state = LE_TIMER_STATE_PENDING;
    timer->due_monotonic_ms = now_monotonic_ms + seconds * 1000LL;
    timer->duration_ms = seconds * 1000LL;
    set_label(timer, label);
    if (id)
        *id = timer->id;
    return LE_TIMER_OK;
}

int le_timer_add_alarm(struct le_timer_set *set, long long due_epoch,
                       const char *label, long long now_epoch,
                       unsigned int *id)
{
    struct le_timer *timer;

    if (!set)
        return LE_TIMER_ERR_NOT_FOUND;
    /* Without a credible clock every alarm is nonsense: "07:00" cannot be
       placed, and any instant compares as long past. Refusing is honest;
       accepting would mean ringing the moment NTP lands. */
    if (now_epoch < LE_TIMER_CLOCK_VALID_EPOCH)
        return LE_TIMER_ERR_CLOCK;
    if (due_epoch <= now_epoch)
        return LE_TIMER_ERR_RANGE;
    timer = free_slot(set);
    if (!timer)
        return LE_TIMER_ERR_FULL;

    memset(timer, 0, sizeof(*timer));
    timer->id = set->next_id++;
    timer->kind = LE_TIMER_ALARM;
    timer->state = LE_TIMER_STATE_PENDING;
    timer->due_epoch = due_epoch;
    {
        time_t when = (time_t)due_epoch;
        struct tm *zoned = localtime(&when);

        if (zoned && zoned->tm_sec == 0) {
            timer->local_time = 1;
            timer->hour = zoned->tm_hour;
            timer->minute = zoned->tm_min;
        }
    }
    set_label(timer, label);
    if (id)
        *id = timer->id;
    return LE_TIMER_OK;
}

static int restore_timer(struct le_timer_set *set, enum le_timer_kind kind,
                         unsigned int restore_id, long long due_epoch,
                         const char *label,
                         long long now_epoch, long long now_monotonic_ms,
                         unsigned int *id, unsigned int days, int hour,
                         int minute, int reminder)
{
    struct le_timer *timer;
    long long delta;

    if (!set)
        return LE_TIMER_ERR_NOT_FOUND;
    if (now_epoch < LE_TIMER_CLOCK_VALID_EPOCH)
        return LE_TIMER_ERR_CLOCK;
    if (reminder && (kind != LE_TIMER_ALARM || (days & ~LE_TIMER_DAYS_ALL) ||
                     hour < 0 || hour > 23 || minute < 0 || minute > 59))
        return LE_TIMER_ERR_RANGE;
    if (!days && !reminder && hour >= 0 &&
        (kind != LE_TIMER_ALARM || hour > 23 || minute < 0 || minute > 59))
        return LE_TIMER_ERR_RANGE;
    if (days) {
        /* A repeat that expired while the device was down is not a miss: its
           next occurrence is still wanted. */
        if (kind != LE_TIMER_ALARM || (days & ~LE_TIMER_DAYS_ALL) ||
            hour < 0 || hour > 23 || minute < 0 || minute > 59)
            return LE_TIMER_ERR_RANGE;
        if (due_epoch - now_epoch < -LE_TIMER_MISS_GRACE_SECONDS) {
            if (le_timer_next_repeat_epoch(now_epoch, hour, minute, days,
                                           &due_epoch) != LE_TIMER_OK)
                return LE_TIMER_ERR_RANGE;
        }
    }
    delta = due_epoch - now_epoch;
    if (!days && delta < -LE_TIMER_MISS_GRACE_SECONDS)
        return LE_TIMER_ERR_RANGE;
    if (kind == LE_TIMER_COUNTDOWN && delta > LE_TIMER_MAX_SECONDS)
        return LE_TIMER_ERR_RANGE;
    if (restore_id && le_timer_find(set, restore_id))
        return LE_TIMER_ERR_NOT_FOUND;
    timer = free_slot(set);
    if (!timer)
        return LE_TIMER_ERR_FULL;

    memset(timer, 0, sizeof(*timer));
    if (restore_id) {
        timer->id = restore_id;
        if (restore_id >= set->next_id)
            set->next_id = restore_id == UINT_MAX ? 1 : restore_id + 1;
    } else {
        timer->id = set->next_id++;
        if (!timer->id)
            timer->id = set->next_id++;
    }
    timer->kind = kind;
    timer->state = LE_TIMER_STATE_PENDING;
    timer->due_epoch = due_epoch;
    timer->due_monotonic_ms = now_monotonic_ms + delta * 1000LL;
    timer->repeat_days = days;
    timer->reminder = reminder;
    /* A one-off alarm saved with a local time (days zero, hour >= 0) keeps
       it; older records carry none (callers pass hour -1). */
    timer->local_time = !days && !reminder && hour >= 0;
    timer->hour = days || reminder || timer->local_time ? hour : 0;
    timer->minute = days || reminder || timer->local_time ? minute : 0;
    set_label(timer, label);
    if (id)
        *id = timer->id;
    return LE_TIMER_OK;
}

int le_timer_next_repeat_epoch(long long now_epoch, int hour, int minute,
                               unsigned int days, long long *due_epoch)
{
    time_t now = (time_t)now_epoch;
    struct tm *zoned;
    struct tm today;
    int offset;

    if (!due_epoch)
        return LE_TIMER_ERR_RANGE;
    if (now_epoch < LE_TIMER_CLOCK_VALID_EPOCH)
        return LE_TIMER_ERR_CLOCK;
    if (hour < 0 || hour > 23 || minute < 0 || minute > 59 ||
        !(days & LE_TIMER_DAYS_ALL) || (days & ~LE_TIMER_DAYS_ALL))
        return LE_TIMER_ERR_RANGE;
    zoned = localtime(&now);
    if (!zoned)
        return LE_TIMER_ERR_CLOCK;
    today = *zoned;
    /* Eight local days cover every weekday once, plus today again for a
       slot that has already passed. */
    for (offset = 0; offset <= 7; ++offset) {
        struct tm candidate = today;
        time_t due;

        candidate.tm_mday += offset;
        candidate.tm_hour = hour;
        candidate.tm_min = minute;
        candidate.tm_sec = 0;
        candidate.tm_isdst = -1;
        due = mktime(&candidate);
        if (due == (time_t)-1 || (long long)due <= now_epoch)
            continue;
        /* mktime normalises the candidate, so tm_wday is the real weekday of
           the local date it resolved to. */
        if (!((days >> candidate.tm_wday) & 1U))
            continue;
        *due_epoch = (long long)due;
        return LE_TIMER_OK;
    }
    return LE_TIMER_ERR_RANGE;
}

int le_timer_add_repeat_alarm(struct le_timer_set *set, int hour, int minute,
                              unsigned int days, const char *label,
                              long long now_epoch, unsigned int *id)
{
    struct le_timer *timer;
    long long due;
    int result;

    if (!set)
        return LE_TIMER_ERR_NOT_FOUND;
    result = le_timer_next_repeat_epoch(now_epoch, hour, minute, days, &due);
    if (result != LE_TIMER_OK)
        return result;
    timer = free_slot(set);
    if (!timer)
        return LE_TIMER_ERR_FULL;

    memset(timer, 0, sizeof(*timer));
    timer->id = set->next_id++;
    timer->kind = LE_TIMER_ALARM;
    timer->state = LE_TIMER_STATE_PENDING;
    timer->due_epoch = due;
    timer->repeat_days = days;
    timer->hour = hour;
    timer->minute = minute;
    set_label(timer, label);
    if (id)
        *id = timer->id;
    return LE_TIMER_OK;
}

int le_timer_add_reminder(struct le_timer_set *set, int hour, int minute,
                          unsigned int days, const char *label,
                          long long now_epoch, unsigned int *id)
{
    struct le_timer *timer;
    long long due;
    int result;

    if (!set)
        return LE_TIMER_ERR_NOT_FOUND;
    if (hour < 0 || hour > 23 || minute < 0 || minute > 59 ||
        (days & ~LE_TIMER_DAYS_ALL))
        return LE_TIMER_ERR_RANGE;
    if (days)
        result = le_timer_next_repeat_epoch(now_epoch, hour, minute, days,
                                            &due);
    else
        result = le_timer_next_alarm_epoch(now_epoch, hour, minute, &due);
    if (result != LE_TIMER_OK)
        return result;
    timer = free_slot(set);
    if (!timer)
        return LE_TIMER_ERR_FULL;

    memset(timer, 0, sizeof(*timer));
    timer->id = set->next_id++;
    timer->kind = LE_TIMER_ALARM;
    timer->state = LE_TIMER_STATE_PENDING;
    timer->due_epoch = due;
    timer->repeat_days = days;
    timer->reminder = 1;
    timer->hour = hour;
    timer->minute = minute;
    set_label(timer, label);
    if (id)
        *id = timer->id;
    return LE_TIMER_OK;
}

int le_timer_is_reminder(const struct le_timer_set *set, unsigned int id)
{
    size_t i;

    if (!set || !id)
        return 0;
    for (i = 0; i < LE_TIMER_MAX; ++i)
        if (set->timers[i].state != LE_TIMER_STATE_FREE &&
            set->timers[i].id == id)
            return set->timers[i].reminder;
    return 0;
}

int le_timer_next_alarm_epoch(long long now_epoch, int hour, int minute,
                              long long *due_epoch)
{
    struct tm *zoned;
    struct tm local;
    time_t now = (time_t)now_epoch;
    time_t due;

    if (!due_epoch)
        return LE_TIMER_ERR_RANGE;
    if (now_epoch < LE_TIMER_CLOCK_VALID_EPOCH)
        return LE_TIMER_ERR_CLOCK;
    if (hour < 0 || hour > 23 || minute < 0 || minute > 59)
        return LE_TIMER_ERR_RANGE;
    zoned = localtime(&now);
    if (!zoned)
        return LE_TIMER_ERR_CLOCK;
    local = *zoned;
    local.tm_hour = hour;
    local.tm_min = minute;
    local.tm_sec = 0;
    local.tm_isdst = -1;
    due = mktime(&local);
    if (due == (time_t)-1)
        return LE_TIMER_ERR_RANGE;
    if ((long long)due <= now_epoch) {
        /* Tomorrow at the same wall-clock time, so a DST change does not
           shift the alarm by an hour or more. */
        local.tm_mday += 1;
        local.tm_isdst = -1;
        due = mktime(&local);
        if (due == (time_t)-1)
            return LE_TIMER_ERR_RANGE;
    }
    *due_epoch = (long long)due;
    return LE_TIMER_OK;
}

int le_timer_restore_countdown(struct le_timer_set *set, long long due_epoch,
                               const char *label, long long now_epoch,
                               long long now_monotonic_ms, unsigned int *id)
{
    return restore_timer(set, LE_TIMER_COUNTDOWN, 0, due_epoch, label,
                         now_epoch, now_monotonic_ms, id, 0, -1, 0, 0);
}

int le_timer_restore_alarm(struct le_timer_set *set, long long due_epoch,
                           const char *label, long long now_epoch,
                           long long now_monotonic_ms, unsigned int *id)
{
    return restore_timer(set, LE_TIMER_ALARM, 0, due_epoch, label, now_epoch,
                         now_monotonic_ms, id, 0, -1, 0, 0);
}

int le_timer_restore_repeat_alarm(struct le_timer_set *set,
                                  unsigned int restore_id, long long due_epoch,
                                  int hour, int minute, unsigned int days,
                                  const char *label, long long now_epoch,
                                  long long now_monotonic_ms,
                                  unsigned int *id)
{
    return restore_timer(set, LE_TIMER_ALARM, restore_id, due_epoch, label,
                         now_epoch, now_monotonic_ms, id, days, hour, minute,
                         0);
}

int le_timer_restore_reminder(struct le_timer_set *set,
                              unsigned int restore_id, long long due_epoch,
                              int hour, int minute, unsigned int days,
                              const char *label, long long now_epoch,
                              long long now_monotonic_ms,
                              unsigned int *id)
{
    return restore_timer(set, LE_TIMER_ALARM, restore_id, due_epoch, label,
                         now_epoch, now_monotonic_ms, id, days, hour, minute,
                         1);
}

int le_timer_restore_countdown_with_id(struct le_timer_set *set,
                                       unsigned int restore_id,
                                       long long due_epoch, const char *label,
                                       long long now_epoch,
                                       long long now_monotonic_ms,
                                       unsigned int *id)
{
    return restore_timer(set, LE_TIMER_COUNTDOWN, restore_id, due_epoch, label,
                         now_epoch, now_monotonic_ms, id, 0, -1, 0, 0);
}

int le_timer_restore_alarm_with_id(struct le_timer_set *set,
                                   unsigned int restore_id, long long due_epoch,
                                   const char *label, long long now_epoch,
                                   long long now_monotonic_ms,
                                   unsigned int *id)
{
    return restore_timer(set, LE_TIMER_ALARM, restore_id, due_epoch, label,
                         now_epoch, now_monotonic_ms, id, 0, -1, 0, 0);
}

struct le_timer *le_timer_find(struct le_timer_set *set, unsigned int id)
{
    size_t i;

    if (!set || !id)
        return NULL;
    for (i = 0; i < LE_TIMER_MAX; ++i)
        if (set->timers[i].state != LE_TIMER_STATE_FREE &&
            set->timers[i].id == id)
            return &set->timers[i];
    return NULL;
}

int le_timer_cancel(struct le_timer_set *set, unsigned int id)
{
    struct le_timer *timer = le_timer_find(set, id);

    if (!timer || timer->state != LE_TIMER_STATE_PENDING)
        return LE_TIMER_ERR_NOT_FOUND;
    memset(timer, 0, sizeof(*timer));
    return LE_TIMER_OK;
}

int le_timer_cancel_at(struct le_timer_set *set, unsigned int id,
                       long long now_monotonic_ms, long long now_epoch)
{
    le_timer_step(set, now_monotonic_ms, now_epoch, NULL, 0);
    return le_timer_cancel(set, id);
}

/*
 * End a ring. A repeating alarm is put back to pending at its next occurrence
 * after now_epoch; anything else is cleared. Without a credible clock there is
 * no next occurrence to compute, so the entry is cleared rather than left
 * ringing forever.
 */
static void retire(struct le_timer *timer, long long now_epoch)
{
    long long next;

    if (timer->kind == LE_TIMER_ALARM && timer->repeat_days &&
        now_epoch >= LE_TIMER_CLOCK_VALID_EPOCH &&
        le_timer_next_repeat_epoch(now_epoch, timer->hour, timer->minute,
                                   timer->repeat_days, &next) == LE_TIMER_OK) {
        timer->state = LE_TIMER_STATE_PENDING;
        timer->due_epoch = next;
        timer->ring_started_ms = 0;
        timer->snoozed = 0;
        return;
    }
    memset(timer, 0, sizeof(*timer));
}

int le_timer_dismiss_at(struct le_timer_set *set, unsigned int id,
                        long long now_epoch)
{
    struct le_timer *timer = le_timer_find(set, id);

    if (!timer || timer->state != LE_TIMER_STATE_RINGING)
        return 0;
    retire(timer, now_epoch);
    return 1;
}

int le_timer_dismiss_all_at(struct le_timer_set *set, long long now_epoch)
{
    size_t i;
    int stopped = 0;

    if (!set)
        return 0;
    for (i = 0; i < LE_TIMER_MAX; ++i) {
        if (set->timers[i].state != LE_TIMER_STATE_RINGING)
            continue;
        retire(&set->timers[i], now_epoch);
        ++stopped;
    }
    return stopped;
}

int le_timer_dismiss(struct le_timer_set *set, unsigned int id)
{
    return le_timer_dismiss_at(set, id, 0);
}

int le_timer_dismiss_all(struct le_timer_set *set)
{
    return le_timer_dismiss_all_at(set, 0);
}

int le_timer_rezone(struct le_timer_set *set, long long now_epoch)
{
    size_t i;
    int changed = 0;

    if (!set || now_epoch < LE_TIMER_CLOCK_VALID_EPOCH)
        return 0;
    for (i = 0; i < LE_TIMER_MAX; ++i) {
        struct le_timer *timer = &set->timers[i];
        long long due;
        int result;

        if (timer->state != LE_TIMER_STATE_PENDING ||
            timer->kind != LE_TIMER_ALARM || timer->snoozed)
            continue;
        if (timer->repeat_days)
            result = le_timer_next_repeat_epoch(now_epoch, timer->hour,
                                                timer->minute,
                                                timer->repeat_days, &due);
        else if (timer->reminder || timer->local_time)
            result = le_timer_next_alarm_epoch(now_epoch, timer->hour,
                                               timer->minute, &due);
        else
            continue;
        if (result != LE_TIMER_OK || due == timer->due_epoch)
            continue;
        timer->due_epoch = due;
        ++changed;
    }
    return changed;
}

int le_timer_snooze_ringing(struct le_timer_set *set, long long now_epoch)
{
    return le_timer_snooze_ringing_for(set, now_epoch, LE_TIMER_SNOOZE_SECONDS);
}

int le_timer_tag_valid(const char *tag)
{
    size_t i, n;

    if (!tag)
        return 0;
    n = strlen(tag);
    if (n >= LE_TIMER_TAG_MAX)
        return 0;
    for (i = 0; i < n; ++i) {
        char c = tag[i];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
              (c >= '0' && c <= '9') || c == '-' || c == '_'))
            return 0;
    }
    return 1;
}

int le_timer_set_extras(struct le_timer_set *set, unsigned int id, int sound,
                        int ring_seconds, const char *tag)
{
    struct le_timer *timer = le_timer_find(set, id);

    if (!timer)
        return LE_TIMER_ERR_NOT_FOUND;
    if (timer->kind != LE_TIMER_ALARM || timer->reminder ||
        sound < LE_ALARM_SOUND_AUTO || sound > LE_ALARM_SOUND_MUSIC ||
        (ring_seconds && (ring_seconds < 60 || ring_seconds > 1800)) ||
        !le_timer_tag_valid(tag ? tag : ""))
        return LE_TIMER_ERR_RANGE;
    timer->sound = sound;
    timer->ring_seconds = ring_seconds;
    snprintf(timer->tag, sizeof(timer->tag), "%s", tag ? tag : "");
    return LE_TIMER_OK;
}

static long long ring_ms(const struct le_timer *timer)
{
    return (timer->ring_seconds > 0 ? timer->ring_seconds
                                    : LE_TIMER_RING_SECONDS) * 1000LL;
}

int le_timer_snooze_ringing_for(struct le_timer_set *set, long long now_epoch,
                                int seconds)
{
    size_t i;
    int snoozed = 0;

    if (!set || now_epoch < LE_TIMER_CLOCK_VALID_EPOCH)
        return 0;
    for (i = 0; i < LE_TIMER_MAX; ++i) {
        struct le_timer *timer = &set->timers[i];

        if (timer->state != LE_TIMER_STATE_RINGING ||
            timer->kind != LE_TIMER_ALARM)
            continue;
        timer->state = LE_TIMER_STATE_PENDING;
        timer->due_epoch = now_epoch + (seconds >= 60 && seconds <= 3600
                                            ? seconds : LE_TIMER_SNOOZE_SECONDS);
        timer->ring_started_ms = 0;
        timer->snoozed = 1;
        ++snoozed;
    }
    return snoozed;
}

static int countdown_due(const struct le_timer *timer, long long now_ms)
{
    return now_ms >= timer->due_monotonic_ms;
}

static int alarm_due(const struct le_timer *timer, long long now_epoch)
{
    return now_epoch >= timer->due_epoch;
}

/*
 * A timer this late was not "just missed" -- the device was down, asleep, or
 * had no clock. Firing it now would ring at the wrong time of day for a
 * request made about a different one.
 */
static int too_late(const struct le_timer *timer, long long now_ms,
                    long long now_epoch)
{
    long long late;

    if (timer->kind == LE_TIMER_COUNTDOWN)
        late = (now_ms - timer->due_monotonic_ms) / 1000LL;
    else
        late = now_epoch - timer->due_epoch;
    return late > LE_TIMER_MISS_GRACE_SECONDS;
}

int le_timer_step(struct le_timer_set *set, long long now_monotonic_ms,
                  long long now_epoch, unsigned int *fired, size_t fired_max)
{
    size_t i;
    int count = 0;
    int clock_valid = now_epoch >= LE_TIMER_CLOCK_VALID_EPOCH;

    if (!set)
        return 0;

    for (i = 0; i < LE_TIMER_MAX; ++i) {
        struct le_timer *timer = &set->timers[i];

        if (timer->state == LE_TIMER_STATE_RINGING) {
            if (now_monotonic_ms - timer->ring_started_ms >= ring_ms(timer))
                retire(timer, now_epoch);
            continue;
        }
        if (timer->state != LE_TIMER_STATE_PENDING)
            continue;

        /* An alarm is a wall-clock instant, so it cannot be judged against a
           clock that has not been set. Leaving it pending is right: it will
           be judged correctly once NTP lands. */
        if (timer->kind == LE_TIMER_ALARM && !clock_valid)
            continue;

        if (timer->kind == LE_TIMER_COUNTDOWN) {
            if (!countdown_due(timer, now_monotonic_ms))
                continue;
        } else if (!alarm_due(timer, now_epoch)) {
            continue;
        }

        if (too_late(timer, now_monotonic_ms, now_epoch)) {
            retire(timer, now_epoch);
            ++set->missed;
            continue;
        }

        timer->state = LE_TIMER_STATE_RINGING;
        timer->ring_started_ms = now_monotonic_ms;
        if (fired && (size_t)count < fired_max)
            fired[count] = timer->id;
        ++count;
    }
    return count;
}

int le_timer_ringing_count(const struct le_timer_set *set)
{
    size_t i;
    int count = 0;

    if (!set)
        return 0;
    for (i = 0; i < LE_TIMER_MAX; ++i)
        if (set->timers[i].state == LE_TIMER_STATE_RINGING)
            ++count;
    return count;
}

int le_timer_active_count(const struct le_timer_set *set)
{
    size_t i;
    int count = 0;

    if (!set)
        return 0;
    for (i = 0; i < LE_TIMER_MAX; ++i)
        if (set->timers[i].state != LE_TIMER_STATE_FREE)
            ++count;
    return count;
}

long long le_timer_poll_timeout_ms(const struct le_timer_set *set,
                                   long long now_monotonic_ms,
                                   long long now_epoch, long long cap_ms)
{
    size_t i;
    long long timeout = cap_ms;
    int clock_valid = now_epoch >= LE_TIMER_CLOCK_VALID_EPOCH;

    if (!set)
        return cap_ms;

    for (i = 0; i < LE_TIMER_MAX; ++i) {
        const struct le_timer *timer = &set->timers[i];
        long long remaining;

        if (timer->state == LE_TIMER_STATE_RINGING) {
            remaining = timer->ring_started_ms + ring_ms(timer) -
                        now_monotonic_ms;
        } else if (timer->state != LE_TIMER_STATE_PENDING) {
            continue;
        } else if (timer->kind == LE_TIMER_COUNTDOWN) {
            remaining = timer->due_monotonic_ms - now_monotonic_ms;
        } else if (clock_valid) {
            remaining = (timer->due_epoch - now_epoch) * 1000LL;
        } else {
            /* The alarm cannot be judged yet, but the clock may be set at any
               moment, so do not sleep past a plausible sync. */
            continue;
        }

        if (remaining < 0)
            remaining = 0;
        if (remaining < timeout)
            timeout = remaining;
    }
    return timeout;
}

int le_timer_sunrise_minutes_valid(long long minutes)
{
    return minutes == 0 ||
           (minutes >= LE_TIMER_SUNRISE_MIN_MINUTES &&
            minutes <= LE_TIMER_SUNRISE_MAX_MINUTES);
}

/* Lead time in seconds for one alarm, or -1 when sunrise is off. */
static long long sunrise_lead_seconds(int lead_minutes)
{
    if (lead_minutes <= 0)
        return -1;
    return (long long)lead_minutes * 60LL;
}

int le_timer_sunrise_due(const struct le_timer_set *set, long long now_epoch,
                         int lead_minutes, unsigned int *id,
                         long long *due_epoch)
{
    long long lead = sunrise_lead_seconds(lead_minutes);
    size_t i;
    const struct le_timer *best = NULL;

    if (!set || lead < 0 || now_epoch < LE_TIMER_CLOCK_VALID_EPOCH)
        return 0;
    for (i = 0; i < LE_TIMER_MAX; ++i) {
        const struct le_timer *timer = &set->timers[i];

        if (timer->state != LE_TIMER_STATE_PENDING ||
            timer->kind != LE_TIMER_ALARM)
            continue;
        if (now_epoch < timer->due_epoch - lead ||
            now_epoch >= timer->due_epoch)
            continue;
        if (!best || timer->due_epoch < best->due_epoch)
            best = timer;
    }
    if (!best)
        return 0;
    if (id)
        *id = best->id;
    if (due_epoch)
        *due_epoch = best->due_epoch;
    return 1;
}

long long le_timer_sunrise_timeout_ms(const struct le_timer_set *set,
                                      long long now_epoch, int lead_minutes,
                                      long long cap_ms)
{
    long long lead = sunrise_lead_seconds(lead_minutes);
    long long timeout = cap_ms;
    size_t i;

    if (!set || lead < 0 || now_epoch < LE_TIMER_CLOCK_VALID_EPOCH)
        return cap_ms;
    for (i = 0; i < LE_TIMER_MAX; ++i) {
        const struct le_timer *timer = &set->timers[i];
        long long remaining;

        if (timer->state != LE_TIMER_STATE_PENDING ||
            timer->kind != LE_TIMER_ALARM)
            continue;
        remaining = (timer->due_epoch - lead - now_epoch) * 1000LL;
        if (remaining <= 0)
            continue;
        if (remaining < timeout)
            timeout = remaining;
    }
    return timeout;
}
