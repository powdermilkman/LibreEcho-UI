#ifndef LIBREECHO_VOICE_AEC3_H
#define LIBREECHO_VOICE_AEC3_H

/*
 * WebRTC AEC3 (webrtc-audio-processing 1.x), behind a C interface so
 * waked's C code can choose it in place of the Speex canceller.  Built only
 * when LE_VOICE_AEC3 is defined (the Makefile does so when
 * ARM_WEBRTC_APM_LIBS / WEBRTC_APM_LIBS name the library).
 *
 * Frames are 10 ms of 16 kHz mono (160 samples), the same as Speex's.  AEC3
 * finds the echo delay itself; the reference only has to lead the echo.
 */
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * voice_scale widens the suppressor's 1-4 kHz mask so more near-end voice
 * survives while music plays: 1 is AEC3's stock tuning, at most 8.  See
 * voice_aec3.cc.
 */

void *le_voice_aec3_create(int voice_scale);
/* Rebuilds AEC3 with a new voice_scale (it restarts converging). */
int le_voice_aec3_set_voice_scale(void *aec3, int voice_scale);
/* Noise suppressor on the output (moderate), on or off. */
void le_voice_aec3_set_noise_suppression(void *aec3, int enabled);
/* One 160-sample frame: the reference that played, then the microphone. */
int le_voice_aec3_process(void *aec3, const int16_t *microphone,
                          const int16_t *reference, int16_t *output);
/* AEC3's own echo estimate: ERLE in dB and delay in ms; -1 if unknown. */
int le_voice_aec3_stats(void *aec3, double *erle_db, int *delay_ms);
void le_voice_aec3_destroy(void *aec3);

/*
 * Per-microphone cancelling (a dev setting): one AEC3 over `channels`
 * microphone lanes at once, before the beamformer.  Each lane gets its own
 * linear filter; AEC3 computes one suppression gain for all of them, so the
 * lanes keep their phase relationship for beamforming.  No noise
 * suppression and no high-pass here (micd already high-passes each lane):
 * those run once on the beam afterwards.  Frames are 160 samples per lane,
 * interleaved; at most LE_VOICE_AEC3_MAX_LANES lanes.
 */
#define LE_VOICE_AEC3_MAX_LANES 7
void *le_voice_aec3_create_lanes(int voice_scale, int channels);
int le_voice_aec3_process_lanes(void *aec3, const int16_t *microphones,
                                const int16_t *reference, int16_t *output);

#ifdef __cplusplus
}
#endif

#endif
