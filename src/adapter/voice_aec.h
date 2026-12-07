#ifndef LIBREECHO_VOICE_AEC_H
#define LIBREECHO_VOICE_AEC_H

#include <stddef.h>
#include <stdint.h>

#define LE_VOICE_AEC_RATE 16000
#define LE_VOICE_AEC_FRAME_SAMPLES 160
#define LE_VOICE_AEC_DEFAULT_FILTER_SAMPLES 3200

/*
 * Playback post-filter.  The linear canceller leaves echo it cannot model:
 * the speaker's own distortion and cabinet rattle at high excursion, and the
 * tail of a room that rings longer at low frequencies.  On the Echo that
 * residual is mostly bass.  While the speaker plays, the canceller's output
 * therefore goes through two more stages:
 *
 * - a residual echo suppressor (Speex preprocess fed the canceller's own
 *   residual-echo estimate) that turns each band down by how much echo it
 *   still holds, and barely touches bands where the talker dominates;
 * - a low cut, 4th-order Butterworth at LE_VOICE_AEC_LOW_CUT_HZ, because the
 *   wake model and speech-to-text need nothing below it and music has most of
 *   its energy there.
 *
 * With no playback neither stage runs, so a quiet room sounds exactly as it
 * did.
 */
#define LE_VOICE_AEC_LOW_CUT_HZ 150.0f
#define LE_VOICE_AEC_SUPPRESS_DB (-40)
#define LE_VOICE_AEC_SUPPRESS_ACTIVE_DB (-15)
/* Speex couples echo suppression to its noise suppressor; keep the noise
 * part gentle so steady room noise is left almost as it was. */
#define LE_VOICE_AEC_NOISE_SUPPRESS_DB (-3)

enum {
    LE_VOICE_AEC_POST_SUPPRESS = 1,
    LE_VOICE_AEC_POST_LOW_CUT = 2,
    LE_VOICE_AEC_POST_ALL = 3
};

struct le_voice_aec_biquad {
    float b0, b1, b2, a1, a2, z1, z2;
};

/*
 * Which canceller runs.  Speex is always built; AEC3 only when the daemon
 * links webrtc-audio-processing (LE_VOICE_AEC3).  With AEC3 the post-filter's
 * suppressor bit selects AEC3's own noise suppressor instead of Speex's
 * residual suppressor, and the low cut stays the same.
 */
#define LE_VOICE_AEC3_VOICE_SCALE_DEFAULT 4
#define LE_VOICE_AEC3_VOICE_SCALE_MAX 8

enum {
    LE_VOICE_AEC_ENGINE_SPEEX = 0,
    LE_VOICE_AEC_ENGINE_AEC3 = 1
};

struct le_voice_aec {
    void *echo_state;
    /* LE_VOICE_AEC_ENGINE_*; aec3 is its state while that engine runs. */
    int engine;
    void *aec3;
    /* AEC3's voice_scale (voice_aec3.h); 0 until set means the default. */
    int aec3_voice_scale;
    void *suppress_state;
    unsigned int frame_samples;
    unsigned int filter_samples;
    int32_t *impulse;
    /* LE_VOICE_AEC_POST_* bits in use; set by le_voice_aec_set_post. */
    unsigned int post;
    /* The post-filter ran on the previous frame (its state is warm). */
    int post_running;
    struct le_voice_aec_biquad low_cut[2];
};

int le_voice_aec_init(struct le_voice_aec *aec,
                      unsigned int frame_samples,
                      unsigned int filter_samples);
void le_voice_aec_reset(struct le_voice_aec *aec);
void le_voice_aec_process(struct le_voice_aec *aec,
                          const int16_t *microphone,
                          const int16_t *reference,
                          int16_t *output);
/*
 * Where the adaptive filter puts the echo: the tap (in samples, 0 is no
 * delay) with the most energy, and how far that tap stands above the
 * filter's mean tap energy (a linear power ratio).  A converged filter on
 * real echo has one clear peak; an unconverged one is flat.  Returns -1
 * before the filter exists.
 */
/* Whether this build has AEC3. */
int le_voice_aec3_available(void);
/*
 * Switch canceller.  Returns -1 (and keeps the current one) if the engine is
 * not built in or cannot start.  Switching starts the new one from scratch.
 */
int le_voice_aec_set_engine(struct le_voice_aec *aec, int engine);
const char *le_voice_aec_engine_name(const struct le_voice_aec *aec);
/*
 * How much near-end voice AEC3's suppressor lets through during playback
 * (1 = stock AEC3, default 4, max 8).  Kept for when AEC3 starts; applied at
 * once if it is running (it restarts converging).  Returns -1 when this build
 * has no AEC3 or the rebuild fails.
 */
int le_voice_aec_set_aec3_voice(struct le_voice_aec *aec, int voice_scale);
int le_voice_aec_aec3_voice(const struct le_voice_aec *aec);
/*
 * Choose the playback post-filter stages (LE_VOICE_AEC_POST_* bits).
 * le_voice_aec_init turns all of them on.  Returns -1 if the suppressor
 * cannot be created; the low cut still follows the bits.
 */
int le_voice_aec_set_post(struct le_voice_aec *aec, unsigned int post);
/*
 * Run the post-filter on a frame that le_voice_aec_process just produced,
 * in place.  Call it only for frames that went through the canceller; the
 * first frame after a gap starts the low cut from rest.
 */
void le_voice_aec_post(struct le_voice_aec *aec, int16_t *frame);
/* No post-filter on this frame (no playback): the next one starts fresh. */
void le_voice_aec_post_idle(struct le_voice_aec *aec);
int le_voice_aec_impulse_peak(struct le_voice_aec *aec,
                              unsigned int *peak_sample,
                              float *peak_ratio);
void le_voice_aec_destroy(struct le_voice_aec *aec);

#endif
