#include "led_music_render.h"
#include "music_visualizer_protocol.h"

#include <string.h>

/* Sub-pixel ring geometry: motion is kept in 1/65536 px, drawing in 1/256 px.
   Positions wrap at two revolutions so half-speed layers stay continuous. */
#define LE_PX_Q16            65536U
#define LE_RING_Q16          ((unsigned int)LE_LED_PIXELS * LE_PX_Q16)
#define LE_MOTION_WRAP       (2U * LE_RING_Q16)
#define LE_RING8             ((unsigned int)LE_LED_PIXELS * 256U)
/* Tempo is used for speed from this confidence; below it the ring free-runs. */
#define LE_TEMPO_TRUST       64U
/* Rotation: this many pixels per beat, with the tempo folded into one octave
   so half/double-time estimates turn the ring at the same rate. */
#define LE_PX_PER_BEAT       3U
#define LE_BPM_FOLD_LOW      8000U
#define LE_BPM_FOLD_HIGH     16000U
/* Free-running speed in 1/65536 px per ms: 4.5 px/s plus up to 1.5 px/s with
   loudness. */
#define LE_FREE_SPEED        295U
#define LE_FREE_SPEED_LOUD   98U
/* A hit is a rise of this much to at least this level (onsets are published
   normalised: the strongest recent hit is near 255). */
#define LE_HIT_RISE          16U
#define LE_HIT_LEVEL         40U
/* A tracked beat with no kick of its own within this time still pulses. */
#define LE_BEAT_FILL_MS      150U
/* Hit envelopes: instant attack, linear release from full in this time. */
#define LE_KICK_RELEASE_MS   240U
#define LE_SNARE_RELEASE_MS  180U
#define LE_HAT_RELEASE_MS    110U
/* A kick also shoves the rotation: up to this much extra speed (x/256),
   released linearly. */
#define LE_SHOVE_MAX         640U
#define LE_SHOVE_RELEASE_MS  260U
/* Bloom ripples. */
#define LE_RIPPLE_KICK_MS    460U
#define LE_RIPPLE_SNARE_MS   320U
/* The chase reverses on a snare, at most this often. */
#define LE_REVERSE_MIN_MS    450U
/* Longest clock step honoured at once (a stall must not jump the ring). */
#define LE_MAX_STEP_MS       500U

static unsigned int le_mul255(unsigned int value, unsigned int factor)
{
    return (value * factor + 127U) / 255U;
}

static struct led_rgb le_lerp(struct led_rgb a, struct led_rgb b,
                              unsigned int t)
{
    struct led_rgb out;

    out.r = (a.r * (255U - t) + b.r * t + 127U) / 255U;
    out.g = (a.g * (255U - t) + b.g * t + 127U) / 255U;
    out.b = (a.b * (255U - t) + b.b * t + 127U) / 255U;
    return out;
}

static void le_add(struct led_rgb *pixel, struct led_rgb colour,
                   unsigned int factor)
{
    unsigned int r = le_mul255(colour.r, factor);
    unsigned int g = le_mul255(colour.g, factor);
    unsigned int b = le_mul255(colour.b, factor);

    pixel->r = pixel->r + r > 255U ? 255U : pixel->r + r;
    pixel->g = pixel->g + g > 255U ? 255U : pixel->g + g;
    pixel->b = pixel->b + b > 255U ? 255U : pixel->b + b;
}

/* Replace a pixel with a scaled colour: used for calibrated white leads so
   they read as the named near-white point rather than base + white. */
static void le_set(struct led_rgb *pixel, struct led_rgb colour,
                   unsigned int factor)
{
    pixel->r = le_mul255(colour.r, factor);
    pixel->g = le_mul255(colour.g, factor);
    pixel->b = le_mul255(colour.b, factor);
}

static unsigned int le_distance(unsigned int a, unsigned int b)
{
    unsigned int d = a > b ? a - b : b - a;
    return d > LE_LED_PIXELS / 2U ? LE_LED_PIXELS - d : d;
}

/* Circular distance from pixel i to a sub-pixel position (both 1/256 px). */
static unsigned int le_distance8(unsigned int i, unsigned int pos8)
{
    unsigned int at = i * 256U;
    unsigned int d = at > pos8 ? at - pos8 : pos8 - at;
    return d > LE_RING8 / 2U ? LE_RING8 - d : d;
}

static unsigned int le_pos8(unsigned int q16, unsigned int offset_px)
{
    return ((q16 >> 8) + offset_px * 256U) % LE_RING8;
}

void le_music_render_state_reset(struct le_music_render_state *state,
                                 unsigned int session)
{
    if (state == NULL)
        return;
    memset(state, 0, sizeof(*state));
    state->motion_q16 = (session % LE_LED_PIXELS) * LE_PX_Q16;
    state->chase_q16 = state->motion_q16;
    state->bloom_origin = session % LE_LED_PIXELS;
    state->kick_ripple_ms = LE_RIPPLE_KICK_MS;
    state->snare_ripple_ms = LE_RIPPLE_SNARE_MS;
}

static unsigned int le_release(unsigned int value, unsigned int dt,
                               unsigned int full, unsigned int release_ms)
{
    unsigned int fall = dt * full / release_ms;

    return value > fall ? value - fall : 0U;
}

/* Strength of a new hit in one onset group, 0 when there is none: the
   published onset rose clearly, or its event flag was just raised (the
   producer latches event flags across several frames). */
static unsigned int le_hit(unsigned int now, unsigned int last, int flag_rose)
{
    unsigned int strength = 0U;

    /* Even a modest hit must read on the ring: 40 -> 120, 255 -> 255. */
    if (now >= LE_HIT_LEVEL && now > last + LE_HIT_RISE)
        strength = 96U + now * 159U / 255U;
    if (flag_rose && strength < 180U)
        strength = 180U;
    return strength;
}

