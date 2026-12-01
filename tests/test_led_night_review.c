#define _DEFAULT_SOURCE
#define _POSIX_C_SOURCE 200809L

/*
 * The ring while do not disturb is on (src/dnd.h): the quiet brightness caps
 * real pixel intensity, the resting ring follows the chosen look (dim, off
 * with an optional indicator dot, or a night light), settings are re-read on
 * a bounded cadence, and the first start migrates night mode and the sleep
 * light into dnd.json.
 */
static char dnd_settings_path[256];
static char dnd_flag_path[256];
#define LE_DND_SETTINGS_PATH dnd_settings_path
#define LE_DND_LEGACY_FLAG_PATH dnd_flag_path
#define LED_STATE_DIR "/tmp/libreecho-led-dnd-test"
#define STATE_PATH LED_STATE_DIR "/led-state.json"
#define main ledd_program_main
#include "../src/adapter/ledd.c"
#undef main

#include <stdio.h>

static void require_condition(int condition, const char *message)
{
    if (!condition) {
        fprintf(stderr, "LED do-not-disturb regression: %s\n", message);
        _exit(1);
    }
}

static unsigned int lit_pixels(const struct daemon_context *ctx)
{
    unsigned int lit = 0;
    size_t i;

    for (i = 0; i < RING_PIXELS; i++)
        lit += ctx->rendered_pixels[i].r || ctx->rendered_pixels[i].g ||
               ctx->rendered_pixels[i].b;
    return lit;
}

static void reset(struct daemon_context *ctx)
{
    memset(ctx, 0, sizeof(*ctx));
    default_state(&ctx->state);
    ctx->hw.kind = HW_STUB;
    le_dnd_defaults(&ctx->dnd);
}

