#ifndef LIBREECHO_EARCON_H
#define LIBREECHO_EARCON_H

/*
 * Voice earcons: the short sounds that tell you what the assistant is doing.
 *
 *   listen    the wake word was heard and the microphone is open
 *   followup  the reply asked a question and the microphone opened again
 *   end       the microphone closed and the request went to Home Assistant
 *   error     the request failed
 *
 * They are synthesised, not recorded, so there is no asset to ship or keep
 * in step, and they are LibreEcho's own: soft struck notes (a sine with a
 * little of the fourth harmonic, like a small marimba bar), not anybody
 * else's product sounds.
 *
 * The rules they are written to:
 *  - Each sound is told apart by contour as well as pitch. listen rises,
 *    end falls, followup is one short lifted note, error is two low notes
 *    that sag. Someone who cannot hear absolute pitch well still hears the
 *    direction, the same rule the button cues already follow.
 *  - The microphone hears the speaker, and only the echo canceller keeps a
 *    cue out of what Home Assistant transcribes, so the sounds that play
 *    while it listens (listen, followup) decay fast: about 150 ms of
 *    sound before the tail is down 30 dB, and silent by 250 ms. end and error play after capture and may ring a
 *    little longer.
 *  - Quiet. The loudest peak is about -16 dBFS before the volume control,
 *    near the old 90 ms wake chirp, so it reads as an acknowledgement and
 *    not an alarm at night.
 *  - Every note starts with a short ramp, so there is no click on the bus.
 *
 * Header-only and static, so audiod, its tests and the preview tool all
 * render exactly the same samples. Output is mono S16 at 48 kHz.
 */

#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define LE_EARCON_RATE 48000
/* Long enough for the longest sound plus its tail. */
#define LE_EARCON_MAX_MS 420
#define LE_EARCON_MAX_FRAMES ((size_t)LE_EARCON_RATE * LE_EARCON_MAX_MS / 1000U)

enum le_earcon_id {
    LE_EARCON_LISTEN = 0,
    LE_EARCON_FOLLOWUP,
    LE_EARCON_END,
    LE_EARCON_ERROR,
    LE_EARCON_COUNT
};

struct le_earcon_note {
    unsigned start_ms;   /* onset from the start of the sound */
    unsigned length_ms;  /* rendered length, the tail is faded inside it */
    double hz;           /* pitch at the onset */
    double glide_hz;     /* pitch it settles at, 0 to stay on hz */
    unsigned glide_ms;   /* time to reach glide_hz */
    double level;        /* peak, 0..1 of full scale */
    double decay_ms;     /* time constant of the exponential decay */
    double overtone;     /* level of the 4th harmonic relative to the note */
};

struct le_earcon {
    const char *name;
    unsigned length_ms;
    unsigned count;
    struct le_earcon_note notes[3];
};

/*
 * Pitches (equal temperament): G5 783.99, C6 1046.50, E6 1318.51,
 * A4 440.00, F4 349.23.
 */
static const struct le_earcon le_earcons[LE_EARCON_COUNT] = {
    /* Up a fourth, the second note a touch brighter: "go ahead". */
    { "listen", 260, 2, {
        { 0, 150, 783.99, 0, 0, 0.13, 38.0, 0.10 },
        { 70, 190, 1046.50, 0, 0, 0.16, 46.0, 0.12 },
    } },
    /* One short note that lifts as it starts, like a raised eyebrow. Lighter
       and shorter than listen, so a follow-up never sounds like a new wake. */
    { "followup", 170, 1, {
        { 0, 170, 1174.66, 1318.51, 28, 0.13, 40.0, 0.08 },
    } },
    /* The listen pair turned over and softer: "got it". */
    { "end", 300, 2, {
        { 0, 160, 1046.50, 0, 0, 0.09, 45.0, 0.10 },
        { 80, 220, 783.99, 0, 0, 0.10, 60.0, 0.08 },
    } },
    /* Two low notes that sag a third, with more overtone so it stays
       audible on a small speaker without being louder. */
    { "error", 420, 2, {
        { 0, 200, 440.00, 0, 0, 0.15, 70.0, 0.22 },
        { 160, 260, 349.23, 335.0, 200, 0.15, 90.0, 0.22 },
    } },
};

static inline int le_earcon_index(const char *name)
{
    int i;

    if (!name)
        return -1;
    for (i = 0; i < LE_EARCON_COUNT; ++i)
        if (!strcmp(name, le_earcons[i].name))
            return i;
    return -1;
}

/*
 * Render one earcon into out (mono S16LE at 48 kHz). Returns the number of
 * frames written, or 0 when the id is unknown or the buffer is too small.
 */
static inline size_t le_earcon_render(int id, int16_t *out, size_t capacity)
{
    const double two_pi = 6.28318530717958647692;
    const struct le_earcon *e;
    size_t frames, i;
    unsigned n;

    if (id < 0 || id >= LE_EARCON_COUNT || !out)
        return 0;
    e = &le_earcons[id];
    frames = (size_t)LE_EARCON_RATE * e->length_ms / 1000U;
    if (frames > capacity)
        return 0;
    for (i = 0; i < frames; ++i) {
        double mix = 0.0;

        for (n = 0; n < e->count; ++n) {
            const struct le_earcon_note *note = &e->notes[n];
            size_t onset = (size_t)LE_EARCON_RATE * note->start_ms / 1000U;
            size_t length = (size_t)LE_EARCON_RATE * note->length_ms / 1000U;
            size_t attack = (size_t)LE_EARCON_RATE * 4U / 1000U;  /* 4 ms */
            size_t release = (size_t)LE_EARCON_RATE * 25U / 1000U; /* 25 ms */
            double t, phase, env;

            if (i < onset || i - onset >= length)
                continue;
            t = (double)(i - onset) / LE_EARCON_RATE;
            /* Phase is the integral of the pitch, so a glide has no jump. */
            if (note->glide_hz > 0.0 && note->glide_ms > 0) {
                double g = note->glide_ms / 1000.0;
                double span = note->glide_hz - note->hz;

                if (t < g)
                    phase = two_pi * (note->hz * t + span * t * t / (2.0 * g));
                else
                    phase = two_pi * (note->hz * g + span * g / 2.0 +
                                      note->glide_hz * (t - g));
            } else {
                phase = two_pi * note->hz * t;
            }
            env = exp(-t * 1000.0 / note->decay_ms);
            if (i - onset < attack)
                env *= (double)(i - onset) / (double)attack;
            if (length - (i - onset) < release)
                env *= (double)(length - (i - onset)) / (double)release;
            /* The overtone dies about three times faster, which is what
               makes a struck bar sound soft rather than buzzy. */
            mix += note->level * env *
                   (sin(phase) + note->overtone *
                    exp(-t * 2000.0 / note->decay_ms) * sin(4.0 * phase));
        }
        if (mix > 1.0)
            mix = 1.0;
        if (mix < -1.0)
            mix = -1.0;
        out[i] = (int16_t)lrint(mix * 32767.0);
    }
    return frames;
}

#endif