/*
 * Advance motion and the hit envelopes to clock_ms.  Everything runs on the
 * render clock, so the producer frame rate does not change speeds.
 *
 * The ring always turns: LE_PX_PER_BEAT pixels per beat once a tempo is
 * trusted, a steady free-running speed otherwise.  Hits drive it: a kick
 * punches the kick envelope (brightness and size in every grammar) and shoves
 * the rotation forward, a snare and a hat punch their own envelopes.  A kick
 * and a snare each start a bloom ripple, and a snare reverses the chase.
 */
static void le_render_advance(struct le_music_render_state *s,
                              const struct le_music_features *f,
                              unsigned int clock_ms)
{
    unsigned int dt = 0U;
    unsigned int speed;
    unsigned int step;
    int tempo = f->beat_confidence >= LE_TEMPO_TRUST && f->bpm_x100 >= 3000U;
    int new_frame = !s->have_frame || f->seq != s->last_seq ||
                    f->timestamp_ms != s->last_frame_ms;

    if (!s->have_clock) {
        s->clock_ms = clock_ms;
        s->have_clock = 1;
    } else if (clock_ms - s->clock_ms < 0x80000000U) {
        dt = clock_ms - s->clock_ms;
        s->clock_ms = clock_ms;
    }
    if (dt > LE_MAX_STEP_MS)
        dt = LE_MAX_STEP_MS;
    s->step_ms = dt;

    s->onset_env = le_release(s->onset_env, dt, 255U, LE_KICK_RELEASE_MS);
    s->snare_env = le_release(s->snare_env, dt, 255U, LE_SNARE_RELEASE_MS);
    s->hat_env = le_release(s->hat_env, dt, 255U, LE_HAT_RELEASE_MS);
    s->shove = le_release(s->shove, dt, LE_SHOVE_MAX, LE_SHOVE_RELEASE_MS);
    s->kick_ripple_ms += dt;
    if (s->kick_ripple_ms > LE_RIPPLE_KICK_MS)
        s->kick_ripple_ms = LE_RIPPLE_KICK_MS;
    s->snare_ripple_ms += dt;
    if (s->snare_ripple_ms > LE_RIPPLE_SNARE_MS)
        s->snare_ripple_ms = LE_RIPPLE_SNARE_MS;
    s->since_reverse_ms += dt;
    if (s->since_reverse_ms > LE_REVERSE_MIN_MS)
        s->since_reverse_ms = LE_REVERSE_MIN_MS;
    s->since_kick_ms += dt;
    if (s->since_kick_ms > LE_MAX_STEP_MS)
        s->since_kick_ms = LE_MAX_STEP_MS;

    if (new_frame) {
        unsigned int events = f->events;
        unsigned int rose = s->have_frame ? events & ~s->last_events : 0U;
        unsigned int kick;
        unsigned int snare;
        unsigned int hat;
        unsigned int phase = f->beat_phase & 0xFFFFU;

        if (!s->have_frame) {
            s->last_onset = f->onset_low;
            s->last_mid = f->onset_mid;
            s->last_high = f->onset_high;
            s->last_phase = phase;
        }
        kick = le_hit(f->onset_low, s->last_onset,
                      (rose & LE_MUSIC_EVENT_KICK) != 0U);
        snare = le_hit(f->onset_mid, s->last_mid,
                       (rose & LE_MUSIC_EVENT_SNARE) != 0U);
        hat = le_hit(f->onset_high, s->last_high,
                     (rose & LE_MUSIC_EVENT_HIGH) != 0U);
        /* A tracked beat drives the ring even when its kick is buried in
           the mix: the beat phase wrapped and no kick landed with it. */
        if (kick == 0U && tempo && s->last_phase > phase &&
            s->last_phase - phase > 0x8000U &&
            s->since_kick_ms >= LE_BEAT_FILL_MS) {
            kick = 120U + f->beat_strength / 3U;
            if (kick > 200U)
                kick = 200U;
        }
        if (kick > 0U) {
            s->since_kick_ms = 0U;
            if (kick > s->onset_env)
                s->onset_env = kick;
            if (kick * LE_SHOVE_MAX / 255U > s->shove)
                s->shove = kick * LE_SHOVE_MAX / 255U;
            /* Each bloom opens five pixels on from the last one. */
            s->bloom_origin = (s->bloom_origin + 5U) % LE_LED_PIXELS;
            s->kick_ripple_ms = 0U;
            s->kick_ripple_level = kick;
        }
        if (snare > 0U) {
            if (snare > s->snare_env)
                s->snare_env = snare;
            s->snare_ripple_ms = 0U;
            s->snare_ripple_level = snare;
            if (s->since_reverse_ms >= LE_REVERSE_MIN_MS) {
                s->chase_reverse = !s->chase_reverse;
                s->since_reverse_ms = 0U;
            }
        }
        if (hat > s->hat_env)
            s->hat_env = hat;
        s->last_onset = f->onset_low;
        s->last_mid = f->onset_mid;
        s->last_high = f->onset_high;
        s->last_events = events;
        s->last_phase = phase;
        s->last_seq = f->seq;
        s->last_frame_ms = f->timestamp_ms;
        s->have_frame = 1;
    }

    if (tempo) {
        unsigned int bpm = f->bpm_x100;

        while (bpm < LE_BPM_FOLD_LOW)
            bpm *= 2U;
        while (bpm > LE_BPM_FOLD_HIGH)
            bpm /= 2U;
        /* px/beat * beats/ms, in 1/65536 px. */
        speed = bpm * LE_PX_PER_BEAT * 64U / 5859U;
    } else {
        speed = LE_FREE_SPEED + f->loudness_fast * LE_FREE_SPEED_LOUD / 255U;
    }
    step = dt * (speed * (256U + s->shove) / 256U);
    s->motion_q16 = (s->motion_q16 + step) % LE_MOTION_WRAP;
    if (s->chase_reverse)
        s->chase_q16 = (s->chase_q16 + LE_MOTION_WRAP -
                        step % LE_MOTION_WRAP) % LE_MOTION_WRAP;
    else
        s->chase_q16 = (s->chase_q16 + step) % LE_MOTION_WRAP;
}