int main(void)
{
    struct daemon_context ctx;
    struct pixel pixels[RING_PIXELS];
    struct pixel original[RING_PIXELS];
    struct le_dnd saved;
    size_t i;

    (void)mkdir(LED_STATE_DIR, 0700);
    snprintf(dnd_settings_path, sizeof(dnd_settings_path), "%s/dnd.json", LED_STATE_DIR);
    snprintf(dnd_flag_path, sizeof(dnd_flag_path), "%s/do-not-disturb", LED_STATE_DIR);
    unlink(dnd_settings_path);
    unlink(dnd_flag_path);

    /* 1. The cap bounds actual pixel intensity, even a saturated channel. */
    reset(&ctx);
    ctx.dnd.quiet_brightness = 12;
    ctx.dnd_active = 1;
    for (i = 0; i < RING_PIXELS; i++)
        pixels[i] = (struct pixel){255, 220, 100};
    night_cap_pixels(&ctx, pixels);
    require_condition(pixels[0].r == 31 && pixels[0].g == 27 && pixels[0].b == 12,
                      "do not disturb did not cap actual pixel intensity");
    memcpy(original, pixels, sizeof(original));
    ctx.dnd_active = 0;
    night_cap_pixels(&ctx, pixels);
    require_condition(memcmp(original, pixels, sizeof(original)) == 0,
                      "do not disturb off changed pixel frames");

    /* 2. Ring while quiet: the indicator dot replaces the resting ring. */
    reset(&ctx);
    ctx.state.idle_mode = IDLE_MODE_ALWAYS;
    ctx.state.current = (struct colour){255U, 255U, 255U, 100};
    ctx.dnd_active = 1;
    ctx.dnd.indicator = 1;
    apply_base_state(&ctx, 1.0);
    require_condition(lit_pixels(&ctx) == 1U, "indicator must be one dot");
    require_condition(ctx.rendered_pixels[IDLE_INDICATOR_PIXEL_A].r > 0U &&
                      ctx.rendered_pixels[IDLE_INDICATOR_PIXEL_A].g == 0U,
                      "indicator dot must be the do-not-disturb red");

    /* Off without the dot: dark. */
    ctx.dnd.indicator = 0;
    ctx.dnd.ring = LE_DND_RING_OFF;
    apply_base_state(&ctx, 1.0);
    require_condition(lit_pixels(&ctx) == 0U, "off must leave the resting ring dark");

    /* Dim without the dot: the normal resting ring, capped. */
    ctx.dnd.ring = LE_DND_RING_DIM;
    apply_base_state(&ctx, 1.0);
    require_condition(lit_pixels(&ctx) == RING_PIXELS, "dim must keep the resting ring");
    for (i = 0; i < RING_PIXELS; i++)
        require_condition(ctx.rendered_pixels[i].r <= 31U, "dim ring must be capped");

    /* Night light: a whole-ring warm glow; pulsing animates the base. */
    ctx.dnd.ring = LE_DND_RING_NIGHT_LIGHT;
    ctx.dnd.indicator = 1;
    ctx.dnd.pulse = 0;
    apply_base_state(&ctx, 1.0);
    require_condition(lit_pixels(&ctx) == RING_PIXELS, "night light must light the ring");
    require_condition(!base_pulsing(&ctx), "a steady night light must not animate");
    ctx.dnd.pulse = 1;
    require_condition(base_pulsing(&ctx), "a pulsing night light must animate");
    ctx.dnd_active = 0;
    require_condition(!base_pulsing(&ctx), "night light only while the mode is on");

    /* 3. Settings are re-read on a bounded cadence, and forced by dnd_changed. */
    reset(&ctx);
    le_dnd_defaults(&saved);
    le_dnd_set(&saved, 1, time(NULL));
    saved.ring = LE_DND_RING_OFF;
    require_condition(le_dnd_save(dnd_settings_path, &saved) == 0, "cannot write dnd.json");
    dnd_tick(&ctx, 10.0, 1);
    require_condition(ctx.dnd_active && ctx.dnd.ring == LE_DND_RING_OFF,
                      "forced tick did not load the settings");
    require_condition(ctx.dnd_next_check == 10.0 + DND_POLL_MS / 1000.0,
                      "poll deadline not set from the tick");
    require_condition(dnd_timeout(&ctx, 12.0) <= 3001 && dnd_timeout(&ctx, 12.0) >= 2999,
                      "poll timeout not from the absolute deadline");
    le_dnd_set(&saved, 0, time(NULL));
    require_condition(le_dnd_save(dnd_settings_path, &saved) == 0, "cannot rewrite dnd.json");
    dnd_tick(&ctx, 11.0, 0);
    require_condition(ctx.dnd_active, "settings re-read before the poll deadline");
    {
        char response[256];
        int sv[2];
        ssize_t n;

        require_condition(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0, "socketpair");
        (void)handle_request(&ctx, sv[0], "{\"v\":1,\"id\":7,\"cmd\":\"dnd_changed\"}");
        n = read(sv[1], response, sizeof(response) - 1);
        require_condition(n > 0, "no dnd_changed response");
        response[n] = 0;
        require_condition(strstr(response, "\"active\":false") != NULL && !ctx.dnd_active,
                          "dnd_changed did not apply the new settings at once");
        close(sv[0]);
        close(sv[1]);
    }

    /* 4. Migration: night mode, its brightness and the sleep light move over. */
    unlink(dnd_settings_path);
    {
        struct led_state state;
        FILE *flag = fopen(dnd_flag_path, "w");

        require_condition(flag && fputs("on\n", flag) >= 0 && fclose(flag) == 0,
                          "cannot write the old flag file");
        default_state(&state);
        state.night_enabled = 1;
        state.night_start_minute = 21 * 60 + 30;
        state.night_end_minute = 6 * 60 + 45;
        state.profiles[PROFILE_NIGHT].brightness = 9;
        state.sleep_mode = SLEEP_MODE_PULSE;
        state.sleep_restore_on_boot = 1;
        dnd_migrate(&state);
        require_condition(le_dnd_load(dnd_settings_path, &saved) == 1, "migration wrote no dnd.json");
        require_condition(saved.schedule && saved.start_minute == 21 * 60 + 30 &&
                          saved.end_minute == 6 * 60 + 45,
                          "night window not migrated into the schedule");
        require_condition(saved.quiet_brightness == 9, "night brightness not migrated");
        require_condition(saved.ring == LE_DND_RING_NIGHT_LIGHT && saved.pulse,
                          "sleep light not migrated into the night light");
        require_condition(le_dnd_active(&saved, time(NULL)),
                          "an old switch that was on must stay on after migration");
        require_condition(!state.night_enabled && state.sleep_mode == SLEEP_MODE_OFF &&
                          !state.sleep_restore_on_boot,
                          "old night and sleep settings were not cleared");
        /* A second start leaves an existing dnd.json alone. */
        state.night_enabled = 1;
        state.night_start_minute = 0;
        dnd_migrate(&state);
        require_condition(le_dnd_load(dnd_settings_path, &saved) == 1 &&
                          saved.start_minute == 21 * 60 + 30,
                          "migration ran again over existing settings");
    }

    unlink(dnd_settings_path);
    unlink(dnd_flag_path);
    unlink(STATE_PATH);
    rmdir(LED_STATE_DIR);
    puts("LED do-not-disturb ring, cadence and migration: ok");
    return 0;
}
