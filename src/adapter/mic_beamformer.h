#ifndef LIBREECHO_MIC_BEAMFORMER_H
#define LIBREECHO_MIC_BEAMFORMER_H

#include <stdint.h>

#include "voice_dsp.h"

/*
 * Fixed-beam frequency-domain beamformer with beam selection, structured like
 * the stock Radar speech front end: 256-point STFT, 128-sample hop, a set of
 * fixed beams spread evenly in azimuth, and a selector that follows the beam
 * carrying the most speech-band energy.
 *
 * The beams are superdirective (minimum variance against spherically diffuse
 * noise) with diagonal loading chosen per frequency so the white-noise gain
 * never falls below LE_BEAM_WNG_MIN_DB.  They are designed at start-up from
 * mic_array_geometry.h for whichever subset of the seven microphones is
 * selected, so no coefficient file is shipped.  Each beam is distortionless
 * in its look direction, so a talker on a beam axis passes at unity gain.
 *
 * Output is delayed by LE_BEAM_FFT samples (16 ms).
 */
#define LE_BEAM_FFT 256
#define LE_BEAM_HOP 128
#define LE_BEAM_BINS (LE_BEAM_FFT / 2 + 1)
#define LE_BEAM_MAX_BEAMS 12
#define LE_BEAM_DEFAULT_BEAMS 12
#define LE_BEAM_WNG_MIN_DB (-3.0)
/* Sub-bands of the 312 Hz - 4 kHz scoring range (see mic_beamformer.c). */
#define LE_BEAM_BANDS 4
/* The stock speech microphones: rear-left, rear-right, front-right, front-left. */
#define LE_BEAM_DEFAULT_MIC_MASK \
    ((1U << 0) | (1U << 1) | (1U << 3) | (1U << 4))
#define LE_BEAM_ALL_MIC_MASK ((1U << LE_VOICE_LOGICAL_CHANNELS) - 1U)

struct le_beamformer {
    unsigned int mic_mask;
    unsigned int mic_count;
    uint8_t mics[LE_VOICE_LOGICAL_CHANNELS];
    unsigned int beam_count;
    int azimuth_deg[LE_BEAM_MAX_BEAMS];
    /* Conjugated weights: Y_b[k] = sum_m w[b][k][m] * X_m[k]. */
    float w_re[LE_BEAM_MAX_BEAMS][LE_BEAM_BINS][LE_VOICE_LOGICAL_CHANNELS];
    float w_im[LE_BEAM_MAX_BEAMS][LE_BEAM_BINS][LE_VOICE_LOGICAL_CHANNELS];
    float window[LE_BEAM_FFT];
    float twiddle_re[LE_BEAM_FFT / 2];
    float twiddle_im[LE_BEAM_FFT / 2];
    float input[LE_VOICE_LOGICAL_CHANNELS][LE_BEAM_FFT];
    float overlap[LE_BEAM_HOP];
    int16_t output[LE_BEAM_HOP];
    unsigned int fill;
    float power[LE_BEAM_MAX_BEAMS];
    float floor[LE_BEAM_MAX_BEAMS];
    float score[LE_BEAM_MAX_BEAMS];
    /* Per-band smoothed power of every beam, each beam's long-term (~8 s)
     * share of the band's energy, and the spatial score: the beam's share now
     * over its long-term share, averaged over bands (1.0 = no different). */
    float band_power[LE_BEAM_MAX_BEAMS][LE_BEAM_BANDS];
    float band_longterm[LE_BEAM_MAX_BEAMS][LE_BEAM_BANDS];
    float spatial[LE_BEAM_MAX_BEAMS];
    unsigned int selected;
    unsigned int candidate;
    unsigned int candidate_frames;
    unsigned long switches;
    unsigned long hops;          /* hops processed since init */
    unsigned long switch_hop;    /* hops at the last switch */
    int locked;              /* -1 = automatic selection, else beam index */
    int primed;
    /* Non-zero while the device's own speaker plays: see le_beamformer_hold. */
    int hold;
    unsigned long held_switches;
    /* Learned null (le_beamformer_null); all zero and unused while off. */
    int null_enabled;
    int null_ready;              /* adaptive weights in use for null_beam */
    unsigned int null_beam;      /* beam the adaptive weights are for */
    unsigned int null_next_bin;  /* next bin to redesign (one sweep at a time) */
    int null_dirty;              /* covariance learned since the last sweep */
    unsigned long null_learned;  /* hops learned into the covariance */
    float null_fixed_power;      /* slow speech-band power: fixed beam */
    float null_out_power;        /* ... and with the null */
    double mic_x[LE_VOICE_LOGICAL_CHANNELS];
    double mic_y[LE_VOICE_LOGICAL_CHANNELS];
    /* Per-bin noise covariance (upper triangle used) and adaptive weights. */
    float cov_re[LE_BEAM_BINS][LE_VOICE_LOGICAL_CHANNELS][LE_VOICE_LOGICAL_CHANNELS];
    float cov_im[LE_BEAM_BINS][LE_VOICE_LOGICAL_CHANNELS][LE_VOICE_LOGICAL_CHANNELS];
    float a_re[LE_BEAM_BINS][LE_VOICE_LOGICAL_CHANNELS];
    float a_im[LE_BEAM_BINS][LE_VOICE_LOGICAL_CHANNELS];
};