/* ------------------------------- grammars ------------------------------- */

/* Resting brightness of a grammar's body; hits add on top of it.  Quiet
   passages dim the whole look instead of leaving a bright idle ring. */
static unsigned int le_body_level(const struct le_music_features *f)
{
    unsigned int level = 56U + f->loudness_fast / 4U;
    unsigned int gate = f->loudness_fast * 6U;

    return gate < 255U ? le_mul255(level, gate) : level;
}

static unsigned int le_punch(unsigned int body, unsigned int env)
{
    unsigned int level = body + env * (255U - body) / 255U;

    return level > 255U ? 255U : level;
}

/* A soft dot: full within core, fading linearly to nothing at half (1/256
   px). */
static void le_dot(struct led_rgb out[LE_LED_PIXELS], unsigned int pos8,
                   unsigned int half, struct led_rgb colour,
                   unsigned int level)
{
    unsigned int core = half > 256U ? half - 256U : 0U;
    unsigned int i;

    for (i = 0U; i < LE_LED_PIXELS; i++) {
        unsigned int d = le_distance8(i, pos8);

        if (d >= half)
            continue;
        le_add(&out[i], colour,
               d <= core ? level
                         : le_mul255(level, (half - d) * 255U / (half - core)));
    }
}

/* Comet: a bright head with a fading tail chasing round the ring.  A kick
   whitens the head and stretches the tail, a snare fires a spark opposite. */
static void le_render_ribbon(struct led_rgb out[LE_LED_PIXELS],
                             const struct le_music_features *f,
                             const struct le_music_render_state *state,
                             const struct le_music_palette *pal)
{
    unsigned int head = le_pos8(state->motion_q16, 0U);
    unsigned int kick = state->onset_env;
    unsigned int tail = 768U + kick * 2U;            /* 3..5 px */
    unsigned int level = le_punch(le_body_level(f) + 40U, kick);
    struct led_rgb lead = le_lerp(pal->primary, pal->accent, kick * 3U / 4U);
    unsigned int i;

    for (i = 0U; i < LE_LED_PIXELS; i++) {
        /* Distance behind the head, 0..RING8-1. */
        unsigned int behind = (head + LE_RING8 - i * 256U) % LE_RING8;
        unsigned int ahead = LE_RING8 - behind;

        if (behind < tail) {
            unsigned int frac = (tail - behind) * 255U / tail;
            struct led_rgb colour = le_lerp(pal->secondary, lead, frac);

            le_add(&out[i], colour, le_mul255(le_mul255(frac, frac), level));
        } else if (ahead < 256U) {
            le_add(&out[i], lead, le_mul255(256U - ahead - 1U, level));
        }
    }
    if (state->snare_env > 0U)
        le_dot(out, (head + 6U * 256U) % LE_RING8, 300U, pal->secondary,
               state->snare_env);
}

/* Propeller: two opposite blades turning together.  They swell and flare on
   a kick; a snare tips them with the accent. */
static void le_render_twin_arcs(struct led_rgb out[LE_LED_PIXELS],
                                const struct le_music_features *f,
                                const struct le_music_render_state *state,
                                const struct le_music_palette *pal)
{
    unsigned int kick = state->onset_env;
    unsigned int a = le_pos8(state->motion_q16, 0U);
    unsigned int b = (a + 6U * 256U) % LE_RING8;
    unsigned int half = 300U + kick * 3U / 2U;       /* 1.2..2.7 px */
    unsigned int level = le_punch(le_body_level(f), kick);

    le_dot(out, a, half, pal->primary, level);
    le_dot(out, b, half, pal->secondary, level);
    if (state->snare_env > 0U) {
        le_dot(out, a, 200U, pal->accent, state->snare_env);
        le_dot(out, b, 200U, pal->accent, state->snare_env);
    }
}

/* Counter-rotation: two dots circle in opposite directions and flare where
   they cross.  A kick swells both, a hat glints between them. */
static void le_render_orbit(struct led_rgb out[LE_LED_PIXELS],
                            const struct le_music_features *f,
                            const struct le_music_render_state *state,
                            const struct le_music_palette *pal)
{
    unsigned int kick = state->onset_env;
    unsigned int a = le_pos8(state->motion_q16, 0U);
    unsigned int b = (LE_RING8 - a) % LE_RING8;
    unsigned int half = 330U + kick;                 /* 1.3..2.3 px */
    unsigned int level = le_punch(le_body_level(f) + 20U, kick);

    le_dot(out, a, half, pal->primary, level);
    le_dot(out, b, half, pal->secondary, level);
    if (state->hat_env > 0U)
        le_dot(out, (a + 3U * 256U) % LE_RING8, 200U, pal->accent,
               state->hat_env * 2U / 3U);
}

static void le_ripple(struct led_rgb out[LE_LED_PIXELS], unsigned int origin8,
                      unsigned int age, unsigned int life, unsigned int reach,
                      struct led_rgb from, struct led_rgb to,
                      unsigned int level)
{
    unsigned int radius;
    unsigned int fade;
    struct led_rgb colour;

    if (age >= life)
        return;
    radius = age * reach / life;
    fade = (life - age) * 255U / life;
    colour = le_lerp(from, to, 255U - fade);
    level = le_mul255(level, fade);
    if (radius < 128U) {
        le_dot(out, origin8, 330U, colour, level);
        return;
    }
    le_dot(out, (origin8 + radius) % LE_RING8, 330U, colour, level);
    le_dot(out, (origin8 + LE_RING8 - radius) % LE_RING8, 330U, colour,
           level);
}

