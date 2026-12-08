/*
 * Calm music looks (Music style tide / breathe / drift) and the album palette.
 *
 * Unit checks on led_music_render's calm renderer, then ledd-level checks on
 * the set_music_style and set_music_palette commands.  Compiles the real
 * daemon source, as tests/test_led_speech_pattern.c does.
 */
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#define main ledd_program_main
#define LED_STATE_DIR "/tmp/libreecho-ledd-calm-test"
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
        fprintf(stderr, "LED calm music: %s\n", message);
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

static unsigned int frame_sum(const struct led_rgb px[LE_LED_PIXELS])
{
    unsigned int sum = 0;
    size_t i;

    for (i = 0; i < LE_LED_PIXELS; i++)
        sum += px[i].r + px[i].g + px[i].b;
    return sum;
}

static int near(unsigned int a, unsigned int b, unsigned int tolerance)
{
    return (a > b ? a - b : b - a) <= tolerance;
}

/* A beat every 0.5 s on a steady loudness, 33 ms frames. */
static double beat_at(double t)
{
    double in_beat = t - 0.5 * (double)(long)(t / 0.5);
    return in_beat < 0.05 ? 1.0 : 0.0;
}

static void test_palette(void)
{
    struct led_rgb in[5] = {
        {20, 20, 22},      /* near black: dropped */
        {128, 128, 128},   /* grey: dropped */
        {120, 40, 60},     /* dark rose: lifted to full value */
        {126, 44, 62},     /* same hue: merged */
        {40, 80, 120}      /* blue */
    };
    struct led_rgb out[LE_CALM_MAX_COLOURS];
    struct led_rgb greys[2] = {{10, 10, 10}, {200, 200, 205}};
    unsigned int n = le_calm_prepare_palette(in, 5, out);

    require_condition(n == 2, "greys dropped and same hues merged");
    require_condition(out[0].r == 255 && out[0].g < out[0].r &&
                          out[0].b < out[0].r,
                      "a dark colour is raised to full value, hue kept");
    require_condition(out[1].b == 255 && out[1].r < 128,
                      "the blue accent survives");
    n = le_calm_prepare_palette(greys, 2, out);
    require_condition(n == 1 && out[0].r == 255 && out[0].g > out[0].b,
                      "an all-grey cover becomes a warm white");
    {
        /* The cover can add colours beyond Music Assistant's two: up to six
           distinct hues are kept. */
        struct led_rgb many[8] = {
            {255, 0, 0}, {255, 140, 0}, {230, 230, 0}, {0, 200, 0},
            {0, 200, 200}, {0, 0, 255}, {150, 0, 255}, {255, 0, 160}
        };
        struct led_rgb six[LE_CALM_MAX_COLOURS];

        require_condition(le_calm_prepare_palette(many, 8, six) == 6,
                          "up to six album colours are kept");
    }
    require_condition(le_calm_prepare_palette(in, 0, out) == 0,
                      "no colours gives none");
}

