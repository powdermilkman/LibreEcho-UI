#include "voice_dsp.h"

#include <limits.h>
#include <string.h>

/*
 * The MT8163 transport advertises packed S24_3LE carrying 16 useful bits,
 * left-justified in each word.  Convert to the S16 consumer contract by
 * taking the top 16 bits (see below).
 */
int16_t le_voice_unpack_s24_3le(const uint8_t sample[3])
{
    int32_t value = (int32_t)sample[0] |
                    ((int32_t)sample[1] << 8) |
                    ((int32_t)sample[2] << 16);

    if (value & 0x00800000)
        value -= 0x01000000;
    /*
     * The capture is a 24-bit word carrying 16 valid bits, and the codec
     * left-justifies them, so the sample is the top 16 bits and not the
     * low ones.  Taking the 24-bit integer directly made every sample 256
     * times too large: the clamp below then pinned anything past a 1/256
     * of full scale to the rails, which is why the stream clipped at every
     * analogue gain including a PGA of 0, and why the noise floor measured
     * around 2400 RMS instead of the 12-17 this array actually produces.
     *
     * Scaling by 8 bits is right under either reading of the format -- if
     * the word were genuinely 24-bit audio it would still need this shift
     * to become a 16-bit sample.  The only case the old code suited is a
     * right-justified 16-bit value, which would never have exceeded the
     * clamp at all.
     */
    value >>= 8;
    if (value > INT16_MAX)
        return INT16_MAX;
    if (value < INT16_MIN)
        return INT16_MIN;
    return (int16_t)value;
}

static int16_t saturate_s16(int64_t value)
{
    if (value > INT16_MAX)
        return INT16_MAX;
    if (value < INT16_MIN)
        return INT16_MIN;
    return (int16_t)value;
}

static int64_t divide_rounded(int64_t numerator, int64_t denominator)
{
    if (denominator <= 0)
        return 0;
    if (numerator >= 0)
        return (numerator + denominator / 2) / denominator;
    return -((-numerator + denominator / 2) / denominator);
}

void le_voice_calibration_init(
    struct le_voice_calibration *calibration,
    const int q14[LE_VOICE_LOGICAL_CHANNELS],
    const uint8_t raw_for_logical[LE_VOICE_LOGICAL_CHANNELS],
    enum le_voice_calibration_mode mode)
{
    size_t logical;

    memset(calibration, 0, sizeof(*calibration));
    calibration->mode = mode;
    for (logical = 0; logical < LE_VOICE_LOGICAL_CHANNELS; ++logical) {
        int gain = q14 ? q14[logical] : LE_VOICE_MICCAL_UNITY;
        uint8_t raw = raw_for_logical
            ? raw_for_logical[logical] : (uint8_t)logical;

        if (gain <= 0 || gain > UINT16_MAX)
            gain = LE_VOICE_MICCAL_UNITY;
        if (raw >= LE_VOICE_LOGICAL_CHANNELS)
            raw = (uint8_t)logical;
        calibration->q14[logical] = (uint16_t)gain;
        calibration->raw_for_logical[logical] = raw;
    }
}

static int16_t apply_calibration(
    int16_t sample,
    uint16_t gain,
    enum le_voice_calibration_mode mode)
{
    int64_t scaled;

    if (mode == LE_VOICE_CALIBRATION_OFF)
        return sample;
    if (mode == LE_VOICE_CALIBRATION_INVERSE_Q14) {
        if (gain == 0)
            return sample;
        scaled = divide_rounded(
            (int64_t)sample * LE_VOICE_MICCAL_UNITY, gain);
    } else {
        scaled = divide_rounded(
            (int64_t)sample * gain, LE_VOICE_MICCAL_UNITY);
    }
    return saturate_s16(scaled);
}

void le_voice_decode_calibrated(
    const uint8_t raw_frame[LE_VOICE_RAW_FRAME_BYTES],
    const struct le_voice_calibration *calibration,
    int16_t logical[LE_VOICE_LOGICAL_CHANNELS])
{
    size_t channel;

    for (channel = 0; channel < LE_VOICE_LOGICAL_CHANNELS; ++channel) {
        unsigned int raw_channel = calibration->raw_for_logical[channel];
        const uint8_t *sample =
            raw_frame + raw_channel * LE_VOICE_BYTES_PER_SAMPLE;

        logical[channel] = apply_calibration(
            le_voice_unpack_s24_3le(sample),
            calibration->q14[channel],
            calibration->mode);
    }
}