/* Bloom: every kick opens a ripple that runs both ways round the ring from a
   point that hops on each hit; a snare answers from the far side.  A faint
   pilot dot keeps turning between hits. */
static void le_render_split_pulse(struct led_rgb out[LE_LED_PIXELS],
                                  const struct le_music_features *f,
                                  const struct le_music_render_state *state,
                                  const struct le_music_palette *pal)
{
    unsigned int origin = state->bloom_origin * 256U;

    le_dot(out, le_pos8(state->motion_q16, 0U), 300U, pal->secondary,
           le_body_level(f) / 2U);
    le_ripple(out, origin, state->kick_ripple_ms, LE_RIPPLE_KICK_MS,
              5U * 256U + 128U, pal->accent, pal->primary,
              le_punch(120U, state->kick_ripple_level));
    le_ripple(out, (origin + 6U * 256U) % LE_RING8, state->snare_ripple_ms,
              LE_RIPPLE_SNARE_MS, 3U * 256U, pal->secondary, pal->secondary,
              le_punch(60U, state->snare_ripple_level));
}

/* Mirrored meter: a bar grows both ways from an axis that turns with the
   ring.  It rests as a dot and slams out on a kick; a snare lights the
   tips. */
static void le_render_classic_mirror(struct led_rgb out[LE_LED_PIXELS],
                                     const struct le_music_features *f,
                                     const struct le_music_render_state *state,
                                     const struct le_music_palette *pal)
{
    unsigned int axis = le_pos8(state->motion_q16, 0U);
    unsigned int kick = state->onset_env;
    /* Half-length under a pixel at rest, up to 4.5 px on a kick. */
    unsigned int reach = 160U + f->loudness_fast / 3U + kick * 7U / 2U;
    unsigned int level = le_punch(le_body_level(f) + 20U, kick);
    unsigned int i;

    if (reach > 1152U)
        reach = 1152U;
    for (i = 0U; i < LE_LED_PIXELS; i++) {
        unsigned int d = le_distance8(i, axis);
        unsigned int cover;

        if (d >= reach + 128U)
            continue;
        cover = d + 128U <= reach ? 255U : (reach + 128U - d) * 255U / 256U;
        le_add(&out[i], le_lerp(pal->primary, pal->secondary,
                                d * 255U / 1536U),
               le_mul255(cover, level));
        if (state->snare_env > 0U && d + 256U > reach)
            le_add(&out[i], pal->accent,
                   le_mul255(cover, state->snare_env * 2U / 3U));
    }
}

/* Chase: three dots a third of the ring apart running round together.  A
   kick flares them, a snare throws the chase into reverse. */
static void le_render_ember(struct led_rgb out[LE_LED_PIXELS],
                            const struct le_music_features *f,
                            const struct le_music_render_state *state,
                            const struct le_music_palette *pal)
{
    unsigned int kick = state->onset_env;
    unsigned int at = le_pos8(state->chase_q16, 0U);
    unsigned int half = 280U + kick / 2U;            /* 1.1..1.6 px */
    unsigned int level = le_punch(le_body_level(f) + 10U, kick);

    le_dot(out, at, half, pal->primary, level);
    le_dot(out, (at + 4U * 256U) % LE_RING8, half, pal->secondary, level);
    le_dot(out, (at + 8U * 256U) % LE_RING8, half,
           le_lerp(pal->primary, pal->accent, state->hat_env), level);
}

static void le_render_grammar(struct led_rgb out[LE_LED_PIXELS],
                              enum le_music_grammar grammar,
                              const struct le_music_features *f,
                              const struct le_music_render_state *state,
                              const struct le_music_palette *pal)
{
    switch (grammar) {
    case LE_GRAMMAR_RIBBON:
        le_render_ribbon(out, f, state, pal);
        break;
    case LE_GRAMMAR_TWIN_ARCS:
        le_render_twin_arcs(out, f, state, pal);
        break;
    case LE_GRAMMAR_ORBIT:
        le_render_orbit(out, f, state, pal);
        break;
    case LE_GRAMMAR_SPLIT_PULSE:
        le_render_split_pulse(out, f, state, pal);
        break;
    case LE_GRAMMAR_CLASSIC_MIRROR:
        le_render_classic_mirror(out, f, state, pal);
        break;
    case LE_GRAMMAR_EMBER:
        le_render_ember(out, f, state, pal);
        break;
    default:
        break;
    }
}

/* ------------------------------ transitions ----------------------------- */

static void le_render_effect(struct led_rgb out[LE_LED_PIXELS],
                             const struct le_music_scene *scene,
                             struct led_rgb primary,
                             struct led_rgb accent)
{
    unsigned int age = scene->effect_age_ms;
    unsigned int center = scene->effect_center % LE_LED_PIXELS;
    unsigned int i;

