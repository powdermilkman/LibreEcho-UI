/*
 * Wake-up alarm extras for timerd (included from timerd.c).
 *
 *  - Settings the owner (or Home Assistant's household settings) chooses:
 *    alarm volume, the volume ramp and the snooze length. Kept in their own
 *    small file, like the sunrise lead, so the schedule record format does
 *    not change.
 *  - Per-alarm sound (auto, beep or music), ring length and an opaque tag
 *    Home Assistant uses to find its own copy of the alarm, in a sidecar file
 *    keyed by alarm id. A daemon that does not know the sidecar still rings
 *    every alarm; it only loses the extras.
 *  - The volume ramp: while an alarm rings, the master volume climbs from a
 *    quarter of the alarm volume to the alarm volume, and goes back to where
 *    it was when the alarm stops or is snoozed. Someone changing the volume
 *    during the ring wins: the ramp stops and nothing is restored.
 *  - Music alarms: the Echo stays silent for MUSIC_WAIT_MS while Home Assistant
 *    starts Music Assistant here ("alarm_music" playing true), and rings its
 *    own sound when that never comes, or when the music has played for
 *    MUSIC_ESCALATE_MS without anyone stopping or snoozing the alarm. An alarm
 *    never stays silent because the network or Home Assistant is down.
 *  - A status file (/run/libreecho/alarms.json) with the alarm list, the next
 *    alarm and the last few alarm events (ringing, snoozed, stopped, missed),
 *    which esphomed publishes to Home Assistant without spending a job slot.
 *  - Stopping an alarm ends a running Do not disturb schedule early, so the
 *    morning is not quiet by accident. A manual Do not disturb is left alone.
 */

#define ALARM_SETTINGS_PATH "/data/libreecho/config/timers-alarm"
#define ALARM_STATUS_PATH "/run/libreecho/alarms.json"
#define ALARM_VOLUME_DEFAULT 50
#define ALARM_RAMP_DEFAULT 60
#define ALARM_SNOOZE_DEFAULT 9
#define ALARM_RAMP_MAX 300
#define ALARM_SNOOZE_MAX 30
#define ALARM_RAMP_STEP_MS 1000LL
#define MUSIC_WAIT_MS 10000LL
#define MUSIC_ESCALATE_MS 180000LL
#define MUSIC_RING_SECONDS 600
#define ALARM_EVENTS_MAX 8
#define ALARM_STATUS_MAX 4096

static const char *const alarm_sound_names[] = { "auto", "beep", "music" };

static int alarm_sound_from_name(const char *name)
{
    int i;

    for (i = 0; i < 3; ++i)
        if (!strcmp(name, alarm_sound_names[i]))
            return i;
    return -1;
}

static int is_alarm(const struct le_timer *t)
{
    return t->kind == LE_TIMER_ALARM && !t->reminder;
}

/* ------------------------------- settings ------------------------------- */

static int alarm_settings_valid(int volume, int ramp, int snooze)
{
    return volume >= 0 && volume <= 100 && ramp >= 0 && ramp <= ALARM_RAMP_MAX &&
           snooze >= 1 && snooze <= ALARM_SNOOZE_MAX;
}

static void alarm_settings_load(struct context *ctx)
{
    FILE *file;
    char line[64];
    int volume = ALARM_VOLUME_DEFAULT, ramp = ALARM_RAMP_DEFAULT,
        snooze = ALARM_SNOOZE_DEFAULT;

    ctx->alarm_volume = volume;
    ctx->alarm_ramp = ramp;
    ctx->alarm_snooze = snooze;
    file = fopen(ctx->alarm_settings_path, "r");
    if (!file)
        return;
    while (fgets(line, sizeof(line), file)) {
        int v;

        if (sscanf(line, "volume=%d", &v) == 1)
            volume = v;
        else if (sscanf(line, "ramp_seconds=%d", &v) == 1)
            ramp = v;
        else if (sscanf(line, "snooze_minutes=%d", &v) == 1)
            snooze = v;
    }
    fclose(file);
    if (!alarm_settings_valid(volume, ramp, snooze)) {
        le_log_warn("timerd: ignoring invalid alarm settings");
        return;
    }
    ctx->alarm_volume = volume;
    ctx->alarm_ramp = ramp;
    ctx->alarm_snooze = snooze;
}

