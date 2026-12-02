/*
 * ledd-level tests for pointing the ring at the talker.
 *
 * The voice owner sends "ring_direction" with the talker's bearing (degrees
 * clockwise from the front, viewed from above).  While that owner's pulse or
 * speech pattern runs, the light leans towards that side: it fades in, glides
 * to a new bearing the short way round, and ends with the owner's pattern.
 * Other owners' patterns are untouched, the setting is on by default and
 * persisted, and with it off the ring renders exactly as before.
 *
 * Compiles the real daemon source, as tests/test_led_speech_pattern.c does.
 */
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#define main ledd_program_main
#define LED_STATE_DIR "/tmp/libreecho-ledd-ring-aim-test"
#define STATE_PATH LED_STATE_DIR "/led-state.json"
#include "../src/adapter/ledd.c"
#undef main

#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

static void require_condition(int condition, const char *message)
{
    if (!condition) {
        fprintf(stderr, "LED ring aim: %s\n", message);
        _exit(1);
    }
}

static char last_response[8192];

static void fire(struct daemon_context *ctx, const char *line)
{
    int pair[2];
    ssize_t n;

    require_condition(socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0,
                      "socketpair failed");
    (void)handle_request(ctx, pair[1], line);
    n = recv(pair[0], last_response, sizeof(last_response) - 1U, MSG_DONTWAIT);
    if (n < 0)
        n = 0;
    last_response[n] = '\0';
    close(pair[0]);
    close(pair[1]);
}

static int response_ok(void) { return strstr(last_response, "\"ok\":true") != NULL; }
static int response_has(const char *needle) { return strstr(last_response, needle) != NULL; }

static void reset(struct daemon_context *ctx)
{
    memset(ctx, 0, sizeof(*ctx));
    default_state(&ctx->state);
    ctx->hw.kind = HW_STUB;
}

static unsigned int px(const struct daemon_context *ctx, size_t i)
{
    i %= RING_PIXELS;
    return ctx->rendered_pixels[i].r + ctx->rendered_pixels[i].g +
           ctx->rendered_pixels[i].b;
}

static int ring_uniform(const struct daemon_context *ctx)
{
    size_t i;

    for (i = 1; i < RING_PIXELS; i++)
        if (px(ctx, i) != px(ctx, 0))
            return 0;
    return 1;
}

static size_t brightest(const struct daemon_context *ctx)
{
    size_t i, best = 0;

    for (i = 1; i < RING_PIXELS; i++)
        if (px(ctx, i) > px(ctx, best))
            best = i;
    return best;
}

/* Pixels between a and b the short way round. */
static unsigned int pixel_gap(size_t a, size_t b)
{
    unsigned int d = (unsigned int)((a + RING_PIXELS - b) % RING_PIXELS);
    return d > RING_PIXELS / 2U ? RING_PIXELS - d : d;
}

#define LISTEN_PULSE \
    "{\"v\":1,\"id\":1,\"cmd\":\"pattern\",\"args\":{\"name\":\"pulse\"," \
    "\"r\":72,\"g\":185,\"b\":255,\"brightness\":100,\"repeats\":0," \
    "\"profile\":\"listening\",\"profile_colour\":true,\"owner\":\"esphome\"}}"
#define SPEECH_START \
    "{\"v\":1,\"id\":1,\"cmd\":\"pattern\",\"args\":{\"name\":\"speech\"," \
    "\"r\":72,\"g\":185,\"b\":255,\"brightness\":100,\"repeats\":0," \
    "\"profile\":\"listening\",\"profile_colour\":true,\"owner\":\"esphome\"}}"
#define OTHER_PULSE \
    "{\"v\":1,\"id\":1,\"cmd\":\"pattern\",\"args\":{\"name\":\"pulse\"," \
    "\"r\":72,\"g\":185,\"b\":255,\"brightness\":100,\"repeats\":0," \
    "\"owner\":\"timer\"}}"
#define ESPHOME_STOP \
    "{\"v\":1,\"id\":1,\"cmd\":\"pattern\",\"args\":{\"name\":\"stop\",\"owner\":\"esphome\"}}"
#define OTHER_STOP \
    "{\"v\":1,\"id\":1,\"cmd\":\"pattern\",\"args\":{\"name\":\"stop\",\"owner\":\"timer\"}}"

static void aim(struct daemon_context *ctx, const char *owner, unsigned int deg)
{
    char line[160];

    snprintf(line, sizeof(line),
             "{\"v\":1,\"id\":1,\"cmd\":\"ring_direction\",\"args\":"
             "{\"deg\":%u,\"owner\":\"%s\"}}", deg, owner);
    fire(ctx, line);
}