    switch (scene->effect) {
    case LE_EFFECT_INHALE_CUT_BLOOM:
        /* 1. contract, 2. dark cut, 3. one near-white lead, 4. bloom. */
        if (age < 500U) {
            unsigned int factor = (500U - age) * 255U / 500U;
            for (i = 0U; i < LE_LED_PIXELS; i++) {
                out[i].r = le_mul255(out[i].r, factor);
                out[i].g = le_mul255(out[i].g, factor);
                out[i].b = le_mul255(out[i].b, factor);
            }
        } else if (age < 700U) {
            for (i = 0U; i < LE_LED_PIXELS; i++)
                out[i] = (struct led_rgb){0U, 0U, 0U};
        } else if (age < 950U) {
            for (i = 0U; i < LE_LED_PIXELS; i++)
                out[i] = (struct led_rgb){0U, 0U, 0U};
            le_set(&out[center], accent, 255U);
        } else {
            unsigned int factor = (age - 950U) * 255U / 550U;
            if (factor > 255U)
                factor = 255U;
            for (i = 0U; i < LE_LED_PIXELS; i++) {
                out[i].r = le_mul255(out[i].r, factor);
                out[i].g = le_mul255(out[i].g, factor);
                out[i].b = le_mul255(out[i].b, factor);
            }
        }
        break;
    case LE_EFFECT_WHITE_APERTURE: {
        unsigned int offset = age * 6U / 900U;
        unsigned int high = age < 300U ? 255U : 120U;
        le_set(&out[(center + offset) % LE_LED_PIXELS], accent, high);
        le_set(&out[(center + 6U + LE_LED_PIXELS - offset) % LE_LED_PIXELS],
               accent, high);
        break;
    }
    case LE_EFFECT_KNIFE_SWEEP: {
        unsigned int pos = age * LE_LED_PIXELS / 800U;
        unsigned int high = age < 200U ? 255U : 90U;
        le_set(&out[pos % LE_LED_PIXELS], accent, high);
        break;
    }
    case LE_EFFECT_SHOCK_RING:
        if (age < 150U) {
            le_set(&out[center], accent, 255U);
            le_set(&out[(center + 6U) % LE_LED_PIXELS], accent, 255U);
        } else {
            unsigned int spread = (age - 150U) * 4U / 550U + 1U;
            for (i = 0U; i < LE_LED_PIXELS; i++) {
                if (le_distance(i, center) <= spread)
                    le_add(&out[i], primary, 180U);
            }
        }
        break;
    default:
        break;
    }
}

/* -------------------------------- entry --------------------------------- */

void le_music_render(const struct le_music_scene *scene,
                     const struct le_music_features *features,
                     struct le_music_render_state *state,
                     struct led_rgb out[LE_LED_PIXELS])
{
    le_music_render_at(scene, features, state, features->timestamp_ms, out);
}

void le_music_render_at(const struct le_music_scene *scene,
                        const struct le_music_features *features,
                        struct le_music_render_state *state,
                        unsigned int clock_ms,
                        struct led_rgb out[LE_LED_PIXELS])
{
    struct led_rgb primary;
    struct led_rgb accent;
    unsigned int blend = scene->crossfade;
    unsigned int i;

    for (i = 0U; i < LE_LED_PIXELS; i++)
        out[i] = (struct led_rgb){0U, 0U, 0U};

    le_render_advance(state, features, clock_ms);
    le_render_grammar(out, scene->grammar, features, state, &scene->palette);
    /* A scene change dissolves from one look into the next. */
    if (blend > 0U) {
        struct led_rgb next[LE_LED_PIXELS];

        for (i = 0U; i < LE_LED_PIXELS; i++)
            next[i] = (struct led_rgb){0U, 0U, 0U};
        le_render_grammar(next, scene->next_grammar, features, state,
                          &scene->next_palette);
        for (i = 0U; i < LE_LED_PIXELS; i++)
            out[i] = le_lerp(out[i], next[i], blend);
    }

    primary = le_lerp(scene->palette.primary, scene->next_palette.primary,
                      blend);
    accent = le_lerp(scene->palette.accent, scene->next_palette.accent, blend);
    if (scene->effect != LE_EFFECT_NONE)
        le_render_effect(out, scene, primary, accent);
}

/* ---- Calm music looks ------------------------------------------------- */

static const struct led_rgb calm_default[2] = {
    {255, 138, 60}, {255, 86, 118}
};

void le_calm_init(struct le_calm_state *state)
{
    memset(state, 0, sizeof(*state));
    memcpy(state->to, calm_default, sizeof(calm_default));
    state->to_count = 2;
    memcpy(state->from, calm_default, sizeof(calm_default));
    state->from_count = 2;
    state->blob[1] = 0.4;
    state->blob[2] = 0.7;
    state->ripple_age[0] = state->ripple_age[1] = state->ripple_age[2] = -1.0;
    state->ripple_next_at = 0.875;     /* front of the ring first */
    state->last_spawn = -1.0;
}

void le_calm_reset_level(struct le_calm_state *state)
{
    state->level = 0.0;
    state->pulse = 0.0;
    state->have_average = 0;
    state->presence = 0.0;
    state->have_last = 0;
    state->surge = 0.0;
    state->last_beat = 0.0;
}

static double calm_wrap(double x)
{
    x -= (double)(long)x;
    if (x < 0.0)
        x += 1.0;
    return x;
}

static double calm_smooth(double t)
{
    if (t <= 0.0)
        return 0.0;
    if (t >= 1.0)
        return 1.0;
    return t * t * (3.0 - 2.0 * t);
}

/* Hue in degrees, saturation and value 0..1. */
static void calm_to_hsv(const struct led_rgb *c, double *h, double *s,
                        double *v)
{
    double r = c->r / 255.0, g = c->g / 255.0, b = c->b / 255.0;
    double mx = r > g ? (r > b ? r : b) : (g > b ? g : b);
    double mn = r < g ? (r < b ? r : b) : (g < b ? g : b);
    double d = mx - mn;

    *v = mx;
    *s = mx > 0.0 ? d / mx : 0.0;
    if (d <= 0.0)
        *h = 0.0;
    else if (mx == r)
        *h = 60.0 * ((g - b) / d);
    else if (mx == g)
        *h = 60.0 * ((b - r) / d + 2.0);
    else
        *h = 60.0 * ((r - g) / d + 4.0);
    if (*h < 0.0)
        *h += 360.0;
}

static struct led_rgb calm_from_hsv(double h, double s, double v)
{
    double c = v * s, hp = h / 60.0, x, r = 0, g = 0, b = 0, m;
    double f = hp - 2.0 * (double)(long)(hp / 2.0);   /* hp mod 2 */
    struct led_rgb out;