static int alarm_settings_save(const struct context *ctx, int volume, int ramp,
                               int snooze)
{
    char temp[256];
    FILE *file;

    if (snprintf(temp, sizeof(temp), "%s.tmp", ctx->alarm_settings_path) >=
        (int)sizeof(temp))
        return -1;
    file = fopen(temp, "w");
    if (!file)
        return -1;
    if (fprintf(file, "volume=%d\nramp_seconds=%d\nsnooze_minutes=%d\n",
                volume, ramp, snooze) < 0 ||
        fflush(file) != 0 || fsync(fileno(file)) != 0) {
        fclose(file);
        unlink(temp);
        return -1;
    }
    if (fclose(file) != 0 || rename(temp, ctx->alarm_settings_path) != 0) {
        unlink(temp);
        return -1;
    }
    return 0;
}

static int alarm_settings_json(const struct context *ctx, char *out, size_t size)
{
    return snprintf(out, size,
                    "{\"lead_minutes\":%d,\"volume\":%d,\"ramp_seconds\":%d,"
                    "\"snooze_minutes\":%d}",
                    ctx->sunrise_minutes, ctx->alarm_volume, ctx->alarm_ramp,
                    ctx->alarm_snooze);
}

/* ------------------------------ alarm extras ----------------------------- */

/* "v1 id sound ring_seconds tag" per alarm with extras; "-" for no tag. */
static void alarm_meta_save(const struct context *ctx)
{
    char path[320], temp[330];
    FILE *file;
    size_t i;

    if (snprintf(path, sizeof(path), "%s-alarms", ctx->state_path) >=
            (int)sizeof(path) ||
        snprintf(temp, sizeof(temp), "%s.tmp", path) >= (int)sizeof(temp))
        return;
    file = fopen(temp, "w");
    if (!file)
        return;
    for (i = 0; i < LE_TIMER_MAX; ++i) {
        const struct le_timer *t = &ctx->timers.timers[i];

        if (t->state == LE_TIMER_STATE_FREE || !is_alarm(t) ||
            (!t->sound && !t->ring_seconds && !t->tag[0]))
            continue;
        fprintf(file, "v1 %u %d %d %s\n", t->id, t->sound, t->ring_seconds,
                t->tag[0] ? t->tag : "-");
    }
    if (fflush(file) != 0 || fsync(fileno(file)) != 0) {
        fclose(file);
        unlink(temp);
        return;
    }
    if (fclose(file) != 0 || rename(temp, path) != 0)
        unlink(temp);
}

static void alarm_meta_load(struct context *ctx)
{
    char path[320], line[128];
    FILE *file;

    if (snprintf(path, sizeof(path), "%s-alarms", ctx->state_path) >=
        (int)sizeof(path))
        return;
    file = fopen(path, "r");
    if (!file)
        return;
    while (fgets(line, sizeof(line), file)) {
        unsigned int id;
        int sound, ring;
        char tag[LE_TIMER_TAG_MAX + 8];

        if (sscanf(line, "v1 %u %d %d %31s", &id, &sound, &ring, tag) != 4)
            continue;
        if (!strcmp(tag, "-"))
            tag[0] = '\0';
        (void)le_timer_set_extras(&ctx->timers, id, sound, ring, tag);
    }
    fclose(file);
}

/* --------------------------------- events -------------------------------- */

static void alarm_event(struct context *ctx, const char *type,
                        const struct le_timer *t)
{
    struct alarm_event_slot *e = &ctx->alarm_events[ctx->alarm_event_seq % ALARM_EVENTS_MAX];

    e->seq = ++ctx->alarm_event_seq;
    e->type = type;
    e->id = t->id;
    snprintf(e->tag, sizeof(e->tag), "%s", t->tag);
    le_log_info("timerd: alarm %u %s", t->id, type);
}

/* Ids of the alarms ringing now, for telling what a command or a step did. */
static int alarm_ringing_ids(const struct context *ctx, unsigned int *ids,
                             struct le_timer *copies)
{
    size_t i;
    int n = 0;

