#ifndef LE_AUTO_RESTART_H
#define LE_AUTO_RESTART_H

#include <stdint.h>

/*
 * Restart to finish an update: once a firmware update is installed into the
 * other slot and waits for a restart, the Echo restarts by itself at a quiet
 * moment. Pure decision logic for esphomed, which gathers the inputs and
 * submits the reboot request.
 *
 * The restart happens once the Echo has been idle for `idle_minutes` without a
 * break: nothing playing or ringing, no voice turn or intercom call, no sleep
 * timer, no update being written and no timer that a restart could lose. With
 * the "dnd" window it also waits until Do not disturb is on.
 *
 * Each installed update gets one automatic restart: the caller remembers the
 * update it restarted for, so an update that is still pending after that
 * restart (a failed activation) never causes a restart loop. Anything unknown
 * counts as busy, so a missing input delays a restart and never causes one.
 */

#define LE_AUTO_RESTART_IDLE_MIN 5
#define LE_AUTO_RESTART_IDLE_MAX 240
/* Never in the first minutes after boot, while everything is still starting. */
#define LE_AUTO_RESTART_MIN_UPTIME_S 600LL
/* An alarm or reminder due this soon holds a restart back. */
#define LE_AUTO_RESTART_TIMER_GUARD_S 900LL

enum le_auto_restart_window { LE_AUTO_RESTART_IDLE = 0, LE_AUTO_RESTART_DND = 1 };

struct le_auto_restart_config {
    int enabled;
    int window;        /* enum le_auto_restart_window */
    int idle_minutes;
    uint32_t minute_ms;  /* 0 means 60000; tests shorten the minute */
};

struct le_auto_restart_inputs {
    uint64_t now_ms;          /* monotonic */
    long long uptime_s;       /* < 0 when unknown */
    int busy;                 /* playing, ringing, voice turn, intercom, sleep timer, update writing */
    int dnd_active;
    int update_pending;       /* installed, waiting for a restart */
    int already_restarted;    /* this same update already had its automatic restart */
    int timers_known;         /* timerd answered recently */
    int timers_block;         /* a countdown, a Home Assistant timer, or an alarm due soon */
};

struct le_auto_restart {
    uint64_t idle_since;
    int requested;
};

void le_auto_restart_init(struct le_auto_restart *s, uint64_t now_ms);
/* Whether an update waits for its automatic restart (ignores idleness). */
int le_auto_restart_due(const struct le_auto_restart_config *c, const struct le_auto_restart_inputs *in);
/* One step; returns 1 the first time the restart should happen, else 0. */
int le_auto_restart_step(struct le_auto_restart *s, const struct le_auto_restart_config *c,
                         const struct le_auto_restart_inputs *in);
/* Reads the timerd "next" answer: {"count","seconds_remaining","countdowns","remote"}.
   Returns 0 and sets *block, or -1 when the answer lacks a field (older timerd). */
int le_auto_restart_timers_block(const char *next_json, int *block);

#endif
