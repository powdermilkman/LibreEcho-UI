#ifndef LIBREECHO_VOICE_DSP_H
#define LIBREECHO_VOICE_DSP_H

#include <stddef.h>
#include <stdint.h>

#define LE_VOICE_RATE 16000
#define LE_VOICE_RAW_CHANNELS 9
#define LE_VOICE_LOGICAL_CHANNELS 7
#define LE_VOICE_VALID_BITS 16
#define LE_VOICE_BYTES_PER_SAMPLE 3
#define LE_VOICE_RAW_FRAME_BYTES \
    (LE_VOICE_RAW_CHANNELS * LE_VOICE_BYTES_PER_SAMPLE)
#define LE_VOICE_MICCAL_UNITY 16384
#define LE_VOICE_FRAME_SAMPLES 160
#define LE_VOICE_VAD_DEFAULT_FLOOR_RMS 16U
/*
 * The floor was capped at 1024, which assumes a microphone path that idles
 * near silence.  On hardware whose capture saturates, the idle stream sits
 * far above that -- measured here at 2400-3300 RMS in a quiet room, against
 * roughly 19000 for speech.  A cap of 1024 puts the six-times-energy gate at
 * about 2500 RMS, at or below the room's own noise, so the detector latches
 * active on the first frame and never releases: end-of-speech cannot fire and
 * every turn runs to its maximum length.  Allow the floor to reach the noise
 * level such hardware actually produces.
 */
#define LE_VOICE_VAD_MAX_FLOOR_RMS 16384U
/*
 * The stock front end tracks its VAD noise floor with minimum statistics:
 * subDuplexVadFlrMstatLength, subDuplexVadFlrMstatSubFrms, FlrAttack,
 * FlrDecay, FlrFastAttack, FlrCountLim, FlrMinDelta, InitialNoiseLevel and
 * MinNoiseLevel are all config keys in libasp.so.  One second of 10 ms frames
 * is the usual M-statistics window and is what this detector keeps.
 */
#define LE_VOICE_VAD_MSTAT_FRAMES 100
/*
 * The four microphones the stock speech front end uses: rear-left, rear-right,
 * front-right and front-left (see mic_array_geometry.h).  They are averaged
 * with no delay.  The capture lanes arrive in step, so any delay applied here
 * would only be correct for one source direction and would comb-filter every
 * other one.  A steered or fixed-beam stage replaces this average when it
 * exists.
 */
#define LE_VOICE_WAKE_MIC_MASK \
    ((1U << 0) | (1U << 1) | (1U << 3) | (1U << 4))

enum le_voice_calibration_mode {
    LE_VOICE_CALIBRATION_OFF = 0,
    LE_VOICE_CALIBRATION_DIRECT_Q14,
    LE_VOICE_CALIBRATION_INVERSE_Q14
};

struct le_voice_calibration {
    uint16_t q14[LE_VOICE_LOGICAL_CHANNELS];
    uint8_t raw_for_logical[LE_VOICE_LOGICAL_CHANNELS];
    enum le_voice_calibration_mode mode;
};

struct le_voice_highpass {
    int32_t previous_input;
    int32_t previous_output;
    int32_t previous_input_2;
    int32_t previous_output_2;
};

struct le_voice_vad {
    uint64_t noise_energy;
    uint64_t minimum_energy;
    /* Quietest inactive frame of the last LE_VOICE_VAD_MSTAT_FRAMES. */
    uint32_t window[LE_VOICE_VAD_MSTAT_FRAMES];
    unsigned int window_index;
    unsigned int window_filled;
    unsigned int speech_run;
    unsigned int hangover;
    int active;
};

struct le_voice_vad_result {
    uint64_t frame_energy;
    uint64_t noise_energy;
    int speech;
    int active;
};

void le_voice_calibration_init(
    struct le_voice_calibration *calibration,
    const int q14[LE_VOICE_LOGICAL_CHANNELS],
    const uint8_t raw_for_logical[LE_VOICE_LOGICAL_CHANNELS],
    enum le_voice_calibration_mode mode);

int16_t le_voice_unpack_s24_3le(const uint8_t sample[3]);

void le_voice_decode_calibrated(
    const uint8_t raw_frame[LE_VOICE_RAW_FRAME_BYTES],
    const struct le_voice_calibration *calibration,
    int16_t logical[LE_VOICE_LOGICAL_CHANNELS]);

int16_t le_voice_mix_selected(
    const int16_t logical[LE_VOICE_LOGICAL_CHANNELS],
    unsigned int selected_mask);

void le_voice_highpass_init(struct le_voice_highpass *filter);
int16_t le_voice_highpass_sample(struct le_voice_highpass *filter,
                                 int16_t input);

/*
 * The stock front end high-passes every microphone before the array
 * processing: MicPreProcess in libasp.so keeps micsHpf_ and refsHpf_, and the
 * AFE config carries hpfCoeffs for them.  Filtering only the beam output
 * leaves correlated low-frequency energy -- fans, traffic, handling, DC --
 * inside the beam covariance and inside every raw mix mode.  One filter per
 * lane keeps the lanes' relative phase, so steering, averaging and the beam
 * covariance are unaffected.
 */
struct le_voice_lane_highpass {
    struct le_voice_highpass lane[LE_VOICE_LOGICAL_CHANNELS];
};

void le_voice_lane_highpass_init(struct le_voice_lane_highpass *filter);
void le_voice_lane_highpass_process(
    struct le_voice_lane_highpass *filter,
    int16_t logical[LE_VOICE_LOGICAL_CHANNELS]);

void le_voice_process_interleaved(
    const uint8_t *raw,
    size_t frames,
    const struct le_voice_calibration *calibration,
    unsigned int selected_mask,
    struct le_voice_highpass *highpass,
    int16_t *mono);

void le_voice_vad_init(struct le_voice_vad *vad);
int le_voice_vad_set_floor_rms(
    struct le_voice_vad *vad, unsigned int floor_rms);
struct le_voice_vad_result le_voice_vad_process(
    struct le_voice_vad *vad,
    const int16_t *samples,
    size_t count);

#endif