    for (i = 0; i < LE_TIMER_MAX; ++i) {
        const struct le_timer *t = &ctx->timers.timers[i];

        if (t->state == LE_TIMER_STATE_RINGING && is_alarm(t)) {
            ids[n] = t->id;
            copies[n] = *t;
            ++n;
        }
    }
    return n;
}

static int alarm_still_ringing(struct context *ctx, unsigned int id)
{
    const struct le_timer *t = le_timer_find(&ctx->timers, id);

    return t && t->state == LE_TIMER_STATE_RINGING;
}

/* A running Do not disturb schedule ends when someone stops an alarm. */
static void alarm_end_dnd_schedule(struct context *ctx)
{
    struct le_dnd d;
    time_t now = time(NULL);
    struct le_adapter *adapter;

    if (le_dnd_load(ctx->dnd_path, &d) < 0 || d.manual >= 0 ||
        !le_dnd_schedule_active(&d, now))
        return;
    le_dnd_set(&d, 0, now);
    if (le_dnd_save(ctx->dnd_path, &d) != 0) {
        le_log_warn("timerd: Do not disturb could not be ended");
        return;
    }
    le_log_info("timerd: alarm stopped; Do not disturb schedule ended early");
    adapter = le_adapter_connect(ctx->led_sock, LED_TIMEOUT_MS);
    if (adapter) {
        le_adapter_set_io_timeout(adapter, LED_TIMEOUT_MS);
        (void)le_adapter_call(adapter, "dnd_changed", "{}", NULL, 0);
        le_adapter_close(adapter);
    }
}

/* After a dismiss or snooze: an event for every alarm that was ringing. */
static void alarm_after_command(struct context *ctx, const char *type,
                                const unsigned int *ids,
                                const struct le_timer *copies, int n)
{
    int k, stopped = 0;

    for (k = 0; k < n; ++k) {
        if (alarm_still_ringing(ctx, ids[k]))
            continue;
        alarm_event(ctx, type, &copies[k]);
        stopped = 1;
    }
    if (stopped && !strcmp(type, "stopped"))
        alarm_end_dnd_schedule(ctx);
}

/* -------------------------------- volume --------------------------------- */

static int audio_volume(const struct context *ctx)
{
    struct le_adapter *adapter;
    char reply[LE_ADAPTER_MSG_MAX];
    int volume = -1;

    adapter = le_adapter_connect(ctx->audio_sock, AUDIO_TIMEOUT_MS);
    if (!adapter)
        return -1;
    le_adapter_set_io_timeout(adapter, AUDIO_TIMEOUT_MS);
    if (le_adapter_call(adapter, "status", "{}", reply, sizeof(reply)) !=
            LE_ADAPTER_OK ||
        json_get_int(reply, "volume", &volume) != 1)
        volume = -1;
    le_adapter_close(adapter);
    return volume >= 0 && volume <= 100 ? volume : -1;
}

static int audio_set_volume_to(const struct context *ctx, int volume)
{
    struct le_adapter *adapter;
    char args[32];
    int result;

    adapter = le_adapter_connect(ctx->audio_sock, AUDIO_TIMEOUT_MS);
    if (!adapter)
        return -1;
    le_adapter_set_io_timeout(adapter, AUDIO_TIMEOUT_MS);
    snprintf(args, sizeof(args), "{\"volume\":%d}", volume);
    result = le_adapter_call(adapter, "set_volume", args, NULL, 0);
    le_adapter_close(adapter);
    return result == LE_ADAPTER_OK ? 0 : -1;
}

/* The ramp's volume at `elapsed_ms`: a quarter of the target (at least 5)
   rising linearly to the target over ramp seconds. */
static int alarm_ramp_volume(int target, int ramp_seconds, long long elapsed_ms)
{
    int start = target / 4 < 5 ? 5 : target / 4;

    if (start > target)
        start = target;
    if (ramp_seconds <= 0 || elapsed_ms >= ramp_seconds * 1000LL)
        return target;
    if (elapsed_ms < 0)
        elapsed_ms = 0;
    return start + (int)((target - start) * elapsed_ms / (ramp_seconds * 1000LL));
}

