/*
 * Ambient ring, exercised through the real ledd handler.
 *
 * Home Assistant sets glanceable colours (rain coming, a door unlocked) that
 * live in the resting ring: up to four share it in equal arcs, a glance can
 * breathe or expire, and everything else -- patterns, voice, meters, the
 * sleep light, sunrise and do not disturb -- hides it.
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
        fprintf(stderr, "ambient LED regression: %s\n", message);
        _exit(1);
    }
}

/* Sends one request and returns whether the reply said ok. */
static int fire(struct daemon_context *ctx, const char *args)
{
    char line[512], reply[4096];
    int pair[2];
    ssize_t n;

    snprintf(line, sizeof(line),
             "{\"v\":1,\"id\":1,\"cmd\":\"ambient\",\"args\":%s}", args);
    require_condition(socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0,
                      "socketpair failed");
    (void)handle_request(ctx, pair[1], line);
    n = read(pair[0], reply, sizeof(reply) - 1);
    close(pair[0]);
    close(pair[1]);
    require_condition(n > 0, "no reply");
    reply[n] = '\0';
    return strstr(reply, "\"ok\":true") != NULL;
}

static int status_has(const struct daemon_context *ctx, const char *text)
{
    static char buffer[8192];

    require_condition(status_json(ctx, buffer, sizeof(buffer)) >= 0,
                      "status did not fit");
    return strstr(buffer, text) != NULL;
}

static void reset(struct daemon_context *ctx)
{
    memset(ctx, 0, sizeof(*ctx));
    default_state(&ctx->state);
    ctx->state.current.brightness = 0;
}

static int lit(const struct daemon_context *ctx, unsigned int i,
               int red, int green, int blue)
{
    const struct pixel *p = &ctx->rendered_pixels[i];

    return (red ? p->r > 0 : p->r == 0) && (green ? p->g > 0 : p->g == 0) &&
           (blue ? p->b > 0 : p->b == 0);
}