    x = c * (1.0 - (f > 1.0 ? f - 1.0 : 1.0 - f));
    if (hp < 1.0) { r = c; g = x; }
    else if (hp < 2.0) { r = x; g = c; }
    else if (hp < 3.0) { g = c; b = x; }
    else if (hp < 4.0) { g = x; b = c; }
    else if (hp < 5.0) { r = x; b = c; }
    else { r = c; b = x; }
    m = v - c;
    out.r = (unsigned int)((r + m) * 255.0 + 0.5);
    out.g = (unsigned int)((g + m) * 255.0 + 0.5);
    out.b = (unsigned int)((b + m) * 255.0 + 0.5);
    return out;
}

unsigned int le_calm_prepare_palette(const struct led_rgb *in,
                                     unsigned int count,
                                     struct led_rgb out[LE_CALM_MAX_COLOURS])
{
    double hues[LE_CALM_MAX_COLOURS];
    unsigned int n = 0, i, k, greys = 0;

    for (i = 0; i < count && n < LE_CALM_MAX_COLOURS; i++) {
        double h, s, v;
        int duplicate = 0;

        calm_to_hsv(&in[i], &h, &s, &v);
        if (s < 0.18 || v < 0.08) {
            greys++;
            continue;
        }
        for (k = 0; k < n; k++) {
            double dh = h > hues[k] ? h - hues[k] : hues[k] - h;
            if (dh > 180.0)
                dh = 360.0 - dh;
            if (dh < 20.0)
                duplicate = 1;
        }
        if (duplicate)
            continue;
        s *= 1.25;
        if (s < 0.45)
            s = 0.45;
        if (s > 1.0)
            s = 1.0;
        hues[n] = h;
        out[n++] = calm_from_hsv(h, s, 1.0);
    }
    /* All grey or black art: a soft warm white rather than nothing. */
    if (!n && greys) {
        out[0] = (struct led_rgb){255, 176, 112};
        n = 1;
    }
    return n;
}

/* Colour at x (turns) round a closed loop through the palette. */
static void calm_sample(const struct led_rgb *p, unsigned int n, double x,
                        double rgb[3])
{
    double f, t;
    unsigned int i;
    const struct led_rgb *a, *b;

    if (!n) {
        rgb[0] = rgb[1] = rgb[2] = 0.0;
        return;
    }
    f = calm_wrap(x) * n;
    i = (unsigned int)f;
    if (i >= n)
        i = n - 1;
    t = calm_smooth(f - i);
    a = &p[i];
    b = &p[(i + 1) % n];
    rgb[0] = a->r + (b->r - (double)a->r) * t;
    rgb[1] = a->g + (b->g - (double)a->g) * t;
    rgb[2] = a->b + (b->b - (double)a->b) * t;
}

static void calm_colour(const struct le_calm_state *state, double fade,
                        double x, double rgb[3])
{
    double to[3];
    int k;

    /* A zeroed state (never initialised) shows the default palette. */
    if (state->to_count)
        calm_sample(state->to, state->to_count, x, to);
    else
        calm_sample(calm_default, 2, x, to);
    if (fade >= 1.0 || !state->from_count) {
        memcpy(rgb, to, sizeof(to));
        return;
    }
    calm_sample(state->from, state->from_count, x, rgb);
    for (k = 0; k < 3; k++)
        rgb[k] += (to[k] - rgb[k]) * fade;
}

static double calm_fade(const struct le_calm_state *state, double now)
{
    if (!state->fading)
        return 1.0;
    return calm_smooth((now - state->fade_started) / LE_CALM_FADE_SECONDS);
}

void le_calm_set_palette(struct le_calm_state *state,
                         const struct led_rgb *colours, unsigned int count,
                         double now)
{
    double fade = calm_fade(state, now);
    unsigned int i, n = state->to_count;

    if (!count) {
        colours = calm_default;
        count = 2;
    }
    if (count > LE_CALM_MAX_COLOURS)
        count = LE_CALM_MAX_COLOURS;
    if (count == state->to_count && !state->fading &&
        !memcmp(colours, state->to, count * sizeof(*colours)))
        return;
    /* Start from what is showing now, even mid-fade: sample the current
       blend at the old palette's own stops so its look is kept. */
    if (n < 1)
        n = 1;
    for (i = 0; i < n && i < LE_CALM_MAX_COLOURS; i++) {
        double rgb[3];
        calm_colour(state, fade, (double)i / n, rgb);
        state->from[i] = (struct led_rgb){(unsigned int)(rgb[0] + 0.5),
                                          (unsigned int)(rgb[1] + 0.5),
                                          (unsigned int)(rgb[2] + 0.5)};
    }
    state->from_count = i;
    memcpy(state->to, colours, count * sizeof(*colours));
    state->to_count = count;
    state->fade_started = now;
    state->fading = 1;
}

static void calm_put(struct led_rgb *px, const double rgb[3], double a)
{
    double v[3];
    int k;

    if (a < 0.0)
        a = 0.0;
    if (a > 1.0)
        a = 1.0;
    for (k = 0; k < 3; k++) {
        v[k] = rgb[k] * a + 0.5;
        if (v[k] > 255.0)
            v[k] = 255.0;
    }
    px->r = (unsigned int)v[0];
    px->g = (unsigned int)v[1];
    px->b = (unsigned int)v[2];
}

/* First-order follower: moves value toward target over about tau. */
static double calm_follow(double value, double target, double tau, double dt)
{
    return value + (target - value) * (dt / (tau + dt));
}

void le_calm_set_bands(struct le_calm_state *state, double low, double mid,
                       double high)
{
    double v[3] = {low, mid, high};
    int k;

    for (k = 0; k < 3; k++)
        state->band_in[k] = v[k] < 0.0 ? 0.0 : v[k] > 1.0 ? 1.0 : v[k];
}

/* The band input at position p (0 = lowest, 1 = highest), between the
   three bands, relative to its recent average so every segment moves. */
