/*
 * Timer countdown on the light ring, exercised through the real ledd handler.
 *
 * timerd sends the soonest timer as "timer" {remaining_ms, total_ms, paused}
 * or {ringing:true}, and {active:false} when nothing is left. ledd shows the
 * time left as an amber arc that shrinks clockwise, pulses the whole ring
 * while a timer rings, and keeps the one layer order (see timer_layer()):
 * voice over everything, a ringing timer over the HA light, the meter and
 * music, the countdown over music and the ambient glance but under the HA
 * light and the meter, and do not disturb only dims it.
 */

#define _DEFAULT_SOURCE
#define _POSIX_C_SOURCE 200809L

#define main ledd_program_main
#include "../src/adapter/ledd.c"
#undef main

#include <stdio.h>
#include <sys/socket.h>

static void require_condition(int condition, const char *message)
{
    if (!condition) {
        fprintf(stderr, "timer LED regression: %s\n", message);
        _exit(1);
    }
}

static int fire(struct daemon_context *ctx, const char *args)
{
    int pair[2];
    char line[256], reply[512];
    ssize_t n;

    snprintf(line, sizeof(line), "{\"v\":1,\"id\":1,\"cmd\":\"timer\",\"args\":%s}", args);
    require_condition(socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0, "socketpair failed");
    (void)handle_request(ctx, pair[1], line);
    n = read(pair[0], reply, sizeof(reply) - 1);
    close(pair[0]);
    close(pair[1]);
    reply[n > 0 ? n : 0] = 0;
    return strstr(reply, "\"ok\":true") != NULL;
}

static void reset(struct daemon_context *ctx)
{
    memset(ctx, 0, sizeof(*ctx));
    default_state(&ctx->state);
}

/* Pixels whose red channel is at least half of the brightest one. */
static unsigned int lit_pixels(const struct daemon_context *ctx)
{
    unsigned int peak = 0, lit = 0;
    size_t i;

    for (i = 0; i < RING_PIXELS; i++)
        if (ctx->rendered_pixels[i].r > peak)
            peak = ctx->rendered_pixels[i].r;
    for (i = 0; i < RING_PIXELS && peak; i++)
        lit += ctx->rendered_pixels[i].r * 2U >= peak;
    return lit;
}

static unsigned int peak_red(const struct daemon_context *ctx)
{
    unsigned int peak = 0;
    size_t i;

    for (i = 0; i < RING_PIXELS; i++)
        if (ctx->rendered_fine[i].r > peak)
            peak = ctx->rendered_fine[i].r;
    return peak;
}