int16_t le_voice_mix_selected(
    const int16_t logical[LE_VOICE_LOGICAL_CHANNELS],
    unsigned int selected_mask)
{
    int64_t sum = 0;
    unsigned int count = 0;
    size_t channel;

    for (channel = 0; channel < LE_VOICE_LOGICAL_CHANNELS; ++channel) {
        if (selected_mask & (1U << channel)) {
            sum += logical[channel];
            ++count;
        }
    }
    if (count == 0)
        return 0;
    return saturate_s16(divide_rounded(sum, count));
}

/*
 * One section of the 80 Hz high-pass at 16 kHz:
 * y[n] = 0.9691 * (y[n-1] + x[n] - x[n-1]).
 * The Q15 coefficient keeps the hot path integer-only on ARMv7.
 *
 * The state holds the unsaturated result so cascading sections does not
 * compound clipping, and the caller saturates only the final output.
 */
static int32_t highpass_section(int32_t *previous_input,
                                int32_t *previous_output, int32_t input)
{
    const int32_t coefficient_q15 = 31755;
    int64_t difference = (int64_t)*previous_output +
                         input - *previous_input;
    /*
     * Truncate toward zero here rather than rounding.  Rounding leaves a
     * small fixed-point limit cycle after a DC step; truncation lets the
     * state decay completely to zero.
     */
    int32_t output = (int32_t)((difference * coefficient_q15) / 32768);

    *previous_input = input;
    *previous_output = output;
    return output;
}

void le_voice_highpass_init(struct le_voice_highpass *filter)
{
    memset(filter, 0, sizeof(*filter));
}

int16_t le_voice_highpass_sample(struct le_voice_highpass *filter,
                                 int16_t input)
{
    /*
     * Two identical sections make this a second-order (24 dB/octave) 80 Hz
     * high-pass.  A single section only reaches about -13 dB at 20 Hz, so
     * fan rumble and handling thumps still pass into the VAD and the speech
     * engines.  Two sections double that slope to about -26 dB there and
     * give roughly -6 dB at the corner, which keeps the 80-150 Hz part of
     * voiced speech essentially intact.  The sections are deliberately
     * identical (Q = 0.5) rather than a resonant design, so the passband
     * has no peaking and cannot add ringing to speech onsets.
     */
    int32_t first = highpass_section(&filter->previous_input,
                                     &filter->previous_output, input);
    int32_t second = highpass_section(&filter->previous_input_2,
                                      &filter->previous_output_2, first);

    return saturate_s16(second);
}

void le_voice_lane_highpass_init(struct le_voice_lane_highpass *filter)
{
    memset(filter, 0, sizeof(*filter));
}

void le_voice_lane_highpass_process(
    struct le_voice_lane_highpass *filter,
    int16_t logical[LE_VOICE_LOGICAL_CHANNELS])
{
    size_t channel;

    for (channel = 0; channel < LE_VOICE_LOGICAL_CHANNELS; ++channel)
        logical[channel] = le_voice_highpass_sample(
            &filter->lane[channel], logical[channel]);
}

void le_voice_process_interleaved(
    const uint8_t *raw,
    size_t frames,
    const struct le_voice_calibration *calibration,
    unsigned int selected_mask,
    struct le_voice_highpass *highpass,
    int16_t *mono)
{
    size_t frame;

    for (frame = 0; frame < frames; ++frame) {
        int16_t logical[LE_VOICE_LOGICAL_CHANNELS];
        int16_t mixed;

        le_voice_decode_calibrated(
            raw + frame * LE_VOICE_RAW_FRAME_BYTES,
            calibration, logical);
        mixed = le_voice_mix_selected(logical, selected_mask);
        mono[frame] = highpass
            ? le_voice_highpass_sample(highpass, mixed) : mixed;
    }
}

void le_voice_vad_init(struct le_voice_vad *vad)
{
    memset(vad, 0, sizeof(*vad));
    vad->minimum_energy =
        LE_VOICE_VAD_DEFAULT_FLOOR_RMS *
        LE_VOICE_VAD_DEFAULT_FLOOR_RMS;
    /*
     * Start at the configured floor rather than at the first frame's own
     * energy.  The first frame after a capture starts can be a codec click
     * or the middle of a sentence; seeding from it once pinned the noise
     * floor high enough to reject speech until the slow average had caught
     * up.  The stock front end bounds the same case with InitialNoiseLevel
     * and MinNoiseLevel.
     */
    vad->noise_energy = vad->minimum_energy;
}

int le_voice_vad_set_floor_rms(
    struct le_voice_vad *vad, unsigned int floor_rms)
{
    uint64_t minimum_energy;

