#ifndef LIBREECHO_VOICE_AEC_H
#define LIBREECHO_VOICE_AEC_H

#include <stddef.h>
#include <stdint.h>

#define LE_VOICE_AEC_RATE 16000
#define LE_VOICE_AEC_FRAME_SAMPLES 160
#define LE_VOICE_AEC_DEFAULT_FILTER_SAMPLES 3200

struct le_voice_aec {
    void *echo_state;
    unsigned int frame_samples;
    unsigned int filter_samples;
    int32_t *impulse;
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
int le_voice_aec_impulse_peak(struct le_voice_aec *aec,
                              unsigned int *peak_sample,
                              float *peak_ratio);
void le_voice_aec_destroy(struct le_voice_aec *aec);

#endif
