/*
 * ledd-level tests for the speech-reactive ring.
 *
 * While a spoken reply plays, its owner starts the "speech" pattern and sends
 * the loudness of the audio with "speech_level".  The whole ring follows it
 * with a quick rise and a slower fall, keeps a floor between words, and falls
 * back to that floor when the levels stop.  The setting is on by default, is
 * persisted, and when off leaves the owner's previous pattern running.
 *
 * Compiles the real daemon source, as tests/test_led_daemon_core.c does.
 */
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#define main ledd_program_main
#define LED_STATE_DIR "/tmp/libreecho-ledd-speech-test"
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
        fprintf(stderr, "LED speech pattern: %s\n", message);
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

static int response_ok(void)
{
    return strstr(last_response, "\"ok\":true") != NULL;
}

static int response_has(const char *needle)
{
    return strstr(last_response, needle) != NULL;
}

static void reset(struct daemon_context *ctx)
{
    memset(ctx, 0, sizeof(*ctx));
    default_state(&ctx->state);
    ctx->hw.kind = HW_STUB;
}

/* Sum of every rendered channel: monotonic in the brightness of a uniform ring. */
static unsigned int ring_sum(const struct daemon_context *ctx)
{
    unsigned int sum = 0U;
    size_t i;

    for (i = 0; i < RING_PIXELS; i++)
        sum += ctx->rendered_pixels[i].r + ctx->rendered_pixels[i].g +
               ctx->rendered_pixels[i].b;
    return sum;
}

static int ring_uniform(const struct daemon_context *ctx)
{
    size_t i;

    for (i = 1; i < RING_PIXELS; i++) {
        if (ctx->rendered_pixels[i].r != ctx->rendered_pixels[0].r ||
            ctx->rendered_pixels[i].g != ctx->rendered_pixels[0].g ||
            ctx->rendered_pixels[i].b != ctx->rendered_pixels[0].b)
            return 0;
    }
    return 1;
}

#define SPEECH_START \
    "{\"v\":1,\"id\":1,\"cmd\":\"pattern\",\"args\":{\"name\":\"speech\"," \
    "\"r\":72,\"g\":185,\"b\":255,\"brightness\":100,\"repeats\":0," \
    "\"profile\":\"listening\",\"profile_colour\":true,\"owner\":\"esphome\"}}"
#define THINKING_PULSE \
    "{\"v\":1,\"id\":1,\"cmd\":\"pattern\",\"args\":{\"name\":\"pulse\"," \
    "\"r\":168,\"g\":115,\"b\":239,\"brightness\":100,\"repeats\":0," \
    "\"profile\":\"thinking\",\"profile_colour\":true,\"owner\":\"esphome\"}}"
#define ESPHOME_STOP \
    "{\"v\":1,\"id\":1,\"cmd\":\"pattern\",\"args\":" \
    "{\"name\":\"stop\",\"owner\":\"esphome\"}}"

static void level(struct daemon_context *ctx, unsigned int value)
{
    char line[160];

    snprintf(line, sizeof(line),
             "{\"v\":1,\"id\":1,\"cmd\":\"speech_level\",\"args\":"
             "{\"level\":%u,\"owner\":\"esphome\"}}", value);
    fire(ctx, line);
}

/* Render frames every 33 ms from the pattern start until `until` seconds in,
   keeping the level fresh, and return the last frame's brightness sum. */
static unsigned int run_to(struct daemon_context *ctx, double *t, double until,
                           int value)
{
    while (*t < ctx->pattern_started + until) {
        if (value >= 0) {
            ctx->speech_target = (double)value / 255.0;
            ctx->speech_level_at = *t;
        }
        update_pattern(ctx, *t);
        *t += 0.033;
    }
    return ring_sum(ctx);
}

