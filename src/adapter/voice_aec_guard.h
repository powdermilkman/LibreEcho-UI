#ifndef LIBREECHO_VOICE_AEC_GUARD_H
#define LIBREECHO_VOICE_AEC_GUARD_H

#include <stdint.h>

#include "voice_aec.h"
#include "voice_reference.h"

/* Live status file, rewritten in RAM only (never /data or flash). It lives in
 * /run/libreecho-audio (0755) because /run/libreecho is root-only (0700) and
 * SSH accounts could not read it (LibreEcho#356). */
#define LE_VOICE_AEC_GUARD_STATUS_PATH "/run/libreecho-audio/waked-aec.status"
#define LE_VOICE_AEC_GUARD_STATUS_INTERVAL_NS 10000000000ULL
#define LE_VOICE_AEC_GUARD_LOG_INTERVAL_NS 1000000000ULL
#define LE_VOICE_AEC_GUARD_STATUS_BYTES 1024U
/*
 * Delay tracking.  The echo should sit LE_VOICE_AEC_GUARD_TARGET_SAMPLES into
 * the filter: late enough that the speaker's own pre-ringing still fits, early
 * enough that the rest of the 200 ms tail models the room instead of plain
 * delay.  Once a second of playback (after two seconds to converge) the
 * filter's peak is read; a clear peak before 4 ms or after 22 ms moves the
 * reference cursor so the peak lands on the target.  Anywhere between is
 * fine for cancelling, and moving costs a filter reset.
 *
 * Every move resets the filter.  Its learned weights still hold the echo
 * at the old tap, and Speex takes many seconds to move it, so a filter kept
 * after a small move showed the same peak at the next check and the cursor
 * walked 10 ms a check (a real Echo went from 240 to 418 ms in two minutes
 * of music, with ERLE falling to 0 dB).  And holdback never goes past
 * LE_VOICE_AEC_GUARD_MAX_HOLDBACK_SAMPLES, far beyond any real echo path.
 */
#define LE_VOICE_AEC_GUARD_TARGET_SAMPLES 160U
#define LE_VOICE_AEC_GUARD_EARLY_SAMPLES 96U
#define LE_VOICE_AEC_GUARD_LATE_SAMPLES 192U
#define LE_VOICE_AEC_GUARD_STEADY_SAMPLES 48U
#define LE_VOICE_AEC_GUARD_MAX_HOLDBACK_SAMPLES 8000
#define LE_VOICE_AEC_GUARD_SETTLE_FRAMES 200U
#define LE_VOICE_AEC_GUARD_CHECK_FRAMES 100U
/*
 * A move needs a clear peak, so music the microphones barely pick up (or a
 * filter fitted to noise, whose biggest tap stands ~9-14 dB over the mean by
 * chance) never walks the cursor away.  Peak: tap energy over the mean tap
 * energy (18 dB; a converged filter on real echo shows 20-30+ dB).  On top,
 * either the filter is already removing echo (ERLE, mic over output energy
 * across the last check window, 6 dB = 4x) or the peak sat in the same place
 * (within LE_VOICE_AEC_GUARD_STEADY_SAMPLES) for LE_VOICE_AEC_GUARD_REPEAT_CHECKS checks in a
 * row.  The second way matters: an echo near the end of the tail can only be
 * modelled in part, so ERLE stays low (1.2 dB on a real Echo with the peak at
 * 184.5 ms, 23 dB clear) until the move it would be waiting for.  A chance
 * peak in noise does not stay put.
 */
#define LE_VOICE_AEC_GUARD_MIN_PEAK_RATIO 63.0f
#define LE_VOICE_AEC_GUARD_MIN_ERLE 4.0
#define LE_VOICE_AEC_GUARD_REPEAT_CHECKS 3U

/* Keeps the echo canceller from using a filter that belongs to a previous
 * playback session or to a reference stream that lost packets. Detection
 * behaviour is otherwise untouched: it never gates or delays the mic. */
struct le_voice_aec_guard {
    char status_path[108];
    int previous_active;
    unsigned int seen_discontinuities;
    unsigned int aec_resets;
    unsigned int edge_clears;
    unsigned int discontinuity_resets;
    unsigned int suppressed_logs;
    uint64_t last_log_ns;
    uint64_t last_status_ns;
    /* Delay tracking (see LE_VOICE_AEC_GUARD_TARGET_SAMPLES). */
    unsigned int frames_since_move;
    unsigned int delay_checks;
    unsigned int delay_moves;
    unsigned int delay_resets;
    int last_peak_sample;
    float last_peak_ratio;
    /* Where the clear peak sat at the last checks, and how many in a row. */
    int steady_peak_sample;
    unsigned int steady_peak_checks;
    /* Mic and output energy since the last delay check. */
    double window_mic;
    double window_clean;
    /* Echo removal over playback frames since the last status line:
     * energy before (mic) and after (clean) the canceller, and of the
     * reference.  ERLE = mic / clean; the near-end talker counts as echo
     * that was not removed, so it reads low while someone speaks. */
    double meter_mic;
    double meter_clean;
    double meter_ref;
    uint64_t meter_samples;
    float erle_db;
    float mic_dbfs;
    float ref_dbfs;
};

void le_voice_aec_guard_init(struct le_voice_aec_guard *guard,
                             const char *status_path);
/* Call once per mic frame, after the reference was drained and before AEC
 * runs. Returns 1 if the AEC was reset. */
int le_voice_aec_guard_update(struct le_voice_aec_guard *guard,
                              struct le_voice_aec *aec,
                              struct le_voice_reference *reference,
                              int reference_active,
                              uint64_t now_ns);
/*
 * Call once per playback frame after the canceller ran: feeds the ERLE meter
 * and, once a second, re-centres the echo in the filter (may shift the
 * reference cursor and reset the canceller; returns 1 when it moved).
 */
int le_voice_aec_guard_track(struct le_voice_aec_guard *guard,
                             struct le_voice_aec *aec,
                             struct le_voice_reference *reference,
                             const int16_t *microphone,
                             const int16_t *far_end,
                             const int16_t *clean,
                             unsigned int samples,
                             uint64_t now_ns);
/* Rewrites the status file when due (or when force is set). */
void le_voice_aec_guard_status(struct le_voice_aec_guard *guard,
                               const struct le_voice_reference *reference,
                               int reference_active,
                               uint64_t aec_frames,
                               uint64_t now_ns,
                               int force);

#endif
