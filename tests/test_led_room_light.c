#define _DEFAULT_SOURCE
#define _POSIX_C_SOURCE 200809L

/*
 * Auto brightness from the room light: off by default, the lux curve, the
 * ring's own light holding the level, Do not disturb taking precedence, the
 * set_auto_brightness command persisting, and the scale reaching the output.
 */
#define LED_STATE_DIR "/tmp/libreecho-led-room-light-test"
#define STATE_PATH LED_STATE_DIR "/led-state.json"
#define main ledd_program_main
#include "../src/adapter/ledd.c"
#undef main

#include <stdio.h>

static void require_condition(int condition, const char *message)
{
    if (!condition) {
        fprintf(stderr, "LED room light regression: %s\n", message);
        _exit(1);
    }
}

static char sensor_path[96];

static void write_lux(int lux)
{
    FILE *f = fopen(sensor_path, "w");

    require_condition(f && fprintf(f, "%d\n", lux) > 0 && fclose(f) == 0,
                      "cannot write the fake sensor");
}

static void reset(struct daemon_context *ctx)
{
    memset(ctx, 0, sizeof(*ctx));
    default_state(&ctx->state);
    ctx->hw.kind = HW_STUB;
    le_dnd_defaults(&ctx->dnd);
    snprintf(ctx->room_light_path, sizeof(ctx->room_light_path), "%s",
             sensor_path);
}

static int close_to(double a, double b)
{
    return a - b < 0.001 && b - a < 0.001;
}