static void test_render(void)
{
    struct le_calm_state s;
    struct led_rgb px[LE_LED_PIXELS], prev[LE_LED_PIXELS];
    struct led_rgb blue = {0, 80, 255};
    unsigned int max_step = 0, low = ~0U, high = 0, quiet, loud;
    double t;
    int look;

    for (look = 0; look < LE_CALM_LOOK_COUNT; look++) {
        le_calm_init(&s);
        max_step = 0;
        low = ~0U;
        high = 0;
        /* Starts dark and fades in rather than snapping on. */
        le_calm_render(&s, (enum le_calm_look)look, 0.6, 0.0, 0.0, px);
        require_condition(frame_sum(px) == 0, "a new stream starts dark");
        for (t = 0.033; t < 12.0; t += 0.033) {
            unsigned int a, b;

            memcpy(prev, px, sizeof(px));
            /* Kick, snare and hats on their own bands (the Bands look). */
            le_calm_set_bands(&s, beat_at(t), beat_at(t + 0.25),
                              0.3 + 0.4 * beat_at(t + 0.125));
            le_calm_render(&s, (enum le_calm_look)look, 0.6, beat_at(t), t, px);
            a = frame_sum(prev);
            b = frame_sum(px);
            if (t > 3.0) {
                if (a > b ? a - b > max_step : b - a > max_step)
                    max_step = a > b ? a - b : b - a;
                if (b < low)
                    low = b;
                if (b > high)
                    high = b;
            }
        }
        /* Reactive: beats move the ring visibly ... */
        require_condition(high > low + low / 10U,
                          "beats make a visible pulse");
        /* ... but never as a flash: no 33 ms step over 12% of the ring's
           full scale, and the dimmest moment is over half the brightest. */
        require_condition(max_step < LE_LED_PIXELS * 3U * 255U * 12U / 100U,
                          "no frame-to-frame jump");
        require_condition(low * 2U > high, "pulses stay soft");
    }

    /* Loudness relative to the song: a quiet passage dims, a loud one
       swells, both within a couple of seconds. */
    le_calm_init(&s);
    for (t = 0.0; t < 10.0; t += 0.033)
        le_calm_render(&s, LE_CALM_TIDE, 0.6, 0.0, t, px);
    for (; t < 12.0; t += 0.033)
        le_calm_render(&s, LE_CALM_TIDE, 0.3, 0.0, t, px);
    quiet = frame_sum(px);
    for (; t < 14.0; t += 0.033)
        le_calm_render(&s, LE_CALM_TIDE, 0.9, 0.0, t, px);
    loud = frame_sum(px);
    require_condition(loud > quiet * 2U, "verse dims, chorus swells");
    require_condition(quiet > 0U, "never fully dark while music plays");

    /* A new palette crossfades over seconds. */
    le_calm_init(&s);
    for (t = 0.0; t < 5.0; t += 0.033)
        le_calm_render(&s, LE_CALM_BREATHE, 0.5, 0.0, t, px);
    memcpy(prev, px, sizeof(px));
    le_calm_set_palette(&s, &blue, 1, t);
    le_calm_render(&s, LE_CALM_BREATHE, 0.5, 0.0, t + 0.033, px);
    require_condition(near(px[0].b, prev[0].b, 12U) &&
                          near(px[0].r, prev[0].r, 12U),
                      "the palette does not snap");
    for (t += 0.033; t < 10.0; t += 0.033)
        le_calm_render(&s, LE_CALM_BREATHE, 0.5, 0.0, t, px);
    require_condition(px[0].r == 0 && px[0].b > px[0].g,
                      "after the fade the ring is the new colour");
}

/* Bands: one segment per colour, each pulsing with its own band. */
static void test_bands(void)
{
    struct le_calm_state s;
    struct led_rgb px[LE_LED_PIXELS];
    struct led_rgb four[4] = {{255, 0, 0}, {0, 255, 0}, {0, 0, 255},
                              {255, 255, 0}};
    struct led_rgb pal[LE_CALM_MAX_COLOURS];
    unsigned int n = le_calm_prepare_palette(four, 4, pal), i;
    unsigned int red_quiet = 0, red_hit = 0, blue_quiet = 0, blue_hit = 0;
    double t;

    require_condition(n == 4, "four distinct colours kept");
    le_calm_init(&s);
    le_calm_set_palette(&s, pal, n, 0.0);
    /* Steady music settles the averages; nothing hits. */
    for (t = 0.0; t < 8.0; t += 0.033) {
        le_calm_set_bands(&s, 0.3, 0.3, 0.3);
        le_calm_render(&s, LE_CALM_BANDS, 0.5, 0.0, t, px);
    }
    for (i = 0; i < LE_LED_PIXELS; i++) {
        unsigned int top = px[i].r > px[i].g ? px[i].r : px[i].g;

        if (px[i].b > top)
            top = px[i].b;
        /* Austin: may flash up, but never off or too dark. */
        require_condition(top >= 255U / 5U, "no segment rests too dark");
        if (px[i].r > 0 && px[i].g < 60 && px[i].b < 60) red_quiet += px[i].r;
        if (px[i].b > 0 && px[i].r < 60 && px[i].g < 60) blue_quiet += px[i].b;
    }
    /* A bass hit lights the lowest (first) colour's segment, not the
       third. */
    for (; t < 8.15; t += 0.033) {
        le_calm_set_bands(&s, 0.9, 0.3, 0.3);
        le_calm_render(&s, LE_CALM_BANDS, 0.5, 0.0, t, px);
    }
    require_condition(red_quiet > 0U, "the first colour shows at rest");
    for (i = 0; i < LE_LED_PIXELS; i++) {
        if (px[i].r > 0 && px[i].g < 60 && px[i].b < 60) red_hit += px[i].r;
        if (px[i].b > 0 && px[i].r < 60 && px[i].g < 60) blue_hit += px[i].b;
    }
    require_condition(red_hit > red_quiet + red_quiet / 3U,
                      "a bass hit brightens the first colour's segment");
    require_condition(blue_hit < blue_quiet + blue_quiet / 10U + 8U,
                      "a bass hit leaves the third colour's segment alone");
    /* Then it decays slowly rather than snapping back. */
    for (; t < 8.35; t += 0.033) {
        le_calm_set_bands(&s, 0.3, 0.3, 0.3);
        le_calm_render(&s, LE_CALM_BANDS, 0.5, 0.0, t, px);
    }
    red_quiet = 0;
    for (i = 0; i < LE_LED_PIXELS; i++)
        if (px[i].r > 0 && px[i].g < 60 && px[i].b < 60) red_quiet += px[i].r;
    require_condition(red_quiet > red_hit / 2U, "the segment decays slowly");
}

