#include "voice_aec.h"

#include <speex/speex_echo.h>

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
    return 0;
}

void le_voice_aec_reset(struct le_voice_aec *aec)
{
    if (aec && aec->echo_state)
        speex_echo_state_reset((SpeexEchoState *)aec->echo_state);
}

void le_voice_aec_process(struct le_voice_aec *aec,
                          const int16_t *microphone,
                          const int16_t *reference,
                          int16_t *output)
{
    if (!aec || !aec->echo_state || !microphone || !reference || !output)
        return;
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
        !peak_ratio)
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
    free(aec->impulse);
    aec->impulse = NULL;
    if (aec->echo_state)
        speex_echo_state_destroy((SpeexEchoState *)aec->echo_state);
    memset(aec, 0, sizeof(*aec));
}
