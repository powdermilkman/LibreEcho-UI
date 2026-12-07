/* Restart to finish an update (src/adapter/auto_restart.c). */
#include "auto_restart.h"

#include <stdio.h>
#include <string.h>

static int failures;
#define CHECK(x) do { if (!(x)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #x); failures++; } } while (0)

#define MIN 60000ULL

static struct le_auto_restart_config cfg(int window)
{
    struct le_auto_restart_config c = {1, window, 30, 0};
    return c;
}

/* An installed update waiting, an hour after boot, nothing going on. */
static struct le_auto_restart_inputs idle_at(uint64_t now)
{
    struct le_auto_restart_inputs in;
    memset(&in, 0, sizeof(in));
    in.now_ms = now;
    in.uptime_s = 3600;
    in.update_pending = 1;
    in.timers_known = 1;
    return in;
}

int main(void)
{
    struct le_auto_restart s;
    struct le_auto_restart_config c = cfg(LE_AUTO_RESTART_IDLE);
    struct le_auto_restart_inputs in;
    int block;

    /* No update waiting: never, however idle. */
    le_auto_restart_init(&s, 0);
    in = idle_at(90 * MIN);
    in.update_pending = 0;
    CHECK(!le_auto_restart_step(&s, &c, &in));

    /* Waiting and idle for the full idle time: one request, then never again. */
    le_auto_restart_init(&s, 0);
    in = idle_at(29 * MIN);
    CHECK(!le_auto_restart_step(&s, &c, &in));
    in = idle_at(30 * MIN);
    CHECK(le_auto_restart_step(&s, &c, &in));
    in = idle_at(40 * MIN);
    CHECK(!le_auto_restart_step(&s, &c, &in));

    /* Busy starts the idle clock again. */
    le_auto_restart_init(&s, 0);
    in = idle_at(20 * MIN);
    in.busy = 1;
    CHECK(!le_auto_restart_step(&s, &c, &in));
    in = idle_at(45 * MIN);
    CHECK(!le_auto_restart_step(&s, &c, &in));
    in = idle_at(50 * MIN);
    CHECK(le_auto_restart_step(&s, &c, &in));

    /* Off, just booted, unknown uptime, already restarted for this update,
       unknown or blocking timers: never. */
    le_auto_restart_init(&s, 0);
    c.enabled = 0;
    in = idle_at(90 * MIN);
    CHECK(!le_auto_restart_step(&s, &c, &in));
    c.enabled = 1;
    in.uptime_s = 300;
    CHECK(!le_auto_restart_step(&s, &c, &in));
    in.uptime_s = -1;
    CHECK(!le_auto_restart_step(&s, &c, &in));
    in = idle_at(90 * MIN);
    in.already_restarted = 1;
    CHECK(!le_auto_restart_step(&s, &c, &in));
    le_auto_restart_init(&s, 0);
    in = idle_at(90 * MIN);
    in.timers_known = 0;
    CHECK(!le_auto_restart_step(&s, &c, &in));
    in.timers_known = 1;
    in.timers_block = 1;
    CHECK(!le_auto_restart_step(&s, &c, &in));

    /* Do not disturb window: idle time counts only inside it. */
    c = cfg(LE_AUTO_RESTART_DND);
    le_auto_restart_init(&s, 0);
    in = idle_at(70 * MIN);
    CHECK(!le_auto_restart_step(&s, &c, &in));
    in.dnd_active = 1;
    in.now_ms = 99 * MIN;
    CHECK(!le_auto_restart_step(&s, &c, &in));
    in.now_ms = 100 * MIN;
    CHECK(le_auto_restart_step(&s, &c, &in));

    /* Out-of-range settings never restart. */
    c = cfg(LE_AUTO_RESTART_IDLE);
    in = idle_at(90 * MIN);
    c.idle_minutes = 1;
    CHECK(!le_auto_restart_due(&c, &in));
    c.idle_minutes = 30;
    c.window = 5;
    CHECK(!le_auto_restart_due(&c, &in));

    /* timerd "next" answers. */
    CHECK(le_auto_restart_timers_block("{\"ok\":true,\"data\":{\"count\":0,\"id\":0,\"seconds_remaining\":0,\"label\":\"\",\"countdowns\":0,\"remote\":0}}", &block) == 0 && !block);
    CHECK(le_auto_restart_timers_block("{\"count\":1,\"id\":3,\"seconds_remaining\":30000,\"label\":\"\",\"countdowns\":0,\"remote\":0}", &block) == 0 && !block);
    CHECK(le_auto_restart_timers_block("{\"count\":1,\"id\":3,\"seconds_remaining\":600,\"label\":\"\",\"countdowns\":0,\"remote\":0}", &block) == 0 && block);
    CHECK(le_auto_restart_timers_block("{\"count\":1,\"id\":3,\"seconds_remaining\":3000,\"label\":\"\",\"countdowns\":1,\"remote\":0}", &block) == 0 && block);
    CHECK(le_auto_restart_timers_block("{\"count\":0,\"id\":0,\"seconds_remaining\":0,\"label\":\"\",\"countdowns\":0,\"remote\":1}", &block) == 0 && block);
    CHECK(le_auto_restart_timers_block("{\"count\":0,\"id\":0,\"seconds_remaining\":0,\"label\":\"\"}", &block) == -1);

    if (failures)
        return 1;
    puts("auto restart: ok");
    return 0;
}