static void test_daemon(void)
{
    struct daemon_context ctx;
    size_t i;

    memset(&ctx, 0, sizeof(ctx));
    default_state(&ctx.state);
    ctx.hw.kind = HW_STUB;
    ctx.visualizer_enabled = 1;
    le_calm_init(&ctx.calm);

    require_condition(ctx.state.music_style == MUSIC_STYLE_LIVELY,
                      "lively stays the default");
    fire(&ctx, "{\"v\":1,\"id\":1,\"cmd\":\"set_music_style\","
               "\"args\":{\"style\":\"sparkle\"}}");
    require_condition(!response_ok(), "unknown styles are refused");
    fire(&ctx, "{\"v\":1,\"id\":1,\"cmd\":\"set_music_style\","
               "\"args\":{\"style\":\"tide\"}}");
    require_condition(response_ok() &&
                          ctx.state.music_style == MUSIC_STYLE_TIDE,
                      "tide is accepted");
    {
        struct led_state stored;
        default_state(&stored);
        load_state(&stored);
        require_condition(stored.music_style == MUSIC_STYLE_TIDE,
                          "the style survives a restart");
    }
    fire(&ctx, "{\"v\":1,\"id\":1,\"cmd\":\"status\"}");
    require_condition(strstr(last_response, "\"music_style\":\"tide\"") != NULL,
                      "status reports the style");

    fire(&ctx, "{\"v\":1,\"id\":1,\"cmd\":\"set_music_palette\","
               "\"args\":{\"colours\":\"ff00\"}}");
    require_condition(!response_ok(), "short colours are refused");
    fire(&ctx, "{\"v\":1,\"id\":1,\"cmd\":\"set_music_palette\","
               "\"args\":{\"colours\":\"zz0000\"}}");
    require_condition(!response_ok(), "non-hex colours are refused");
    fire(&ctx, "{\"v\":1,\"id\":1,\"cmd\":\"set_music_palette\","
               "\"args\":{\"colours\":\"1a6b3c,#e8c95a\"}}");
    require_condition(response_ok() && ctx.music_palette_count == 2,
                      "Music Assistant's primary and accent are taken");
    fire(&ctx, "{\"v\":1,\"id\":1,\"cmd\":\"set_music_palette\","
               "\"args\":{\"colours\":\"\"}}");
    require_condition(response_ok() && ctx.music_palette_count == 0,
                      "an empty palette goes back to the default");
    fire(&ctx, "{\"v\":1,\"id\":1,\"cmd\":\"set_music_palette\","
               "\"args\":{\"colours\":\"2050ff\"}}");

    /* A v1 frame drives the calm look, not the lively renderer. */
    {
        double t = monotonic_seconds();
        int k;

        for (k = 0; k < 120; k++) {
            ctx.visualizer_last_frame = t;
            start_visualizer(&ctx, (unsigned int[RING_PIXELS]){
                                 160, 160, 160, 150, 140, 130,
                                 120, 110, 100, 90, 80, 70},
                             80, "music", t);
            t += 0.085;
        }
    }
    require_condition(ctx.visualizer_active, "the visualiser runs");
    for (i = 0; i < RING_PIXELS; i++)
        require_condition(ctx.rendered_pixels[i].r +
                                  ctx.rendered_pixels[i].g +
                                  ctx.rendered_pixels[i].b > 0,
                          "tide lights the whole ring");
    {
        unsigned int blue_px = 0;
        for (i = 0; i < RING_PIXELS; i++)
            blue_px += ctx.rendered_pixels[i].b > ctx.rendered_pixels[i].r;
        require_condition(blue_px == RING_PIXELS,
                          "the album colour reaches the ring");
    }
}

int main(void)
{
    require_condition(mkdir(LED_STATE_DIR, 0700) == 0 || errno == EEXIST,
                      "the ledd state directory must be creatable");
    (void)unlink(STATE_PATH);
    test_palette();
    test_render();
    test_bands();
    test_daemon();
    (void)unlink(STATE_PATH);
    printf("LED calm music: palette, gentle reaction, style and palette commands: ok\n");
    return 0;
}