/* Returns 0, or -1 when mic_mask or beam_count is unusable. */
int le_beamformer_init(struct le_beamformer *beamformer,
                       unsigned int mic_mask, unsigned int beam_count);

/* One calibrated logical frame in, one beamformed sample out. */
int16_t le_beamformer_sample(struct le_beamformer *beamformer,
                             const int16_t logical[LE_VOICE_LOGICAL_CHANNELS]);

/*
 * Pin the output to the beam nearest azimuth_deg, or pass a negative value to
 * return to automatic selection.  Beam powers keep updating while pinned, so
 * a caller (room measurement, direction finding) can still read them.
 */
void le_beamformer_lock(struct le_beamformer *beamformer, int azimuth_deg);

/*
 * Make automatic selection stickier while the device plays audio.  The echo
 * canceller downstream (waked) runs on the selected beam's output, so every
 * beam switch changes the echo path it has learned and costs it seconds of
 * re-convergence.  While held, a rival beam must stand out by twice the
 * usual margin (1 dB instead of 0.5 dB on the spatial score, see
 * mic_beamformer.c) for 248 ms instead of 96 ms to take over, so a talker
 * still takes over while short swings in the music no longer move the beam.
 * The learned null (below) also stops learning and keeps its weights.
 */
void le_beamformer_hold(struct le_beamformer *beamformer, int hold);

/*
 * Learned null, off by default.  While on, the beamformer learns the sound
 * field of the room while nobody is talking (a TV, a game, a fan, a
 * neighbour's music) and redesigns the selected beam against it: still
 * distortionless toward the talker and with white-noise gain >= -3 dB, but
 * with its nulls turned toward the steady sources.  Beam selection keeps
 * using the fixed beams.  Above ~300 Hz only.  In a simulated reverberant
 * room it takes ~1 dB off a TV 90 degrees from the beam (~2 dB with half the
 * reflections); a closer, more direct source gains more.  The talker on the
 * beam is untouched (< 0.1 dB).
 */
void le_beamformer_null(struct le_beamformer *beamformer, int enabled);

/*
 * How much the null takes off the selected beam's speech band, in dB, over
 * the last ~10 s (talk included); 0 while off or not yet learned.
 */
float le_beamformer_null_reduction_db(const struct le_beamformer *beamformer);

/* Smoothed speech-band power of beam index b (0 when out of range). */
float le_beamformer_beam_power(const struct le_beamformer *beamformer,
                               unsigned int b);

/* Azimuth of the beam currently selected (see mic_array_geometry.h). */
int le_beamformer_selected_azimuth(const struct le_beamformer *beamformer);

/* Parses "0,1,3,4" or "all" into a microphone mask; returns 0 when invalid. */
unsigned int le_beamformer_parse_mics(const char *text);

/*
 * How micd turns the calibrated lanes into the mono stream.  The beamformer
 * keeps running in every mode so its selection and beam view stay warm; the
 * mode only chooses which signal is sent on.
 */
enum le_mic_mix {
    LE_MIC_MIX_BEAMFORMER = 0,   /* fixed beams, follows the talker (default) */
    LE_MIC_MIX_AVERAGE = 1,      /* mean of the selected microphones */
    LE_MIC_MIX_SINGLE = 2,       /* one microphone: the lowest selected lane */
    LE_MIC_MIX_COUNT = 3
};

/* Parses "beamformer", "average" or "single"; returns -1 for anything else. */
int le_mic_mix_parse(const char *text);

/* The canonical name of a mode, or NULL when out of range. */
const char *le_mic_mix_name(int mode);

/* Mean of the lanes in mic_mask, rounded to nearest; 0 when mic_mask is 0. */
int16_t le_mic_mix_average(const int16_t logical[LE_VOICE_LOGICAL_CHANNELS],
                           unsigned int mic_mask);

/* The lowest-numbered lane in mic_mask, or -1 when mic_mask is 0. */
int le_mic_mix_single_lane(unsigned int mic_mask);

/*
 * The sample for the "single" mode: the chosen lane 0-6, or when lane is -1
 * (automatic) the lowest lane in mic_mask.  An out-of-range lane falls back to
 * the automatic choice rather than reading past the frame.
 */
int16_t le_mic_mix_single(const int16_t logical[LE_VOICE_LOGICAL_CHANNELS],
                          unsigned int mic_mask, int lane);

#endif