static double calm_band_at(const struct le_calm_state *state, double p)
{
    double in, avg, lift;
    int lo;
    double t;

    if (p <= 0.0)
        p = 0.0;
    if (p >= 1.0)
        p = 1.0;
    lo = p < 0.5 ? 0 : 1;
    t = (p - 0.5 * lo) * 2.0;
    in = state->band_in[lo] + (state->band_in[lo + 1] - state->band_in[lo]) * t;
    avg = state->band_avg[lo] + (state->band_avg[lo + 1] - state->band_avg[lo]) * t;
    /* Above the band's own average is a hit; well above it, a full one. */
    lift = (in - avg * 0.8) / (avg * 1.2 + 0.08);
    return lift < 0.0 ? 0.0 : lift > 1.0 ? 1.0 : lift;
}

/* Bands look for one pixel at ring position x (turns). */
static void calm_bands_pixel(const struct le_calm_state *state, double fade,
                             double x, double rgb[3])
{
    unsigned int n = state->to_count ? state->to_count : 2U, s, s2;
    double pos = calm_wrap(x + state->phase) * n, frac, w2, lvl, c[3], c2[3];
    int k;

    if (n > LE_CALM_MAX_COLOURS)
        n = LE_CALM_MAX_COLOURS;
    s = (unsigned int)pos;
    if (s >= n)
        s = n - 1U;
    frac = pos - (double)s;
    /* Soft edges: the last fifth of a segment blends into the next. */
    s2 = (s + 1U) % n;
    w2 = frac > 0.8 ? (frac - 0.8) / 0.2 : 0.0;
    w2 = w2 * w2 * (3.0 - 2.0 * w2);
    calm_colour(state, fade, (double)s / n, c);    /* the palette's own stops */
    calm_colour(state, fade, (double)s2 / n, c2);
    lvl = state->seg[s] * (1.0 - w2) + state->seg[s2] * w2;
    for (k = 0; k < 3; k++)
        rgb[k] = (c[k] * (1.0 - w2) + c2[k] * w2) *
                 (LE_CALM_SEG_FLOOR + (1.0 - LE_CALM_SEG_FLOOR) * lvl);
}

/* Add the beat ripples at ring position x to rgb.  Each ripple is two
   fronts running both ways from its origin, a palette colour from the far
   side of the current one, eased in over 80 ms and faded over its life.
   The light is scaled against the ring's level a, so a ripple stays a
   travelling highlight rather than a flash. */
static void calm_ripples(const struct le_calm_state *state, double fade,
                         double x, double a, double rgb[3])
{
    unsigned int k;

    for (k = 0; k < LE_CALM_RIPPLES; k++) {
        double age = state->ripple_age[k], d, front, q, w, life, c[3];
        int side, j;

        if (age < 0.0 || state->ripple_strength[k] <= 0.0)
            continue;
        life = 1.0 - age / LE_CALM_RIPPLE_LIFE;
        if (life <= 0.0)
            continue;
        w = life * life * state->ripple_strength[k] * LE_CALM_RIPPLE_GAIN;
        if (age < 0.08)
            w *= age / 0.08;
        front = age * LE_CALM_RIPPLE_SPEED;
        if (front > 0.5)
            continue;
        calm_colour(state, fade, state->ripple_at[k] + 0.5 + state->nudge, c);
        for (side = -1; side <= 1; side += 2) {
            double at = calm_wrap(state->ripple_at[k] + side * front);

            d = x - at;
            if (d < 0.0)
                d = -d;
            if (d > 0.5)
                d = 1.0 - d;
            q = d * LE_LED_PIXELS / 1.1;       /* about a pixel wide */
            q = 1.0 / (1.0 + q * q);
            /* Fronts meeting on the far side do not add up to a flash. */
            q *= front < 0.02 ? 0.5 : 1.0;
            if (a > 0.0)
                for (j = 0; j < 3; j++)
                    rgb[j] += c[j] * w * q / (a < 0.4 ? 0.4 : a) * 0.6;
        }
    }
}

void le_calm_render(struct le_calm_state *state, enum le_calm_look look,
                    double loudness, double beat, double now,
                    struct led_rgb out[LE_LED_PIXELS])
{
    static const double blob_speed[3] = {0.031, -0.022, 0.017};
    double dt = state->have_last ? now - state->last : 0.0;
    double fade, a, target, speed, glow;
    unsigned int i;
    int k;

    if (dt < 0.0)
        dt = 0.0;
    if (dt > 0.25)
        dt = 0.25;
    state->last = now;
    state->have_last = 1;
    if (beat < 0.0)
        beat = 0.0;
    if (beat > 1.0)
        beat = 1.0;