static int local_alarm_ringing(const struct context *ctx)
{
    size_t i;

    for (i = 0; i < LE_TIMER_MAX; ++i)
        if (ctx->timers.timers[i].state == LE_TIMER_STATE_RINGING &&
            is_alarm(&ctx->timers.timers[i]))
            return 1;
    return 0;
}

static void alarm_ramp_tick(struct context *ctx, long long now_ms)
{
    int ringing = local_alarm_ringing(ctx);
    int current, want;

    if (!ringing) {
        if (ctx->ramp_state == 1 && ctx->ramp_saved >= 0 &&
            ctx->ramp_saved != ctx->ramp_last &&
            audio_volume(ctx) == ctx->ramp_last)
            (void)audio_set_volume_to(ctx, ctx->ramp_saved);
        ctx->ramp_state = 0;
        return;
    }
    if (ctx->ramp_state == 2 || now_ms < ctx->ramp_next_ms)
        return;
    ctx->ramp_next_ms = now_ms + ALARM_RAMP_STEP_MS;
    current = audio_volume(ctx);
    if (current < 0)
        return; /* audiod busy or down: the ring still plays. */
    if (ctx->ramp_state == 0) {
        ctx->ramp_state = 1;
        ctx->ramp_saved = current;
        ctx->ramp_last = -1;
        ctx->ramp_target = ctx->alarm_volume ? ctx->alarm_volume : current;
        ctx->ramp_start_ms = now_ms;
    } else if (ctx->ramp_last >= 0 && current != ctx->ramp_last) {
        /* Someone turned it up or down: their volume stays. */
        le_log_info("timerd: volume changed during the alarm; ramp stopped");
        ctx->ramp_state = 2;
        return;
    }
    want = alarm_ramp_volume(ctx->ramp_target, ctx->alarm_ramp,
                             now_ms - ctx->ramp_start_ms);
    if (want != current && audio_set_volume_to(ctx, want) != 0)
        return;
    ctx->ramp_last = want;
}

/* --------------------------------- music --------------------------------- */

/* Whether the ring should make its own sound now. Only music alarms ringing,
   and the music is coming or playing: stay quiet. */
static int alarm_ring_audible(struct context *ctx, long long now_ms)
{
    size_t i;
    int music = 0;

    if (remote_ringing_count(ctx) > 0)
        return 1;
    for (i = 0; i < LE_TIMER_MAX; ++i) {
        const struct le_timer *t = &ctx->timers.timers[i];

        if (t->state != LE_TIMER_STATE_RINGING)
            continue;
        if (!is_alarm(t) || t->sound != LE_ALARM_SOUND_MUSIC)
            return 1;
        music = 1;
    }
    if (!music) {
        ctx->music_state = MUSIC_NONE;
        return 1;
    }
    switch (ctx->music_state) {
    case MUSIC_NONE:
        ctx->music_state = MUSIC_WAITING;
        ctx->music_since_ms = now_ms;
        return 0;
    case MUSIC_WAITING:
        if (now_ms - ctx->music_since_ms < MUSIC_WAIT_MS)
            return 0;
        le_log_info("timerd: no alarm music after %lld s; ringing instead",
                    MUSIC_WAIT_MS / 1000);
        ctx->music_state = MUSIC_FALLBACK;
        return 1;
    case MUSIC_PLAYING:
        if (now_ms - ctx->music_since_ms < MUSIC_ESCALATE_MS)
            return 0;
        le_log_info("timerd: alarm music not stopped; ringing as well");
        ctx->music_state = MUSIC_FALLBACK;
        return 1;
    default:
        return 1;
    }
}

/* Every ringing alarm asks for the plain beep: the owner's own sound is
   skipped. Anything else ringing keeps today's choice. */
static int alarm_ring_beep_only(const struct context *ctx)
{
    size_t i;
    int any = 0;

    if (remote_ringing_count(ctx) > 0)
        return 0;
    for (i = 0; i < LE_TIMER_MAX; ++i) {
        const struct le_timer *t = &ctx->timers.timers[i];

        if (t->state != LE_TIMER_STATE_RINGING)
            continue;
        if (!is_alarm(t) || t->sound != LE_ALARM_SOUND_BEEP)
            return 0;
        any = 1;
    }
    return any;
}

/* --------------------------------- status -------------------------------- */

