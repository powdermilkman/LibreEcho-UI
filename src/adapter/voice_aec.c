#include "voice_aec.h"
#ifdef LE_VOICE_AEC3
#include "voice_aec3.h"
#endif

#include <speex/speex_echo.h>
#include <speex/speex_preprocess.h>

#include <math.h>

#include <stdlib.h>
#include <string.h>

int le_voice_aec_init(struct le_voice_aec *aec,
                      unsigned int frame_samples,
                      unsigned int filter_samples)
{
    SpeexEchoState *state;
    int sample_rate = LE_VOICE_AEC_RATE;

    if (!aec || frame_samples == 0 || filter_samples < frame_samples)
        return -1;
    memset(aec, 0, sizeof(*aec));
    state = speex_echo_state_init((int)frame_samples, (int)filter_samples);
    if (!state)
        return -1;
    if (speex_echo_ctl(state, SPEEX_ECHO_SET_SAMPLING_RATE,
                       &sample_rate) != 0) {
        speex_echo_state_destroy(state);
        return -1;
    }
    aec->impulse = calloc(filter_samples, sizeof(*aec->impulse));
    if (!aec->impulse) {
        speex_echo_state_destroy(state);
        return -1;
    }
    aec->echo_state = state;
    aec->frame_samples = frame_samples;
    aec->filter_samples = filter_samples;
    /* The post-filter is an extra: without the suppressor the canceller
     * still runs, with the low cut alone. */
    (void)le_voice_aec_set_post(aec, LE_VOICE_AEC_POST_ALL);
    return 0;
}

/* RBJ high-pass section at `hz` with quality `q`, from rest. */
static void biquad_high_pass(struct le_voice_aec_biquad *f, float hz, float q)
{
    const double pi = 3.14159265358979323846;
    double w = 2.0 * pi * (double)hz / (double)LE_VOICE_AEC_RATE;
    double c = cos(w), alpha = sin(w) / (2.0 * (double)q), a0 = 1.0 + alpha;

    f->b0 = (float)((1.0 + c) / 2.0 / a0);
    f->b1 = (float)(-(1.0 + c) / a0);
    f->b2 = f->b0;
    f->a1 = (float)(-2.0 * c / a0);
    f->a2 = (float)((1.0 - alpha) / a0);
    f->z1 = f->z2 = 0.0f;
}

static float biquad_run(struct le_voice_aec_biquad *f, float x)
{
    float y = f->b0 * x + f->z1;

    f->z1 = f->b1 * x - f->a1 * y + f->z2;
    f->z2 = f->b2 * x - f->a2 * y;
    return y;
}

static void low_cut_reset(struct le_voice_aec *aec)
{
    /* Two sections with the 4th-order Butterworth Qs. */
    biquad_high_pass(&aec->low_cut[0], LE_VOICE_AEC_LOW_CUT_HZ, 0.5411961f);
    biquad_high_pass(&aec->low_cut[1], LE_VOICE_AEC_LOW_CUT_HZ, 1.3065630f);
}

static void *suppress_create(struct le_voice_aec *aec)
{
    SpeexPreprocessState *pp =
        speex_preprocess_state_init((int)aec->frame_samples, LE_VOICE_AEC_RATE);
    int off = 0, value;

    if (!pp)
        return NULL;
    /* Only the echo link is required.  The rest tune it, and a speexdsp
     * built for fixed point (the device's) rejects some requests, such as
     * AGC, which it does not have and which is off by default anyway. */
    if (speex_preprocess_ctl(pp, SPEEX_PREPROCESS_SET_ECHO_STATE,
                             aec->echo_state) != 0) {
        speex_preprocess_state_destroy(pp);
        return NULL;
    }
    (void)speex_preprocess_ctl(pp, SPEEX_PREPROCESS_SET_DEREVERB, &off);
    value = LE_VOICE_AEC_NOISE_SUPPRESS_DB;
    (void)speex_preprocess_ctl(pp, SPEEX_PREPROCESS_SET_NOISE_SUPPRESS, &value);
    value = LE_VOICE_AEC_SUPPRESS_DB;
    (void)speex_preprocess_ctl(pp, SPEEX_PREPROCESS_SET_ECHO_SUPPRESS, &value);
    value = LE_VOICE_AEC_SUPPRESS_ACTIVE_DB;
    (void)speex_preprocess_ctl(pp, SPEEX_PREPROCESS_SET_ECHO_SUPPRESS_ACTIVE,
                               &value);
    return pp;
}