    if (loudness < 0.0) {
        target = 0.0;
    } else {
        if (loudness > 1.0)
            loudness = 1.0;
        if (!state->have_average) {
            state->average = loudness;
            state->have_average = 1;
        }
        state->average = calm_follow(state->average, loudness,
                                     LE_CALM_AVERAGE_SECONDS, dt);
        /* Relative to the song's own level, so a loud master still breathes;
           a little of the absolute level keeps quiet songs gentler. */
        target = 0.40 + 0.30 * state->average +
                 1.6 * (loudness - state->average);
        if (target < 0.0)
            target = 0.0;
        if (target > 1.0)
            target = 1.0;
    }
    state->level = calm_follow(state->level, target,
                               target > state->level ? LE_CALM_RISE_SECONDS
                                                     : LE_CALM_FALL_SECONDS,
                               dt);
    state->pulse = calm_follow(state->pulse, beat,
                               beat > state->pulse ? LE_CALM_PULSE_RISE_SECONDS
                                                   : LE_CALM_PULSE_FALL_SECONDS,
                               dt);
    /* A beat's onset (a clear rise in the beat input) starts a ripple,
       surges the rotation and nudges the colours.  A zeroed state has no
       ripples in use: age 0 with strength 0 shows nothing. */
    if (loudness >= 0.0 && beat > 0.35 && beat > state->last_beat + 0.2 &&
        (state->last_spawn < 0.0 ||
         now - state->last_spawn >= LE_CALM_BEAT_GAP_SECONDS)) {
        unsigned int slot = 0, j;

        for (j = 1; j < LE_CALM_RIPPLES; j++)
            if (state->ripple_age[j] < 0.0 ||
                state->ripple_age[j] > state->ripple_age[slot])
                slot = j;
        state->ripple_age[slot] = 0.0;
        state->ripple_at[slot] = state->ripple_next_at;
        state->ripple_strength[slot] = beat;
        /* The next one starts a golden-ratio step round the ring. */
        state->ripple_next_at = calm_wrap(state->ripple_next_at + 0.618);
        state->surge += LE_CALM_SURGE * beat;
        state->nudge_target += LE_CALM_NUDGE * beat;
        state->last_spawn = now;
    }
    state->last_beat = beat;
    for (k = 0; k < LE_CALM_RIPPLES; k++)
        if (state->ripple_age[k] >= 0.0) {
            state->ripple_age[k] += dt;
            if (state->ripple_age[k] > LE_CALM_RIPPLE_LIFE)
                state->ripple_age[k] = -1.0;
        }
    state->surge = calm_follow(state->surge, 0.0, LE_CALM_SURGE_SECONDS, dt);
    state->nudge = calm_follow(state->nudge, state->nudge_target,
                               LE_CALM_NUDGE_SECONDS, dt);
    if (state->nudge_target > 1.0 && state->nudge > 1.0) {
        state->nudge_target -= 1.0;
        state->nudge -= 1.0;
    }
    speed = 1.0 / 20.0 + state->level / 8.0 + state->pulse / 6.0 +
            state->surge;
    if (look == LE_CALM_BANDS) {
        unsigned int n = state->to_count ? state->to_count : 2U, j;

        if (n > LE_CALM_MAX_COLOURS)
            n = LE_CALM_MAX_COLOURS;
        for (k = 0; k < 3; k++)
            state->band_avg[k] = calm_follow(state->band_avg[k],
                                             state->band_in[k],
                                             LE_CALM_AVERAGE_SECONDS / 3.0, dt);
        for (j = 0; j < n; j++) {
            double hit = loudness < 0.0 ? 0.0
                : calm_band_at(state, n > 1U ? (double)j / (n - 1U) : 0.5);

            state->seg[j] = calm_follow(state->seg[j], hit,
                                        hit > state->seg[j]
                                            ? LE_CALM_SEG_ATTACK_SECONDS
                                            : LE_CALM_SEG_DECAY_SECONDS, dt);
        }
        /* The pattern turns slowly, a little quicker when the song is
           loud; beats do not jolt it. */
        speed = (1.0 + state->level) / LE_CALM_SEG_TURN_SECONDS;
    }
    state->phase = calm_wrap(state->phase + dt * speed);
    for (k = 0; k < 3; k++)
        state->blob[k] = calm_wrap(state->blob[k] + blob_speed[k] * dt *
                                   (1.5 + 4.0 * state->level +
                                    3.0 * state->pulse + 12.0 * state->surge));
    fade = calm_fade(state, now);
    if (fade >= 1.0)
        state->fading = 0;
    state->presence += dt / LE_CALM_FADE_IN_SECONDS;
    if (state->presence > 1.0)
        state->presence = 1.0;
    /* In Bands the segments carry the beats; the whole ring only follows
       loudness. */
    glow = look == LE_CALM_BANDS
         ? 0.65 + 0.35 * state->level
         : state->level * (1.0 - LE_CALM_PULSE_DEPTH * 0.5) +
           state->pulse * LE_CALM_PULSE_DEPTH;
    if (glow > 1.0)
        glow = 1.0;
    a = loudness < 0.0 ? state->level
                       : LE_CALM_FLOOR + (1.0 - LE_CALM_FLOOR) * glow;
    a *= calm_smooth(state->presence);

    for (i = 0; i < LE_LED_PIXELS; i++) {
        double x = (double)i / LE_LED_PIXELS, rgb[3];

        if (look == LE_CALM_BANDS) {
            calm_bands_pixel(state, fade, x, rgb);
            calm_put(&out[i], rgb, a);
        } else if (look == LE_CALM_BREATHE) {
            calm_colour(state, fade, state->phase * 0.6 + state->nudge, rgb);
            calm_ripples(state, fade, x, a, rgb);
            calm_put(&out[i], rgb, a);
        } else if (look == LE_CALM_DRIFT) {
            double w = 1.0 + 1.2 * state->level + 0.8 * state->pulse, acc[3];

            calm_colour(state, fade, 0.0, rgb);
            for (k = 0; k < 3; k++)
                acc[k] = rgb[k] * 0.18;
            for (k = 0; k < 3; k++) {
                double d = x - state->blob[k], q, wt;
                int j;

                if (d < 0.0)
                    d = -d;
                if (d > 0.5)
                    d = 1.0 - d;
                q = d * LE_LED_PIXELS / w;
                wt = 1.0 / (1.0 + q * q);
                wt *= wt;
                calm_colour(state, fade, (double)k / 3.0 + state->nudge, rgb);
                for (j = 0; j < 3; j++)
                    acc[j] += rgb[j] * wt;
            }
            calm_ripples(state, fade, x, a, acc);
            calm_put(&out[i], acc, a);
        } else {
            /* A gentle swell runs round with the colours, so a one-colour
               album still moves. */
            double s = calm_wrap(x - state->phase * 2.0), wave;

            s = s < 0.5 ? s * 2.0 : (1.0 - s) * 2.0;
            wave = 0.60 + 0.40 * calm_smooth(s);
            calm_colour(state, fade, x + state->phase + state->nudge, rgb);
            for (k = 0; k < 3; k++)
                rgb[k] *= wave;
            calm_ripples(state, fade, x, a, rgb);
            calm_put(&out[i], rgb, a);
        }
    }
}