int main(void)
{
    struct daemon_context ctx;
    double now;
    unsigned int bright;

    reset(&ctx);
    require_condition(!ctx.timer_active && !timer_layer(&ctx), "timer layer must start off");

    /* Half the time left: half the ring, from the top, amber not blue. */
    require_condition(fire(&ctx, "{\"remaining_ms\":30000,\"total_ms\":60000}"), "countdown refused");
    require_condition(ctx.timer_active && !ctx.timer_ringing && timer_layer(&ctx) == 1,
                      "countdown should take the idle ring");
    require_condition(!base_layer_visible(&ctx), "a countdown hides the idle base");
    now = monotonic_seconds();
    apply_timer(&ctx, now);
    require_condition(lit_pixels(&ctx) == 6, "half the time left should light six pixels");
    require_condition(ctx.rendered_pixels[0].r > 0 && ctx.rendered_pixels[0].r > ctx.rendered_pixels[0].b,
                      "the arc starts at the first pixel and is warm");
    require_condition(ctx.rendered_pixels[11].r < ctx.rendered_pixels[0].r / 4U,
                      "the rest of the ring is only a faint track");

    /* It shrinks with time without timerd saying anything more. */
    apply_timer(&ctx, now + 20.0);
    require_condition(lit_pixels(&ctx) == 2, "ten of sixty seconds left should light two pixels");

    /* Paused: the arc stays where it is. */
    require_condition(fire(&ctx, "{\"remaining_ms\":45000,\"total_ms\":60000,\"paused\":true}"), "paused refused");
    apply_timer(&ctx, now + 100.0);
    require_condition(ctx.timer_paused && lit_pixels(&ctx) == 9, "a paused timer keeps its arc");

    /* Layer order. A countdown outranks music and the ambient glance... */
    ctx.visualizer_active = 1;
    require_condition(timer_layer(&ctx) == 1, "a countdown outranks music");
    ctx.visualizer_active = 0;
    require_condition(!base_layer_visible(&ctx), "a countdown outranks the ambient glance on the base");

    apply_timer(&ctx, now + 100.0);
    bright = peak_red(&ctx);
    /* ...do not disturb with the ring off still shows it, at the quiet level... */
    ctx.dnd_active = 1;
    ctx.dnd.ring = LE_DND_RING_OFF;
    ctx.dnd.quiet_brightness = 12;
    require_condition(timer_layer(&ctx) == 1, "do not disturb must not hide a countdown");
    apply_timer(&ctx, now + 100.0);
    /* Dimmed to a few PWM steps the arc still reads: its nine pixels stay
       brighter than the three of track. */
    /* Arc pixels share a level, give or take one dither step at the
       ring's current. */
    require_condition(ctx.rendered_fine[8].r > ctx.rendered_fine[9].r &&
                      (ctx.rendered_fine[0].r > ctx.rendered_fine[8].r
                           ? ctx.rendered_fine[0].r - ctx.rendered_fine[8].r
                           : ctx.rendered_fine[8].r - ctx.rendered_fine[0].r) <=
                          FINE_UNITS / (ctx.ring_scale + 1U),
                      "a countdown still draws its arc in do not disturb");
    require_condition(peak_red(&ctx) > 0 && peak_red(&ctx) < bright,
                      "do not disturb dims the countdown to the quiet brightness");
    ctx.dnd_active = 0;

    /* ...the volume meter and the HA light hide it... */
    ctx.meter_active = 1;
    require_condition(timer_layer(&ctx) == 0, "the volume meter outranks a countdown");
    ctx.meter_active = 0;
    ctx.pattern_active = 1;
    strcpy(ctx.pattern_owner, "esphome-light");
    require_condition(timer_layer(&ctx) == 0, "the HA light outranks a countdown");

    /* ...but a ringing timer shows over them, though never over a voice turn. */
    require_condition(fire(&ctx, "{\"ringing\":true}"), "ringing refused");
    require_condition(ctx.timer_ringing && timer_layer(&ctx) == 2, "a ringing timer beats the HA light");
    strcpy(ctx.pattern_owner, "esphome");
    require_condition(timer_layer(&ctx) == 0, "voice outranks a ringing timer");
    ctx.pattern_active = 0;
    ctx.visualizer_active = 1;
    require_condition(timer_layer(&ctx) == 2, "a ringing timer beats music");
    ctx.visualizer_active = 0;
    ctx.meter_active = 1;
    require_condition(timer_layer(&ctx) == 2, "a ringing timer beats the volume meter");
    ctx.meter_active = 0;
    apply_timer(&ctx, ctx.timer_ring_started + 0.2);
    require_condition(lit_pixels(&ctx) == RING_PIXELS, "a ringing timer lights the whole ring");

    /* Bad requests change nothing. */
    require_condition(!fire(&ctx, "{\"remaining_ms\":70000,\"total_ms\":60000}"), "remaining over total accepted");
    require_condition(!fire(&ctx, "{\"remaining_ms\":1000,\"total_ms\":0}"), "zero total accepted");
    require_condition(!fire(&ctx, "{\"active\":\"no\"}"), "non-boolean flag accepted");
    require_condition(ctx.timer_ringing, "a refused request must not change the layer");

    /* Done: the layer is released to the idle ring. */
    require_condition(fire(&ctx, "{\"active\":false}"), "clear refused");
    require_condition(!ctx.timer_active && !timer_layer(&ctx) && base_layer_visible(&ctx),
                      "clearing returns the ring to its base");

    puts("timer LED: countdown arc, ringing pulse and layer order: ok");
    return 0;
}
