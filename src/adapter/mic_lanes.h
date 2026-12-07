#ifndef LIBREECHO_MIC_LANES_H
#define LIBREECHO_MIC_LANES_H

/*
 * Per-microphone echo cancelling, a dev setting (micd's microphone_lane_aec).
 *
 * With it on, micd streams the beamformer's microphone lanes (calibrated,
 * high-passed, interleaved) instead of the beam.  waked cancels the music on
 * every lane at once with one multi-channel AEC3, then runs the same
 * beamformer micd would have run, so the beam is chosen from audio with the
 * speaker's echo already taken out.  waked's usual canceller and noise
 * suppressor still run on the beam afterwards and clean up what is left.
 *
 * waked reports this beamformer's view back to micd ("beam_report"), so
 * micd's "beams" answer, the ring and the status keep working.
 */
#include <stddef.h>
#include <stdint.h>

#include "mic_beamformer.h"

#define LE_MIC_LANES_FRAME 160U
/* A beam report every this many 8 ms hops (~96 ms). */
#define LE_MIC_LANES_REPORT_HOPS 12U

struct le_mic_lanes {
    unsigned int mask;
    unsigned int count;
    uint8_t lane[LE_VOICE_LOGICAL_CHANNELS];
    /* Multi-channel AEC3, or NULL when waked is built without it (the lanes
     * are then only beamformed). */
    void *aec3;
    int aec3_failed;
    struct le_beamformer beamformer;
    int lock_azimuth;
    uint64_t lock_until_ms;
    int applied_lock;
    unsigned int hops_since_report;
    unsigned long frames;
    unsigned long aec_frames;
};

/* mask: micd's lanes ("mic_mask" in its header).  0, or -1 when unusable. */
int le_mic_lanes_init(struct le_mic_lanes *lanes, unsigned int mask,
                      int voice_scale);
void le_mic_lanes_close(struct le_mic_lanes *lanes);

/*
 * One 10 ms frame: count interleaved lanes of LE_MIC_LANES_FRAME samples in,
 * one beamformed frame out.  far_end is the reference that played, or NULL
 * while nothing plays (then nothing is cancelled).  Returns 1 when a beam
 * report is due, else 0.
 */
int le_mic_lanes_process(struct le_mic_lanes *lanes, const int16_t *input,
                         const int16_t *far_end, int playback,
                         uint64_t now_ms, int16_t *output);

/* Hold the beam that is selected now until until_ms (after a wake). */
void le_mic_lanes_lock(struct le_mic_lanes *lanes, uint64_t until_ms);

/* Rebuilds the canceller with a new AEC3 voice scale. */
void le_mic_lanes_set_voice_scale(struct le_mic_lanes *lanes, int voice_scale);

/* The "beam_report" arguments for micd; length, or -1 when it did not fit. */
int le_mic_lanes_report(const struct le_mic_lanes *lanes, char *buffer,
                        size_t size);

#endif