static int alarm_status_json(const struct context *ctx, char *out, size_t size)
{
    size_t used = 0, i;
    long long next = 0;
    int first = 1, n;
    unsigned int k;

    for (i = 0; i < LE_TIMER_MAX; ++i) {
        const struct le_timer *t = &ctx->timers.timers[i];

        if (t->state == LE_TIMER_STATE_PENDING && is_alarm(t) &&
            (!next || t->due_epoch < next))
            next = t->due_epoch;
    }
    n = snprintf(out, size, "{\"next\":%lld,\"events\":[", next);
    if (n < 0 || (size_t)n >= size)
        return -1;
    used = (size_t)n;
    for (k = ctx->alarm_event_seq > ALARM_EVENTS_MAX
                 ? ctx->alarm_event_seq - ALARM_EVENTS_MAX + 1 : 1;
         k <= ctx->alarm_event_seq; ++k) {
        const struct alarm_event_slot *e = &ctx->alarm_events[(k - 1) % ALARM_EVENTS_MAX];

        n = snprintf(out + used, size - used,
                     "%s{\"n\":%u,\"type\":\"%s\",\"id\":%u,\"tag\":\"%s\"}",
                     first ? "" : ",", e->seq, e->type, e->id, e->tag);
        if (n < 0 || (size_t)n >= size - used)
            return -1;
        used += (size_t)n;
        first = 0;
    }
    n = snprintf(out + used, size - used, "],\"alarms\":[");
    if (n < 0 || (size_t)n >= size - used)
        return -1;
    used += (size_t)n;
    first = 1;
    for (i = 0; i < LE_TIMER_MAX; ++i) {
        const struct le_timer *t = &ctx->timers.timers[i];
        char label[LE_TIMER_LABEL_MAX * 6];
        int hour = t->hour, minute = t->minute;

        if (t->state == LE_TIMER_STATE_FREE || !is_alarm(t))
            continue;
        if (!t->repeat_days) {
            time_t at = (time_t)t->due_epoch;
            struct tm local;

            if (t->snoozed || !t->local_time) {
                hour = minute = -1;
                if (localtime_r(&at, &local)) {
                    hour = local.tm_hour;
                    minute = local.tm_min;
                }
            }
        }
        json_escape(label, sizeof(label), t->label);
        n = snprintf(out + used, size - used,
                     "%s{\"id\":%u,\"hour\":%d,\"minute\":%d,\"days\":%u,"
                     "\"due\":%lld,\"state\":\"%s\",\"snoozed\":%s,"
                     "\"sound\":\"%s\",\"tag\":\"%s\",\"label\":\"%s\"}",
                     first ? "" : ",", t->id, hour, minute, t->repeat_days,
                     t->due_epoch,
                     t->state == LE_TIMER_STATE_RINGING ? "ringing" : "pending",
                     t->snoozed ? "true" : "false",
                     alarm_sound_names[t->sound >= 0 && t->sound <= 2 ? t->sound : 0],
                     t->tag, label);
        if (n < 0 || (size_t)n >= size - used)
            return -1;
        used += (size_t)n;
        first = 0;
    }
    n = snprintf(out + used, size - used, "]}\n");
    if (n < 0 || (size_t)n >= size - used)
        return -1;
    return 0;
}

/* Written only when it changed, atomically, for esphomed to read. */
static void alarm_status_tick(struct context *ctx)
{
    char body[ALARM_STATUS_MAX], temp[300];
    FILE *file;

    if (!ctx->alarm_status_path || !ctx->alarm_status_path[0])
        return;
    if (alarm_status_json(ctx, body, sizeof(body)) != 0)
        return;
    if (ctx->alarm_status_written && !strcmp(body, ctx->alarm_status_last))
        return;
    if (snprintf(temp, sizeof(temp), "%s.tmp", ctx->alarm_status_path) >=
        (int)sizeof(temp))
        return;
    file = fopen(temp, "w");
    if (!file)
        return;
    if (fputs(body, file) < 0 || fclose(file) != 0 ||
        rename(temp, ctx->alarm_status_path) != 0) {
        unlink(temp);
        return;
    }
    snprintf(ctx->alarm_status_last, sizeof(ctx->alarm_status_last), "%s", body);
    ctx->alarm_status_written = 1;
}
