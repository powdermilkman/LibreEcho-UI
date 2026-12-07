#include "mic_lanes.h"

#include <stdio.h>
#include <string.h>

#ifdef LE_VOICE_AEC3
#include "voice_aec3.h"
#endif

int le_mic_lanes_init(struct le_mic_lanes *lanes, unsigned int mask,
                      int voice_scale)
{
    unsigned int lane;

    if (!lanes)
        return -1;
    memset(lanes, 0, sizeof(*lanes));
    lanes->lock_azimuth = -1;
    lanes->applied_lock = -1;
    mask &= (1U << LE_VOICE_LOGICAL_CHANNELS) - 1U;
    for (lane = 0; lane < LE_VOICE_LOGICAL_CHANNELS; ++lane)
        if (mask & (1U << lane))
            lanes->lane[lanes->count++] = (uint8_t)lane;
    if (lanes->count < 2)
        return -1;
    lanes->mask = mask;
    if (le_beamformer_init(&lanes->beamformer, mask,
                           LE_BEAM_DEFAULT_BEAMS) < 0)
        return -1;
#ifdef LE_VOICE_AEC3
    lanes->aec3 = le_voice_aec3_create_lanes(voice_scale, (int)lanes->count);
    lanes->aec3_failed = lanes->aec3 == NULL;
#else
    (void)voice_scale;
    lanes->aec3_failed = 1;
#endif
    return 0;
}

void le_mic_lanes_close(struct le_mic_lanes *lanes)
{
    if (!lanes)
        return;
#ifdef LE_VOICE_AEC3
    if (lanes->aec3)
        le_voice_aec3_destroy(lanes->aec3);
#endif
    lanes->aec3 = NULL;
}

void le_mic_lanes_set_voice_scale(struct le_mic_lanes *lanes, int voice_scale)
{
#ifdef LE_VOICE_AEC3
    if (lanes && lanes->aec3)
        (void)le_voice_aec3_set_voice_scale(lanes->aec3, voice_scale);
#else
    (void)lanes;
    (void)voice_scale;
#endif
}

void le_mic_lanes_lock(struct le_mic_lanes *lanes, uint64_t until_ms)
{
    if (!lanes)
        return;
    lanes->lock_azimuth = le_beamformer_selected_azimuth(&lanes->beamformer);
    lanes->lock_until_ms = until_ms;
}

int le_mic_lanes_process(struct le_mic_lanes *lanes, const int16_t *input,
                         const int16_t *far_end, int playback,
                         uint64_t now_ms, int16_t *output)
{
    int16_t clean[LE_MIC_LANES_FRAME * LE_VOICE_LOGICAL_CHANNELS];
    const int16_t *source = input;
    int due = 0;
    unsigned int i, k;

    ++lanes->frames;
#ifdef LE_VOICE_AEC3
    if (far_end && lanes->aec3 &&
        le_voice_aec3_process_lanes(lanes->aec3, input, far_end, clean) == 0) {
        source = clean;
        ++lanes->aec_frames;
    }
#else
    (void)far_end;
    (void)clean;
#endif
    for (i = 0; i < LE_MIC_LANES_FRAME; ++i) {
        int16_t logical[LE_VOICE_LOGICAL_CHANNELS] = {0};

        for (k = 0; k < lanes->count; ++k)
            logical[lanes->lane[k]] = source[i * lanes->count + k];
        output[i] = le_beamformer_sample(&lanes->beamformer, logical);
        if (lanes->beamformer.fill == 0) {
            int want = lanes->lock_azimuth >= 0 && now_ms < lanes->lock_until_ms
                           ? lanes->lock_azimuth
                           : -1;

            le_beamformer_hold(&lanes->beamformer, playback);
            if (want != lanes->applied_lock) {
                le_beamformer_lock(&lanes->beamformer, want);
                lanes->applied_lock = want;
            }
            if (want < 0)
                lanes->lock_azimuth = -1;
            if (++lanes->hops_since_report >= LE_MIC_LANES_REPORT_HOPS) {
                lanes->hops_since_report = 0;
                due = 1;
            }
        }
    }
    return due;
}

int le_mic_lanes_report(const struct le_mic_lanes *lanes, char *buffer,
                        size_t size)
{
    const struct le_beamformer *bf = &lanes->beamformer;
    size_t used;
    unsigned int b;
    int n, pass;

    n = snprintf(buffer, size,
                 "{\"selected_deg\":%d,\"locked\":%s,\"hold\":%s,"
                 "\"switches\":%lu,\"held_switches\":%lu",
                 le_beamformer_selected_azimuth(bf),
                 bf->locked >= 0 ? "true" : "false",
                 bf->hold ? "true" : "false", bf->switches,
                 bf->held_switches);
    if (n < 0 || (size_t)n >= size)
        return -1;
    used = (size_t)n;
    for (pass = 0; pass < 2; ++pass) {
        n = snprintf(buffer + used, size - used, ",\"%s\":[",
                     pass ? "floor" : "power");
        if (n < 0 || (size_t)n >= size - used)
            return -1;
        used += (size_t)n;
        for (b = 0; b < bf->beam_count; ++b) {
            n = snprintf(buffer + used, size - used, "%s%.6g", b ? "," : "",
                         (double)(pass ? bf->floor[b] : bf->power[b]));
            if (n < 0 || (size_t)n >= size - used)
                return -1;
            used += (size_t)n;
        }
        if (used + 1 >= size)
            return -1;
        buffer[used++] = ']';
    }
    if (used + 2 > size)
        return -1;
    buffer[used++] = '}';
    buffer[used] = '\0';
    return (int)used;
}