int main(void)
{
    struct daemon_context ctx;
    unsigned int floor_sum, loud_sum, after_attack, after_release, stale_sum;
    double t;

    require_condition(mkdir(LED_STATE_DIR, 0700) == 0 || errno == EEXIST,
                      "the ledd state directory must be creatable");
    (void)unlink(STATE_PATH);

    /* ---- 1. On by default, reported in status. -------------------------- */
    reset(&ctx);
    require_condition(ctx.state.speech_reactive == 1,
                      "the speech-reactive ring must default on");
    fire(&ctx, "{\"v\":1,\"id\":1,\"cmd\":\"status\"}");
    require_condition(response_ok() && response_has("\"speech_reactive\":true"),
                      "status must report speech_reactive");

    /* ---- 2. A level without a speech pattern is ignored, not an error. --- */
    level(&ctx, 200U);
    require_condition(response_ok() && response_has("\"speech\":false") &&
                          !ctx.pattern_active,
                      "a level with no speech pattern must change nothing");
    fire(&ctx, "{\"v\":1,\"id\":1,\"cmd\":\"speech_level\",\"args\":"
               "{\"level\":256,\"owner\":\"esphome\"}}");
    require_condition(!response_ok(), "a level above 255 must be rejected");
    fire(&ctx, "{\"v\":1,\"id\":1,\"cmd\":\"speech_level\",\"args\":{\"level\":10}}");
    require_condition(!response_ok(), "a level without an owner must be rejected");

    /* ---- 3. The pattern takes the ring in the Listening theme colour and
       follows the level: floor in silence, brighter when loud, a fast rise
       and a slower fall, uniform round the ring. --------------------------- */
    fire(&ctx, SPEECH_START);
    require_condition(response_ok() && response_has("\"speech\":true") &&
                          ctx.pattern_active &&
                          ctx.pattern_kind == PATTERN_SPEECH &&
                          !strcmp(ctx.pattern_owner, "esphome"),
                      "the speech pattern must take the ring for its owner");
    require_condition(ctx.pattern_colour.r == 72 && ctx.pattern_colour.g == 185 &&
                          ctx.pattern_colour.b == 255,
                      "the speech pattern must use the Listening theme colour");
    fire(&ctx, "{\"v\":1,\"id\":1,\"cmd\":\"status\"}");
    require_condition(response_has("\"pattern\":\"speech\""),
                      "status must name the speech pattern");

    t = ctx.pattern_started;
    floor_sum = run_to(&ctx, &t, 1.0, 0);
    require_condition(floor_sum > 0U && ring_uniform(&ctx),
                      "silence must leave a uniform floor glow, not a dark ring");
    require_condition(ctx.speech_env < 0.01, "the envelope must rest at zero in silence");

    level(&ctx, 255U);
    require_condition(response_ok() && response_has("\"speech\":true"),
                      "a level for the running pattern must be accepted");
    after_attack = run_to(&ctx, &t, 1.1, 255);
    require_condition(ctx.speech_env > 0.6,
                      "a loud level must be mostly reached within 100 ms");
    loud_sum = run_to(&ctx, &t, 2.0, 255);
    require_condition(loud_sum > floor_sum * 2U && ring_uniform(&ctx),
                      "a loud voice must be clearly brighter than the floor");
    require_condition(after_attack > floor_sum && after_attack <= loud_sum,
                      "the rise must be monotonic towards the loud level");

    after_release = run_to(&ctx, &t, 2.1, 0);
    require_condition(ctx.speech_env > 0.5,
                      "the fall must be slower than the rise (no flicker between syllables)");
    require_condition(after_release < loud_sum && after_release > floor_sum,
                      "100 ms after the voice stops the ring is still above the floor");
    (void)run_to(&ctx, &t, 3.5, 0);
    require_condition(ring_sum(&ctx) == floor_sum,
                      "the ring must settle back on the floor");

    /* ---- 4. Levels that stop arriving decay to the floor on their own. --- */
    level(&ctx, 255U);
    ctx.speech_level_at = t;
    (void)run_to(&ctx, &t, 3.6, -1);
    require_condition(ctx.speech_env > 0.2, "a fresh level must lift the ring");
    stale_sum = run_to(&ctx, &t, 6.0, -1);
    require_condition(stale_sum == floor_sum,
                      "a stale level must not hold the ring bright");

    /* ---- 5. Another owner's level is ignored. ---------------------------- */
    level(&ctx, 0U);
    fire(&ctx, "{\"v\":1,\"id\":1,\"cmd\":\"speech_level\",\"args\":"
               "{\"level\":255,\"owner\":\"other\"}}");
    require_condition(response_ok() && response_has("\"speech\":false") &&
                          ctx.speech_target < 0.01,
                      "only the pattern's owner may drive it");

    /* ---- 6. The next part of a reply keeps the running envelope. --------- */
    ctx.speech_env = 0.7;
    fire(&ctx, SPEECH_START);
    require_condition(response_ok() && ctx.speech_env > 0.69,
                      "a repeated start from the same owner must not reset the envelope");

    /* ---- 7. Stopping the owner releases the ring. ------------------------ */
    fire(&ctx, ESPHOME_STOP);
    require_condition(response_ok() && !ctx.pattern_active,
                      "stopping the owner must release the ring");

    /* ---- 8. The hand-over from the thinking pulse does not jump: the first
       speech frame starts from the pulse's brightness. --------------------- */
    reset(&ctx);
    fire(&ctx, THINKING_PULSE);
    require_condition(response_ok() && ctx.pattern_kind == PATTERN_PULSE,
                      "the thinking pulse must start");
    ctx.pattern_started -= 0.375;          /* the pulse peak */
    fire(&ctx, SPEECH_START);
    require_condition(response_ok() && ctx.pattern_kind == PATTERN_SPEECH &&
                          ctx.speech_from > 0.95,
                      "a speech start at the pulse peak must fade from that level");
    require_condition(ctx.pattern_previous_kind == PATTERN_NONE,
                      "the same owner replaces its pattern instead of stacking it");
    fire(&ctx, ESPHOME_STOP);
    require_condition(!ctx.pattern_active, "the ring must be released afterwards");

    /* ---- 9. The setting: strict boolean, persisted, and when off a speech
       request leaves the owner's pulse alone. ------------------------------ */
    reset(&ctx);
    fire(&ctx, "{\"v\":1,\"id\":1,\"cmd\":\"set_speech_reactive\",\"args\":{\"enabled\":\"no\"}}");
    require_condition(!response_ok() && ctx.state.speech_reactive == 1,
                      "a non-boolean setting must be rejected");
    fire(&ctx, "{\"v\":1,\"id\":1,\"cmd\":\"set_speech_reactive\",\"args\":{\"enabled\":false}}");
    require_condition(response_ok() && ctx.state.speech_reactive == 0,
                      "the setting must turn off");
    {
        struct led_state stored;

        memset(&stored, 0, sizeof(stored));
        default_state(&stored);
        load_state(&stored);
        require_condition(stored.speech_reactive == 0,
                          "the setting must survive a restart");
    }
    fire(&ctx, THINKING_PULSE);
    fire(&ctx, SPEECH_START);
    require_condition(response_ok() && response_has("\"speech\":false") &&
                          ctx.pattern_active && ctx.pattern_kind == PATTERN_PULSE &&
                          ctx.pattern_colour.r == 168,
                      "with the setting off the thinking pulse must carry on");
    level(&ctx, 255U);
    require_condition(response_ok() && response_has("\"speech\":false"),
                      "with the setting off levels are ignored");
    fire(&ctx, ESPHOME_STOP);

    /* Turned off mid-reply: the running speech pattern becomes a pulse. */
    fire(&ctx, "{\"v\":1,\"id\":1,\"cmd\":\"set_speech_reactive\",\"args\":{\"enabled\":true}}");
    require_condition(response_ok() && ctx.state.speech_reactive == 1,
                      "the setting must turn back on");
    fire(&ctx, SPEECH_START);
    require_condition(ctx.pattern_kind == PATTERN_SPEECH, "speech must start again");
    fire(&ctx, "{\"v\":1,\"id\":1,\"cmd\":\"set_speech_reactive\",\"args\":{\"enabled\":false}}");
    require_condition(response_ok() && ctx.pattern_active &&
                          ctx.pattern_kind == PATTERN_PULSE,
                      "turning the setting off mid-reply must fall back to the pulse");
    fire(&ctx, "{\"v\":1,\"id\":1,\"cmd\":\"set_speech_reactive\",\"args\":{\"enabled\":true}}");

    /* A state file from before the setting existed loads with it on. */
    {
        struct led_state stored;
        FILE *f = fopen(STATE_PATH, "w");

        require_condition(f != NULL, "the test state file must be writable");
        fputs("{\"idle\":{\"mode\":1,\"policy\":2}}", f);
        fclose(f);
        memset(&stored, 0, sizeof(stored));
        default_state(&stored);
        load_state(&stored);
        require_condition(stored.speech_reactive == 1,
                          "an older state file must leave the setting on");
    }

    /* ---- 10. The look.  Glow is the default; Bloom lights the front and
       leaves the back dark, widening with the voice; Drift keeps the whole
       ring dimly lit with one brighter, moving region.  The choice is a
       strict name, persisted, and bounded by the colour's brightness. ------ */
    reset(&ctx);
    require_condition(ctx.state.speech_style == SPEECH_STYLE_GLOW,
                      "the look must default to glow");
    fire(&ctx, "{\"v\":1,\"id\":1,\"cmd\":\"status\"}");
    require_condition(response_has("\"speech_style\":\"glow\""),
                      "status must report the look");
    fire(&ctx, "{\"v\":1,\"id\":1,\"cmd\":\"set_speech_style\",\"args\":{\"style\":\"sparkle\"}}");
    require_condition(!response_ok() && ctx.state.speech_style == SPEECH_STYLE_GLOW,
                      "an unknown look must be rejected");
    fire(&ctx, "{\"v\":1,\"id\":1,\"cmd\":\"set_speech_style\",\"args\":{\"style\":\"bloom\"}}");
    require_condition(response_ok() && ctx.state.speech_style == SPEECH_STYLE_BLOOM,
                      "bloom must be selectable");
    {
        struct led_state stored;

        memset(&stored, 0, sizeof(stored));
        default_state(&stored);
        load_state(&stored);
        require_condition(stored.speech_style == SPEECH_STYLE_BLOOM &&
                              stored.speech_reactive == 1,
                          "the look must survive a restart");
    }
    fire(&ctx, "{\"v\":1,\"id\":1,\"cmd\":\"status\"}");
    require_condition(response_has("\"speech_style\":\"bloom\""),
                      "status must report bloom");
    fire(&ctx, SPEECH_START);
    t = ctx.pattern_started;
    (void)run_to(&ctx, &t, 1.0, 0);
    {
        unsigned int quiet_lit = 0U, loud_lit = 0U, quiet_front, loud_front;
        size_t i;

        for (i = 0; i < RING_PIXELS; i++)
            quiet_lit += ctx.rendered_pixels[i].b ? 1U : 0U;
        quiet_front = ctx.rendered_pixels[10].b;
        require_condition(quiet_front > 0U &&
                              ctx.rendered_pixels[11].b == quiet_front &&
                              ctx.rendered_pixels[4].b == 0U &&
                              ctx.rendered_pixels[5].b == 0U,
                          "a quiet bloom lights the front pair and leaves the back dark");
        require_condition(quiet_lit >= 2U && quiet_lit <= 4U,
                          "a quiet bloom is a narrow arc");
        (void)run_to(&ctx, &t, 2.0, 255);
        for (i = 0; i < RING_PIXELS; i++)
            loud_lit += ctx.rendered_pixels[i].b ? 1U : 0U;
        loud_front = ctx.rendered_pixels[10].b;
        require_condition(loud_lit >= 10U && loud_front > quiet_front,
                          "a loud bloom is wider and brighter");
        for (i = 0; i < RING_PIXELS / 2U; i++)
            require_condition(ctx.rendered_pixels[(10U + RING_PIXELS - i) % RING_PIXELS].b ==
                                  ctx.rendered_pixels[(11U + i) % RING_PIXELS].b,
                              "the bloom is symmetric about the front centre");
    }
    fire(&ctx, ESPHOME_STOP);

    fire(&ctx, "{\"v\":1,\"id\":1,\"cmd\":\"set_speech_style\",\"args\":{\"style\":\"drift\"}}");
    require_condition(response_ok() && ctx.state.speech_style == SPEECH_STYLE_DRIFT,
                      "drift must be selectable");
    fire(&ctx, SPEECH_START);
    t = ctx.pattern_started;
    (void)run_to(&ctx, &t, 1.0, 255);
    {
        unsigned int low = 255U, high = 0U;
        size_t i, head_a = 0, head_b = 0;

        for (i = 0; i < RING_PIXELS; i++) {
            if (ctx.rendered_pixels[i].b < low) low = ctx.rendered_pixels[i].b;
            if (ctx.rendered_pixels[i].b > high) { high = ctx.rendered_pixels[i].b; head_a = i; }
        }
        require_condition(low > 0U && high > low * 2U,
                          "drift keeps the whole ring lit with one brighter region");
        (void)run_to(&ctx, &t, 2.7, 255);
        high = 0U;
        for (i = 0; i < RING_PIXELS; i++)
            if (ctx.rendered_pixels[i].b > high) { high = ctx.rendered_pixels[i].b; head_b = i; }
        require_condition(head_a != head_b, "the drift highlight moves round the ring");
    }
    fire(&ctx, ESPHOME_STOP);
    /* The Listening theme's brightness still bounds a shaped look. */
    ctx.state.profiles[PROFILE_LISTENING].brightness = 0;
    fire(&ctx, SPEECH_START);
    t = ctx.pattern_started;
    (void)run_to(&ctx, &t, 1.0, 255);
    require_condition(ring_sum(&ctx) == 0U,
                      "a Listening theme at zero brightness keeps a shaped look dark");
    fire(&ctx, ESPHOME_STOP);

    (void)unlink(STATE_PATH);
    puts("LED speech pattern: ok");
    return 0;
}