int main(void)
{
    struct daemon_context ctx;
    struct led_state loaded;
    struct led_rgb white[RING_PIXELS];
    unsigned int full;
    size_t i;

    (void)mkdir(LED_STATE_DIR, 0700);
    snprintf(sensor_path, sizeof(sensor_path), "%s/als_lux", LED_STATE_DIR);
    for (i = 0; i < RING_PIXELS; i++)
        white[i] = (struct led_rgb){255, 255, 255};

    /* 1. Off by default: the factor is 1 whatever the room. */
    reset(&ctx);
    require_condition(!ctx.state.auto_brightness, "auto brightness must default off");
    write_lux(0);
    room_light_tick(&ctx, 1.0);
    require_condition(close_to(room_light_factor(&ctx), 1.0),
                      "off must leave the brightness alone");
    require_condition(room_light_timeout(&ctx, 1.0) < 0, "off must not wake the loop");

    /* 2. The curve: floor in the dark, full when bright, monotonic between. */
    require_condition(close_to(room_light_target(0), ROOM_LIGHT_FLOOR), "dark is the floor");
    require_condition(close_to(room_light_target(3), ROOM_LIGHT_FLOOR), "3 lux is the floor");
    require_condition(close_to(room_light_target(250), 1.0), "250 lux is full");
    require_condition(close_to(room_light_target(5000), 1.0), "daylight is full");
    {
        double last = 0.0;
        int lux;

        for (lux = 0; lux <= 300; lux++) {
            double t = room_light_target(lux);
            require_condition(t + 1e-9 >= last, "curve must not fall as the room brightens");
            last = t;
        }
    }

    /* 3. On: the first read applies at once, later reads ease towards it. */
    reset(&ctx);
    ctx.state.auto_brightness = 1;
    write_lux(0);
    room_light_tick(&ctx, 1.0);
    require_condition(close_to(room_light_factor(&ctx), ROOM_LIGHT_FLOOR),
                      "first read in the dark must apply the floor");
    require_condition(ctx.room_light_lux == 0, "status lux not kept");
    write_lux(1000);
    room_light_tick(&ctx, 2.0); /* before the next read: holds */
    require_condition(close_to(room_light_factor(&ctx), ROOM_LIGHT_FLOOR),
                      "read again before ROOM_LIGHT_READ_MS");
    room_light_tick(&ctx, 1.0 + ROOM_LIGHT_READ_MS / 1000.0);
    require_condition(room_light_factor(&ctx) > ROOM_LIGHT_FLOOR &&
                      room_light_factor(&ctx) < 1.0,
                      "a brighter room must ease up, not jump");
    for (i = 0; i < 20; i++)
        room_light_tick(&ctx, 2.0 + (double)(i + 1) * ROOM_LIGHT_READ_MS / 1000.0);
    require_condition(close_to(room_light_factor(&ctx), 1.0),
                      "a bright room must reach full brightness");

    /* 4. The scale reaches the output stage. */
    reset(&ctx);
    output_commit_level(&ctx, white, 80.0);
    full = ctx.rendered_pixels[0].r;
    reset(&ctx);
    ctx.state.auto_brightness = 1;
    write_lux(0);
    room_light_tick(&ctx, 1.0);
    output_commit_level(&ctx, white, 80.0);
    require_condition(ctx.rendered_pixels[0].r > 0U &&
                      ctx.rendered_pixels[0].r < full,
                      "a dark room must dim the ring but keep it lit");

    /* 5. A bright ring lights the sensor: the level holds instead. */
    reset(&ctx);
    ctx.state.auto_brightness = 1;
    write_lux(0);
    room_light_tick(&ctx, 1.0);
    for (i = 0; i < RING_PIXELS; i++)
        ctx.rendered_pixels[i] = (struct pixel){255, 255, 255};
    write_lux(1000);
    room_light_tick(&ctx, 1.0 + ROOM_LIGHT_READ_MS / 1000.0);
    require_condition(close_to(room_light_factor(&ctx), ROOM_LIGHT_FLOOR),
                      "the ring's own light must not brighten it");

    /* 6. Do not disturb's quiet brightness wins: no extra dimming. */
    ctx.dnd_active = 1;
    require_condition(close_to(room_light_factor(&ctx), 1.0),
                      "room light must not dim the ring further in Do not disturb");

    /* 7. No sensor: full brightness, no error. */
    reset(&ctx);
    ctx.state.auto_brightness = 1;
    snprintf(ctx.room_light_path, sizeof(ctx.room_light_path), "%s/missing",
             LED_STATE_DIR);
    room_light_tick(&ctx, 1.0);
    require_condition(close_to(room_light_factor(&ctx), 1.0) && ctx.room_light_lux < 0,
                      "without a sensor the ring keeps its brightness");

    /* 8. The command persists and status reports it. */
    reset(&ctx);
    write_lux(0);
    {
        char response[8192];
        int sv[2];
        ssize_t n;

        require_condition(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0, "socketpair");
        (void)handle_request(&ctx, sv[0],
                             "{\"v\":1,\"id\":3,\"cmd\":\"set_auto_brightness\",\"args\":{\"enabled\":true}}");
        n = read(sv[1], response, sizeof(response) - 1);
        require_condition(n > 0, "no response");
        response[n] = 0;
        require_condition(strstr(response, "\"auto_brightness\":true") != NULL &&
                          ctx.state.auto_brightness,
                          "set_auto_brightness did not turn it on");
        require_condition(close_to(room_light_factor(&ctx), ROOM_LIGHT_FLOOR),
                          "turning it on must read the room at once");
        (void)handle_request(&ctx, sv[0],
                             "{\"v\":1,\"id\":4,\"cmd\":\"set_auto_brightness\",\"args\":{\"enabled\":1}}");
        n = read(sv[1], response, sizeof(response) - 1);
        response[n > 0 ? n : 0] = 0;
        require_condition(strstr(response, "enabled must be boolean") != NULL,
                          "a non-boolean must be refused");
        (void)handle_request(&ctx, sv[0], "{\"v\":1,\"id\":5,\"cmd\":\"status\"}");
        n = read(sv[1], response, sizeof(response) - 1);
        response[n > 0 ? n : 0] = 0;
        require_condition(strstr(response, "\"auto_brightness\":true") != NULL &&
                          strstr(response, "\"room_light\":{\"lux\":0,\"scale_percent\":25}") != NULL,
                          "status does not report the room light");
        close(sv[0]);
        close(sv[1]);
    }
    default_state(&loaded);
    load_state(&loaded);
    require_condition(loaded.auto_brightness, "auto brightness was not persisted");

    unlink(sensor_path);
    unlink(STATE_PATH);
    rmdir(LED_STATE_DIR);
    puts("LED room light auto brightness: ok");
    return 0;
}