/* Render 33 ms frames from *t until `seconds` after the aim was last
   rendered, keeping any speech level loud. */
static void run_for(struct daemon_context *ctx, double *t, double seconds)
{
    double end = *t + seconds;

    while (*t < end) {
        if (ctx->pattern_kind == PATTERN_SPEECH) {
            ctx->speech_target = 1.0;
            ctx->speech_level_at = *t;
        }
        update_pattern(ctx, *t);
        *t += 0.033;
    }
}

/* Render at the pulse's peak so every comparison sees a lit ring. */
static void frame_at_peak(struct daemon_context *ctx, double *t)
{
    double best_t = *t, best = -1.0, probe;

    for (probe = *t; probe < *t + 3.2; probe += 0.033) {
        double w = pattern_pulse_wave(probe - ctx->pattern_started);
        if (w > best) { best = w; best_t = probe; }
    }
    run_for(ctx, t, best_t - *t);
    update_pattern(ctx, best_t);
    *t = best_t;
}

int main(void)
{
    struct daemon_context ctx;
    double t;
    size_t top, i;

    require_condition(mkdir(LED_STATE_DIR, 0700) == 0 || errno == EEXIST,
                      "the ledd state directory must be creatable");
    (void)unlink(STATE_PATH);

    /* ---- 1. On by default and reported; no aim until one is sent. ------- */
    reset(&ctx);
    require_condition(ctx.state.ring_aim == 1, "ring aim must default on");
    fire(&ctx, "{\"v\":1,\"id\":1,\"cmd\":\"status\"}");
    require_condition(response_has("\"ring_aim\":true") && response_has("\"aim_deg\":-1"),
                      "status must report ring_aim and no bearing");

    /* ---- 2. Strict arguments. ------------------------------------------- */
    fire(&ctx, "{\"v\":1,\"id\":1,\"cmd\":\"ring_direction\",\"args\":{\"deg\":90}}");
    require_condition(!response_ok(), "a bearing without an owner must be rejected");
    aim(&ctx, "esphome", 360U);
    require_condition(!response_ok(), "a bearing of 360 must be rejected");
    fire(&ctx, "{\"v\":1,\"id\":1,\"cmd\":\"ring_direction\",\"args\":{\"deg\":-5,\"owner\":\"esphome\"}}");
    require_condition(!response_ok(), "a negative bearing must be rejected");
    fire(&ctx, "{\"v\":1,\"id\":1,\"cmd\":\"ring_direction\",\"args\":{\"owner\":\"esphome\",\"clear\":false}}");
    require_condition(!response_ok(), "clear must be true");
    fire(&ctx, "{\"v\":1,\"id\":1,\"cmd\":\"set_ring_aim\",\"args\":{\"enabled\":1}}");
    require_condition(!response_ok() && ctx.state.ring_aim == 1,
                      "set_ring_aim must take a strict boolean");
    require_condition(!ctx.aim_active, "rejected requests must not aim the ring");

    /* ---- 3. A listening pulse without a bearing stays uniform. ---------- */
    fire(&ctx, LISTEN_PULSE);
    require_condition(response_ok() && ctx.pattern_kind == PATTERN_PULSE, "pulse must start");
    t = ctx.pattern_started;
    frame_at_peak(&ctx, &t);
    require_condition(px(&ctx, 0) > 0U && ring_uniform(&ctx),
                      "an unaimed pulse lights the ring evenly");

    /* ---- 4. Aimed at 90 degrees (the talker on the right, viewed from
       above): the pulse fades in towards pixel 1.5 and is dim opposite. --- */
    aim(&ctx, "esphome", 90U);
    require_condition(response_ok() && response_has("\"aimed\":true") && ctx.aim_active,
                      "a bearing for the running owner must be accepted");
    t = ctx.aim_rendered_at;
    run_for(&ctx, &t, 0.10);
    require_condition(ctx.aim_weight > 0.05 && ctx.aim_weight < 0.6,
                      "the aim fades in rather than snapping");
    run_for(&ctx, &t, 1.5);
    frame_at_peak(&ctx, &t);
    require_condition(ctx.aim_weight > 0.95, "the aim settles fully in");
    top = brightest(&ctx);
    require_condition(top == 1U || top == 2U, "the aimed pulse is brightest at the talker");
    require_condition(px(&ctx, 1) == px(&ctx, 2), "the lobe is centred between pixels 1 and 2");
    require_condition(px(&ctx, 7) > 0U && px(&ctx, 7) * 3U < px(&ctx, 1),
                      "the far side stays dimly lit, well below the talker's side");
    fire(&ctx, "{\"v\":1,\"id\":1,\"cmd\":\"status\"}");
    require_condition(response_has("\"aim_deg\":90"), "status must report the bearing");

    /* ---- 5. A new bearing glides the short way round: 90 -> 330 passes
       through the front (pixel 10.5), never round the back (pixel 7). ---- */
    aim(&ctx, "esphome", 330U);
    {
        int saw_back = 0;
        double end = t + 1.5;

        while (t < end) {
            double d = ring_distance(ctx.aim_shown_px, 7.5);
            if (d < 2.0)
                saw_back = 1;
            update_pattern(&ctx, t);
            t += 0.033;
        }
        require_condition(!saw_back, "the glide must take the shorter way");
    }
    frame_at_peak(&ctx, &t);
    top = brightest(&ctx);
    /* 330 degrees: 10.5 - 1 = pixel 9.5. */
    require_condition(top == 9U || top == 10U, "the light arrives at the new bearing");

    /* ---- 6. Another owner's bearing and pattern are not aimed. ---------- */
    aim(&ctx, "timer", 180U);
    require_condition(response_ok(), "another owner may send a bearing");
    fire(&ctx, ESPHOME_STOP);
    require_condition(!ctx.aim_active || strcmp(ctx.aim_owner, "esphome"),
                      "the esphome aim ends with its pattern");
    fire(&ctx, ESPHOME_STOP);
    reset(&ctx);
    fire(&ctx, OTHER_PULSE);
    aim(&ctx, "esphome", 90U);
    t = ctx.aim_rendered_at;
    run_for(&ctx, &t, 1.0);
    frame_at_peak(&ctx, &t);
    require_condition(ring_uniform(&ctx) && ctx.aim_weight == 0.0,
                      "a bearing from another owner must not reshape this pattern");
    fire(&ctx, OTHER_STOP);

    /* ---- 7. The aim ends with its owner's pattern, and the next turn
       starts unaimed. ----------------------------------------------------- */
    reset(&ctx);
    fire(&ctx, LISTEN_PULSE);
    aim(&ctx, "esphome", 90U);
    t = ctx.aim_rendered_at;
    run_for(&ctx, &t, 1.0);
    fire(&ctx, ESPHOME_STOP);
    require_condition(!ctx.aim_active && ctx.aim_weight == 0.0,
                      "stopping the owner's pattern ends the aim");
    fire(&ctx, LISTEN_PULSE);
    t = ctx.pattern_started;
    frame_at_peak(&ctx, &t);
    require_condition(ring_uniform(&ctx), "the next turn starts unaimed");
    aim(&ctx, "esphome", 90U);
    fire(&ctx, "{\"v\":1,\"id\":1,\"cmd\":\"ring_direction\",\"args\":{\"owner\":\"esphome\",\"clear\":true}}");
    require_condition(response_ok() && !ctx.aim_active, "clear ends the aim");
    fire(&ctx, ESPHOME_STOP);

    /* ---- 7b. A steady listening light (follow-up turns) leans the same way. */
    reset(&ctx);
    fire(&ctx, "{\"v\":1,\"id\":1,\"cmd\":\"pattern\",\"args\":{\"name\":\"solid\","
               "\"r\":72,\"g\":185,\"b\":255,\"brightness\":100,\"repeats\":0,"
               "\"profile\":\"listening\",\"profile_colour\":true,\"owner\":\"esphome\"}}");
    require_condition(response_ok() && ctx.pattern_kind == PATTERN_SOLID, "solid must start");
    t = ctx.pattern_started;
    run_for(&ctx, &t, 0.2);
    require_condition(px(&ctx, 0) > 0U && ring_uniform(&ctx), "an unaimed solid is even");
    aim(&ctx, "esphome", 90U);
    t = ctx.aim_rendered_at;
    run_for(&ctx, &t, 1.5);
    top = brightest(&ctx);
    require_condition((top == 1U || top == 2U) && px(&ctx, 7) > 0U &&
                          px(&ctx, 7) * 3U < px(&ctx, 1),
                      "an aimed solid is brightest at the talker");
    fire(&ctx, ESPHOME_STOP);

    /* ---- 8. Held through the reply: a speech pattern from the same owner
       keeps the bearing.  Glow leans that way, Bloom opens there. --------- */
    reset(&ctx);
    fire(&ctx, LISTEN_PULSE);
    aim(&ctx, "esphome", 90U);
    t = ctx.aim_rendered_at;
    run_for(&ctx, &t, 1.0);
    fire(&ctx, SPEECH_START);
    require_condition(ctx.pattern_kind == PATTERN_SPEECH && ctx.aim_active,
                      "the bearing is held when the reply starts");
    t = ctx.pattern_started;
    run_for(&ctx, &t, 1.5);
    top = brightest(&ctx);
    require_condition((top == 1U || top == 2U) && px(&ctx, 7) > 0U &&
                          px(&ctx, 7) < px(&ctx, 1),
                      "an aimed glow leans towards the talker and keeps the ring lit");
    fire(&ctx, ESPHOME_STOP);

    fire(&ctx, "{\"v\":1,\"id\":1,\"cmd\":\"set_speech_style\",\"args\":{\"style\":\"bloom\"}}");
    fire(&ctx, LISTEN_PULSE);
    aim(&ctx, "esphome", 90U);
    t = ctx.aim_rendered_at;
    run_for(&ctx, &t, 1.0);
    fire(&ctx, SPEECH_START);
    t = ctx.pattern_started;
    ctx.speech_target = 0.0;
    for (i = 0; i < 45U; i++, t += 0.033) {
        ctx.speech_level_at = t;
        update_pattern(&ctx, t);
    }
    require_condition(px(&ctx, 1) > 0U && px(&ctx, 1) == px(&ctx, 2) &&
                          px(&ctx, 7) == 0U && px(&ctx, 8) == 0U,
                      "a quiet aimed bloom opens at the talker and leaves the far side dark");
    require_condition(pixel_gap(brightest(&ctx), 1U) <= 1U, "the bloom is centred on the talker");
    fire(&ctx, ESPHOME_STOP);

    fire(&ctx, "{\"v\":1,\"id\":1,\"cmd\":\"set_speech_style\",\"args\":{\"style\":\"drift\"}}");
    fire(&ctx, LISTEN_PULSE);
    aim(&ctx, "esphome", 90U);
    t = ctx.aim_rendered_at;
    run_for(&ctx, &t, 1.0);
    fire(&ctx, SPEECH_START);
    t = ctx.pattern_started;
    for (i = 0; i < 12U; i++) {
        run_for(&ctx, &t, 0.4);
        require_condition(pixel_gap(brightest(&ctx), 1U) <= 2U,
                          "an aimed drift sways about the talker instead of circling");
    }
    fire(&ctx, ESPHOME_STOP);

    /* ---- 9. Setting off: persisted, the bearing is refused, the ring is
       uniform again (fading out if it was aimed). ------------------------- */
    reset(&ctx);
    fire(&ctx, LISTEN_PULSE);
    aim(&ctx, "esphome", 90U);
    t = ctx.aim_rendered_at;
    run_for(&ctx, &t, 1.0);
    fire(&ctx, "{\"v\":1,\"id\":1,\"cmd\":\"set_ring_aim\",\"args\":{\"enabled\":false}}");
    require_condition(response_ok() && response_has("\"ring_aim\":false") &&
                          ctx.state.ring_aim == 0,
                      "the setting can be turned off");
    run_for(&ctx, &t, 2.0);
    frame_at_peak(&ctx, &t);
    require_condition(ring_uniform(&ctx), "with the setting off the ring fades back to even");
    aim(&ctx, "esphome", 180U);
    require_condition(response_ok() && response_has("\"aimed\":false"),
                      "a bearing with the setting off is answered aimed:false");
    {
        struct led_state stored;

        memset(&stored, 0, sizeof(stored));
        default_state(&stored);
        load_state(&stored);
        require_condition(stored.ring_aim == 0, "the setting must survive a restart");
    }
    fire(&ctx, "{\"v\":1,\"id\":1,\"cmd\":\"set_ring_aim\",\"args\":{\"enabled\":true}}");
    require_condition(response_ok() && ctx.state.ring_aim == 1, "the setting can be turned on");
    {
        struct led_state stored;
        FILE *f = fopen(STATE_PATH, "w");

        require_condition(f != NULL, "the test state file must be writable");
        fputs("{\"speech\":{\"reactive\":1,\"style\":0}}", f);
        fclose(f);
        memset(&stored, 0, sizeof(stored));
        default_state(&stored);
        load_state(&stored);
        require_condition(stored.ring_aim == 1, "an older state file must leave it on");
    }
    fire(&ctx, ESPHOME_STOP);

    (void)unlink(STATE_PATH);
    puts("LED ring aim: ok");
    return 0;
}