    if (!vad || floor_rms < 1U || floor_rms > LE_VOICE_VAD_MAX_FLOOR_RMS)
        return -1;
    minimum_energy = (uint64_t)floor_rms * floor_rms;
    vad->minimum_energy = minimum_energy;
    if (vad->noise_energy < minimum_energy)
        vad->noise_energy = minimum_energy;
    return 0;
}

/*
 * Floor estimate from the minimum-statistics window, or 0 before the first
 * frame.  This is the second-quietest frame, not the quietest: one
 * digital-silence or dropped-sample frame must not set the floor for the
 * whole window.  Frames are only recorded while the detector is not active
 * (except during the short warm-up), so speech does not normally enter it.
 */
static uint64_t vad_window_floor(const struct le_voice_vad *vad)
{
    uint64_t smallest = UINT64_MAX;
    uint64_t second = UINT64_MAX;
    unsigned int i;

    if (vad->window_filled == 0)
        return 0;
    for (i = 0; i < vad->window_filled; ++i) {
        uint64_t value = vad->window[i];

        if (value < smallest) {
            second = smallest;
            smallest = value;
        } else if (value < second) {
            second = value;
        }
    }
    return vad->window_filled >= 2 ? second : smallest;
}

/*
 * The first frames build the minimum-statistics window even when they look
 * like speech.  Otherwise a room that idles above six times the configured
 * floor would read as speech forever and the floor could never rise to meet
 * it.  If the stream does start mid-sentence these frames leave the window as
 * soon as quieter ones arrive.
 */
#define LE_VOICE_VAD_WARMUP_FRAMES 10U

struct le_voice_vad_result le_voice_vad_process(
    struct le_voice_vad *vad,
    const int16_t *samples,
    size_t count)
{
    /*
     * Array calibration measured an idle RMS around 12-17 and one-metre
     * speech around 70-105 after beamforming.  The old 96 RMS floor made
     * the effective six-times-energy gate about 235 RMS, so a high wake
     * score from normal or distant speech could never be accepted.
     */
    const unsigned int onset_frames = 2;
    const unsigned int hangover_frames = 20;
    struct le_voice_vad_result result;
    uint64_t sum = 0;
    uint64_t threshold;
    size_t i;

    memset(&result, 0, sizeof(result));
    if (count == 0)
        return result;
    for (i = 0; i < count; ++i) {
        int64_t sample = samples[i];
        sum += (uint64_t)(sample * sample);
    }
    result.frame_energy = sum / count;

    threshold = vad->noise_energy * 6U;
    if (threshold < vad->minimum_energy * 6U)
        threshold = vad->minimum_energy * 6U;
    result.speech = result.frame_energy > threshold;

    if (result.speech) {
        if (vad->speech_run < onset_frames)
            ++vad->speech_run;
        if (vad->speech_run >= onset_frames) {
            vad->active = 1;
            vad->hangover = hangover_frames;
        }
    } else {
        vad->speech_run = 0;
        if (vad->active) {
            if (vad->hangover > 0)
                --vad->hangover;
            else
                vad->active = 0;
        }
    }
    if (!vad->active || vad->window_filled < LE_VOICE_VAD_WARMUP_FRAMES) {
        /*
         * Minimum statistics, as the stock front end does with
         * subDuplexVadFlrMstatLength: the floor is the second-quietest frame
         * of the last second, so a loud click or a sentence already in
         * progress cannot pin it.  A drop is limited to 12 dB per frame
         * (FlrMinDelta) and the configured floor is the lower bound
         * (MinNoiseLevel).
         */
        uint64_t floor = vad_window_floor(vad);
        uint32_t energy = result.frame_energy > UINT32_MAX
            ? UINT32_MAX : (uint32_t)result.frame_energy;

        if (floor < vad->minimum_energy)
            floor = vad->minimum_energy;
        if (vad->noise_energy > 0 && floor * 16U < vad->noise_energy)
            floor = vad->noise_energy / 16U;
        if (floor < vad->minimum_energy)
            floor = vad->minimum_energy;
        vad->noise_energy = floor;
        vad->window[vad->window_index] = energy;
        vad->window_index =
            (vad->window_index + 1) % LE_VOICE_VAD_MSTAT_FRAMES;
        if (vad->window_filled < LE_VOICE_VAD_MSTAT_FRAMES)
            ++vad->window_filled;
    }
    result.noise_energy = vad->noise_energy;
    result.active = vad->active;
    return result;
}
