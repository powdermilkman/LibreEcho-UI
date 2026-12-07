/*
 * Twelve-pixel music renderer.
 *
 * Turns a director scene plus the current feature frame into a logical
 * 12-pixel RGB frame.  Every grammar shares one interface so the director can
 * crossfade between them.  The ring always turns, at the tempo when one is
 * known; kicks, snares and hats punch brightness and size and shove the
 * rotation.  The palette stays restrained and dark space is preserved: each
 * grammar lights a few pixels and starts from black each frame.
 *
 * The output is a logical frame (brightness is applied later by led_output).
 * Near-white accents use the calibrated named warm/cool points from
 * led_output, never raw 255,255,255.
 */
#ifndef LE_MUSIC_RENDER_H
#define LE_MUSIC_RENDER_H

#include "led_music_director.h"
#include "led_output.h"

struct le_music_render_state {
    /* Motion and hit envelopes, advanced by the render clock so the ring
       keeps moving and hits decay between producer frames. */
    unsigned int clock_ms;             /* last render clock */
    int have_clock;
    unsigned int last_seq;             /* last feature frame seen */
    unsigned int last_frame_ms;
    int have_frame;
    unsigned int motion_q16;           /* ring position, 1 px == 65536 */
    unsigned int chase_q16;            /* same, reversible (chase) */
    int chase_reverse;
    unsigned int since_reverse_ms;
    unsigned int shove;                /* kick speed-up, x/256 */
    unsigned int onset_env;            /* kick envelope 0..255 */
    unsigned int snare_env;
    unsigned int hat_env;
    unsigned int last_onset;           /* last frame onset_low */
    unsigned int last_mid;
    unsigned int last_high;
    unsigned int last_events;          /* last frame event flags */
    unsigned int last_phase;           /* last frame beat phase */
    unsigned int since_kick_ms;        /* time since the last kick or beat */
    unsigned int bloom_origin;         /* pixel the kick ripple opens from */
    unsigned int kick_ripple_ms;       /* ripple ages */
    unsigned int kick_ripple_level;
    unsigned int snare_ripple_ms;
    unsigned int snare_ripple_level;
    unsigned int step_ms;              /* clock advance of this render */
};

void le_music_render_state_reset(struct le_music_render_state *state,
                                 unsigned int session);

/* Render at the frame's own timestamp (one render per frame). */
void le_music_render(const struct le_music_scene *scene,
                     const struct le_music_features *features,
                     struct le_music_render_state *state,
                     struct led_rgb out[LE_LED_PIXELS]);

/*
 * Render at clock_ms, the producer timeline extended by the time since the
 * last accepted frame.  ledd re-renders the last frame every 33 ms; passing
 * the extended clock lets motion and the onset release run between frames.
 * The clock is treated as monotonic: a value behind the last one holds.
 */
void le_music_render_at(const struct le_music_scene *scene,
                        const struct le_music_features *features,
                        struct le_music_render_state *state,
                        unsigned int clock_ms,
                        struct led_rgb out[LE_LED_PIXELS]);

/*
 * Calm music looks (Music style tide, breathe, drift).
 *
 * A quiet alternative to the grammar renderer above: no beat punches, no
 * flashes or effects.  The ring is coloured from a small album palette
 * (Music Assistant's per-track colours, sent over Sendspin) and still follows
 * the music, only gently:
 *   - brightness follows loudness relative to the song's own recent average,
 *     so quiet verses dim and choruses swell (about 0.35 s up, 1.4 s down);
 *   - kicks give a soft pulse that rises in ~0.1 s and fades over ~0.6 s,
 *     capped well below a flash;
 *   - motion speeds up with the music and slows in quiet passages.
 * It never goes below a resting floor while music plays.  A new palette
 * crossfades over LE_CALM_FADE_SECONDS.  Uses no libm.
 */
#define LE_CALM_MAX_COLOURS 4
#define LE_CALM_FADE_SECONDS 3.0
#define LE_CALM_RISE_SECONDS 0.35
#define LE_CALM_FALL_SECONDS 1.4
#define LE_CALM_AVERAGE_SECONDS 6.0
#define LE_CALM_PULSE_RISE_SECONDS 0.10
#define LE_CALM_PULSE_FALL_SECONDS 0.6
#define LE_CALM_PULSE_DEPTH 0.30
#define LE_CALM_FLOOR 0.25
#define LE_CALM_FADE_IN_SECONDS 1.5

enum le_calm_look {
    LE_CALM_TIDE = 0,   /* soft bands of the palette turn slowly round */
    LE_CALM_BREATHE,    /* whole ring one colour, drifting through it */
    LE_CALM_DRIFT,      /* two or three soft lights wander */
    LE_CALM_LOOK_COUNT
};

struct le_calm_state {
    struct led_rgb from[LE_CALM_MAX_COLOURS];
    unsigned int from_count;
    struct led_rgb to[LE_CALM_MAX_COLOURS];
    unsigned int to_count;
    double fade_started;
    int fading;
    double level;                      /* shown loudness 0..1 */
    double average;                    /* song's recent loudness 0..1 */
    double pulse;                      /* soft beat pulse 0..1 */
    int have_average;
    double presence;                   /* fade-in of a new stream 0..1 */
    double phase;                      /* rotation in turns, 0..1 */
    double blob[3];                    /* drift light positions, turns */
    double last;
    int have_last;
};

/* Default warm palette; the colours are kept by a reset. */
void le_calm_init(struct le_calm_state *state);
/* A new stream starts dark and fades in; palette and phase are kept. */
void le_calm_reset_level(struct le_calm_state *state);

/*
 * Turn album colours into ring colours: near-grey and near-black entries are
 * dropped, near-duplicate hues merged, every colour raised to full value and
 * its saturation lifted so pale art still reads as colour on the LEDs.
 * Returns how many were written to out (at most LE_CALM_MAX_COLOURS); 0 when
 * nothing usable was given, in which case out is left alone.
 */
unsigned int le_calm_prepare_palette(const struct led_rgb *in,
                                     unsigned int count,
                                     struct led_rgb out[LE_CALM_MAX_COLOURS]);

/* Start a crossfade to colours (already prepared); count 0 restores the
   default warm palette. */
void le_calm_set_palette(struct le_calm_state *state,
                         const struct led_rgb *colours, unsigned int count,
                         double now);

/* loudness and beat are 0..1; a negative loudness means "no music" and
   the ring fades to dark. */
void le_calm_render(struct le_calm_state *state, enum le_calm_look look,
                    double loudness, double beat, double now,
                    struct led_rgb out[LE_LED_PIXELS]);

#endif /* LE_MUSIC_RENDER_H */