int le_voice_aec_set_post(struct le_voice_aec *aec, unsigned int post)
{
    int rc = 0;

    if (!aec || !aec->echo_state)
        return -1;
    post &= LE_VOICE_AEC_POST_ALL;
    if ((post & LE_VOICE_AEC_POST_SUPPRESS) && !aec->suppress_state) {
        aec->suppress_state = suppress_create(aec);
        if (!aec->suppress_state) {
            post &= ~(unsigned int)LE_VOICE_AEC_POST_SUPPRESS;
            rc = -1;
        }
    }
    if (post != aec->post)
        aec->post_running = 0;
    aec->post = post;
#ifdef LE_VOICE_AEC3
    if (aec->aec3) {
        le_voice_aec3_set_noise_suppression(
            aec->aec3, (post & LE_VOICE_AEC_POST_SUPPRESS) != 0);
        rc = 0;
    }
#endif
    return rc;
}

void le_voice_aec_post(struct le_voice_aec *aec, int16_t *frame)
{
    unsigned int i;

    if (!aec || !frame)
        return;
    if (!aec->post_running)
        low_cut_reset(aec);
    aec->post_running = 1;
    if ((aec->post & LE_VOICE_AEC_POST_SUPPRESS) && aec->suppress_state &&
        aec->engine == LE_VOICE_AEC_ENGINE_SPEEX)
        (void)speex_preprocess_run(
            (SpeexPreprocessState *)aec->suppress_state, frame);
    if (!(aec->post & LE_VOICE_AEC_POST_LOW_CUT))
        return;
    for (i = 0; i < aec->frame_samples; ++i) {
        float y = biquad_run(&aec->low_cut[1],
                             biquad_run(&aec->low_cut[0], (float)frame[i]));

        frame[i] = y > 32767.0f ? 32767 : y < -32768.0f ? -32768
                                                        : (int16_t)lrintf(y);
    }
}

void le_voice_aec_post_idle(struct le_voice_aec *aec)
{
    if (aec)
        aec->post_running = 0;
}

int le_voice_aec3_available(void)
{
#ifdef LE_VOICE_AEC3
    return 1;
#else
    return 0;
#endif
}

int le_voice_aec_set_engine(struct le_voice_aec *aec, int engine)
{
    if (!aec || !aec->echo_state)
        return -1;
    if (engine == aec->engine)
        return 0;
    if (engine == LE_VOICE_AEC_ENGINE_SPEEX) {
#ifdef LE_VOICE_AEC3
        le_voice_aec3_destroy(aec->aec3);
#endif
        aec->aec3 = NULL;
        aec->engine = engine;
        speex_echo_state_reset((SpeexEchoState *)aec->echo_state);
        aec->post_running = 0;
        return 0;
    }
#ifdef LE_VOICE_AEC3
    if (engine == LE_VOICE_AEC_ENGINE_AEC3) {
        void *state = le_voice_aec3_create(le_voice_aec_aec3_voice(aec));

        if (!state)
            return -1;
        le_voice_aec3_set_noise_suppression(
            state, (aec->post & LE_VOICE_AEC_POST_SUPPRESS) != 0);
        aec->aec3 = state;
        aec->engine = engine;
        aec->post_running = 0;
        return 0;
    }
#endif
    return -1;
}

