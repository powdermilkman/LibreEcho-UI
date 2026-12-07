#include "auto_restart.h"
#include "../json.h"

#include <stddef.h>

void le_auto_restart_init(struct le_auto_restart *s, uint64_t now_ms)
{
    s->idle_since = now_ms;
    s->requested = 0;
}

int le_auto_restart_due(const struct le_auto_restart_config *c, const struct le_auto_restart_inputs *in)
{
    return c->enabled && in->update_pending && !in->already_restarted &&
           c->idle_minutes >= LE_AUTO_RESTART_IDLE_MIN && c->idle_minutes <= LE_AUTO_RESTART_IDLE_MAX &&
           (c->window == LE_AUTO_RESTART_IDLE || c->window == LE_AUTO_RESTART_DND) &&
           in->uptime_s >= LE_AUTO_RESTART_MIN_UPTIME_S;
}

int le_auto_restart_step(struct le_auto_restart *s, const struct le_auto_restart_config *c,
                         const struct le_auto_restart_inputs *in)
{
    if (!c->enabled || in->busy || !in->timers_known || in->timers_block ||
        (c->window == LE_AUTO_RESTART_DND && !in->dnd_active)) {
        /* Idle time counts only while nothing holds a restart back, so it
           starts again after music, a reply, a timer, or the end of quiet hours. */
        s->idle_since = in->now_ms;
        return 0;
    }
    if (s->requested || !le_auto_restart_due(c, in))
        return 0;
    if (in->now_ms < s->idle_since ||
        in->now_ms - s->idle_since < (uint64_t)c->idle_minutes * (c->minute_ms ? c->minute_ms : 60000U))
        return 0;
    s->requested = 1;
    return 1;
}

int le_auto_restart_timers_block(const char *next_json, int *block)
{
    long long count, seconds, countdowns, remote;

    if (!next_json || json_get_int64(next_json, "count", &count) < 1 ||
        json_get_int64(next_json, "seconds_remaining", &seconds) < 1 ||
        json_get_int64(next_json, "countdowns", &countdowns) < 1 ||
        json_get_int64(next_json, "remote", &remote) < 1)
        return -1;
    /* A countdown or a Home Assistant timer would not survive a restart
       running; an alarm or reminder would, but not one due in minutes. */
    *block = countdowns > 0 || remote > 0 ||
             (count > 0 && seconds < LE_AUTO_RESTART_TIMER_GUARD_S);
    return 0;
}