int main(void)
{
    struct daemon_context ctx;
    unsigned int i;
    double now;

    reset(&ctx);
    require_condition(!ambient_visible(&ctx), "nothing shown by default");
    require_condition(status_has(&ctx, "\"ambient\":[],\"ambient_visible\":false"),
                      "status lists no glances");

    /* One glance fills the ring. */
    require_condition(fire(&ctx, "{\"action\":\"set\",\"id\":\"rain\","
                                 "\"r\":0,\"g\":0,\"b\":255}"),
                      "set rain");
    require_condition(ambient_visible(&ctx), "rain is shown");
    for (i = 0; i < RING_PIXELS; i++)
        require_condition(lit(&ctx, i, 0, 0, 1), "one glance fills the ring");
    require_condition(status_has(&ctx, "{\"id\":\"rain\",\"r\":0,\"g\":0,"
                                       "\"b\":255,\"brightness\":25,"
                                       "\"effect\":\"solid\",\"remaining_ms\":0}"),
                      "status lists rain with the defaults");

    /* A second shares it: half each, starting at the front pixel. */
    require_condition(fire(&ctx, "{\"action\":\"set\",\"id\":\"door\","
                                 "\"r\":255,\"g\":0,\"b\":0,\"brightness\":40}"),
                      "set door");
    for (i = 0; i < RING_PIXELS / 2; i++)
        require_condition(lit(&ctx, (IDLE_INDICATOR_PIXEL_A + i) % RING_PIXELS,
                              0, 0, 1), "first arc is rain");
    for (; i < RING_PIXELS; i++)
        require_condition(lit(&ctx, (IDLE_INDICATOR_PIXEL_A + i) % RING_PIXELS,
                              1, 0, 0), "second arc is the door");

    /* Setting an id again updates it in place. */
    require_condition(fire(&ctx, "{\"action\":\"set\",\"id\":\"rain\","
                                 "\"r\":0,\"g\":255,\"b\":0}"),
                      "update rain");
    require_condition(ambient_count(&ctx) == 2, "update kept two glances");
    require_condition(lit(&ctx, IDLE_INDICATOR_PIXEL_A, 0, 1, 0),
                      "rain changed colour in place");

    /* Four at most; a fifth is refused until one is cleared. */
    require_condition(fire(&ctx, "{\"action\":\"set\",\"id\":\"trash\",\"r\":9,\"g\":9,\"b\":9}") &&
                      fire(&ctx, "{\"action\":\"set\",\"id\":\"mail\",\"r\":9,\"g\":9,\"b\":9}"),
                      "third and fourth");
    require_condition(!fire(&ctx, "{\"action\":\"set\",\"id\":\"fifth\",\"r\":9,\"g\":9,\"b\":9}"),
                      "a fifth is refused");
    require_condition(fire(&ctx, "{\"action\":\"clear\",\"id\":\"mail\"}"), "clear mail");
    require_condition(ambient_count(&ctx) == 3, "mail cleared");
    require_condition(fire(&ctx, "{\"action\":\"clear\",\"id\":\"never-set\"}"),
                      "clearing an unknown id is fine");

    /* Bad requests change nothing. */
    require_condition(!fire(&ctx, "{\"action\":\"set\",\"id\":\"Bad Id\",\"r\":1,\"g\":1,\"b\":1}") &&
                      !fire(&ctx, "{\"action\":\"set\",\"id\":\"sixteen-chars-xx\",\"r\":1,\"g\":1,\"b\":1}") &&
                      !fire(&ctx, "{\"action\":\"set\",\"id\":\"x\",\"r\":256,\"g\":1,\"b\":1}") &&
                      !fire(&ctx, "{\"action\":\"set\",\"id\":\"x\",\"r\":1,\"g\":1}") &&
                      !fire(&ctx, "{\"action\":\"set\",\"id\":\"x\",\"r\":1,\"g\":1,\"b\":1,\"brightness\":0}") &&
                      !fire(&ctx, "{\"action\":\"set\",\"id\":\"x\",\"r\":1,\"g\":1,\"b\":1,\"effect\":\"strobe\"}") &&
                      !fire(&ctx, "{\"action\":\"set\",\"id\":\"x\",\"r\":1,\"g\":1,\"b\":1,\"seconds\":90000}") &&
                      !fire(&ctx, "{\"action\":\"blink\",\"id\":\"x\"}") &&
                      !fire(&ctx, "{}"),
                      "bad requests are refused");
    require_condition(ambient_count(&ctx) == 3, "refusals changed nothing");

    /* Everything above the resting ring hides it. */
    ctx.pattern_active = 1;
    require_condition(!base_layer_visible(&ctx), "a pattern hides the base");
    ctx.pattern_active = 0;
    ctx.dnd_active = 1;
    require_condition(!ambient_visible(&ctx), "do not disturb hides it");
    ctx.dnd_active = 0;
    ctx.sleep_active = 1;
    require_condition(!ambient_visible(&ctx), "the sleep light hides it");
    ctx.sleep_active = 0;
    ctx.sunrise_active = 1;
    require_condition(!ambient_visible(&ctx), "sunrise hides it");
    ctx.sunrise_active = 0;
    /* ...but idle auto-off does not: Home Assistant asked for it. */
    ctx.idle_base_asleep = 1;
    apply_base_state(&ctx, monotonic_seconds());
    require_condition(lit(&ctx, IDLE_INDICATOR_PIXEL_A, 0, 1, 0),
                      "idle auto-off leaves glances lit");
    ctx.idle_base_asleep = 0;

    /* Breathe asks for frames; solid does not. */
    require_condition(!base_pulsing(&ctx), "solid glances need no frames");
    require_condition(fire(&ctx, "{\"action\":\"set\",\"id\":\"trash\",\"r\":9,\"g\":9,\"b\":9,\"effect\":\"breathe\"}"),
                      "breathe");
    require_condition(base_pulsing(&ctx), "a breathing glance needs frames");
    ctx.dnd_active = 1;
    require_condition(!base_pulsing(&ctx), "hidden glances need no frames");
    ctx.dnd_active = 0;

    /* Expiry drops a glance and wakes the loop in time. */
    require_condition(fire(&ctx, "{\"action\":\"set\",\"id\":\"door\",\"r\":255,\"g\":0,\"b\":0,\"seconds\":60}"),
                      "timed door");
    now = monotonic_seconds();
    require_condition(ambient_timeout(&ctx, now) > 59000 &&
                      ambient_timeout(&ctx, now) <= 60000, "timeout to expiry");
    require_condition(!ambient_expire(&ctx, now + 59.0), "not expired yet");
    require_condition(ambient_expire(&ctx, now + 61.0), "expired");
    require_condition(ambient_count(&ctx) == 2, "door dropped");

    /* clear_all empties it and the resting ring returns. */
    require_condition(fire(&ctx, "{\"action\":\"clear_all\"}"), "clear_all");
    require_condition(!ambient_count(&ctx) && !ambient_visible(&ctx),
                      "all cleared");
    require_condition(ambient_timeout(&ctx, now) == -1, "no expiry pending");
    return 0;
}