int le_voice_aec_aec3_voice(const struct le_voice_aec *aec)
{
#ifdef LE_VOICE_AEC3
    if (aec && aec->aec3_voice_scale > 0)
        return aec->aec3_voice_scale;
    return LE_VOICE_AEC3_VOICE_SCALE_DEFAULT;
#else
    (void)aec;
    return 0;
#endif
}

int le_voice_aec_set_aec3_voice(struct le_voice_aec *aec, int voice_scale)
{
#ifdef LE_VOICE_AEC3
    if (!aec || voice_scale < 1 || voice_scale > LE_VOICE_AEC3_VOICE_SCALE_MAX)
        return -1;
    if (aec->aec3 && le_voice_aec3_set_voice_scale(aec->aec3, voice_scale) < 0)
        return -1;
    aec->aec3_voice_scale = voice_scale;
    return 0;
#else
    (void)aec;
    (void)voice_scale;
    return -1;
#endif
}

const char *le_voice_aec_engine_name(const struct le_voice_aec *aec)
{
    return aec && aec->engine == LE_VOICE_AEC_ENGINE_AEC3 ? "aec3" : "speex";
}

void le_voice_aec_reset(struct le_voice_aec *aec)
{
    /* AEC3 follows delay changes and restarts on its own. */
    if (aec && aec->echo_state && aec->engine == LE_VOICE_AEC_ENGINE_SPEEX)
        speex_echo_state_reset((SpeexEchoState *)aec->echo_state);
}

void le_voice_aec_process(struct le_voice_aec *aec,
                          const int16_t *microphone,
                          const int16_t *reference,
                          int16_t *output)
{
    if (!aec || !aec->echo_state || !microphone || !reference || !output)
        return;
#ifdef LE_VOICE_AEC3
    if (aec->engine == LE_VOICE_AEC_ENGINE_AEC3) {
        if (le_voice_aec3_process(aec->aec3, microphone, reference,
                                  output) < 0)
            memcpy(output, microphone, aec->frame_samples * sizeof(*output));
        return;
    }
#endif
    speex_echo_cancellation((SpeexEchoState *)aec->echo_state,
                            microphone, reference, output);
}

int le_voice_aec_impulse_peak(struct le_voice_aec *aec,
                              unsigned int *peak_sample,
                              float *peak_ratio)
{
    int size = 0;
    int i;
    double total = 0.0;
    double best = -1.0;
    int best_index = 0;

    if (!aec || !aec->echo_state || !aec->impulse || !peak_sample ||
        !peak_ratio || aec->engine != LE_VOICE_AEC_ENGINE_SPEEX)
        return -1;
    if (speex_echo_ctl((SpeexEchoState *)aec->echo_state,
                       SPEEX_ECHO_GET_IMPULSE_RESPONSE_SIZE, &size) != 0 ||
        size <= 0 || (unsigned int)size > aec->filter_samples)
        return -1;
    if (speex_echo_ctl((SpeexEchoState *)aec->echo_state,
                       SPEEX_ECHO_GET_IMPULSE_RESPONSE, aec->impulse) != 0)
        return -1;
    for (i = 0; i < size; ++i) {
        double tap = (double)aec->impulse[i];
        double energy = tap * tap;

        total += energy;
        if (energy > best) {
            best = energy;
            best_index = i;
        }
    }
    *peak_sample = (unsigned int)best_index;
    *peak_ratio = total > 0.0 ? (float)(best * (double)size / total) : 0.0f;
    return 0;
}

void le_voice_aec_destroy(struct le_voice_aec *aec)
{
    if (!aec)
        return;
#ifdef LE_VOICE_AEC3
    le_voice_aec3_destroy(aec->aec3);
#endif
    aec->aec3 = NULL;
    free(aec->impulse);
    aec->impulse = NULL;
    if (aec->suppress_state)
        speex_preprocess_state_destroy(
            (SpeexPreprocessState *)aec->suppress_state);
    if (aec->echo_state)
        speex_echo_state_destroy((SpeexEchoState *)aec->echo_state);
    memset(aec, 0, sizeof(*aec));
}
