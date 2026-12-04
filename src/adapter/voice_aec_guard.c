#define _POSIX_C_SOURCE 200809L

#include "voice_aec_guard.h"

#include <math.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

void le_voice_aec_guard_init(struct le_voice_aec_guard *guard,
                             const char *status_path)
{
    if (!guard)
        return;
    memset(guard, 0, sizeof(*guard));
    snprintf(guard->status_path, sizeof(guard->status_path), "%s",
             status_path ? status_path : "");
}

static void guard_log(struct le_voice_aec_guard *guard, uint64_t now_ns,
                      const char *why, unsigned int discontinuities)
{
    if (guard->last_log_ns != 0 &&
        now_ns - guard->last_log_ns < LE_VOICE_AEC_GUARD_LOG_INTERVAL_NS) {
        ++guard->suppressed_logs;
        return;
    }
    fprintf(stderr,
            "waked: %s t=%llus aec_resets=%u ref_discontinuities=%u "
            "(+%u more events since last line)\n",
            why, (unsigned long long)(now_ns / 1000000000ULL),
            guard->aec_resets, discontinuities, guard->suppressed_logs);
    guard->suppressed_logs = 0;
    guard->last_log_ns = now_ns;
}

int le_voice_aec_guard_update(struct le_voice_aec_guard *guard,
                              struct le_voice_aec *aec,
                              struct le_voice_reference *reference,
                              int reference_active,
                              uint64_t now_ns)
{
    const char *why = NULL;
    int cleared = 0;

    if (!guard || !aec || !reference)
        return 0;
    if (reference_active && !guard->previous_active) {
        /* Playback start after idle: nothing read the reference while idle,
         * so the cursor is wherever the last session left it.  Place it by
         * the engine's clock at the delay learned last time.  The filter
         * itself is kept: the speaker-to-mic path is the same as in the
         * previous session, so its weights are a better start than a cold,
         * unconverged one. */
        le_voice_reference_anchor(reference, now_ns);
        ++guard->edge_clears;
        guard->frames_since_move = 0;
        guard->window_mic = guard->window_clean = 0.0;
        cleared = 1;
    }
    if (reference->discontinuities != guard->seen_discontinuities) {
        /* The reference dropped what it had when it saw the gap; place the
         * cursor again and start the filter over. */
        guard->seen_discontinuities = reference->discontinuities;
        ++guard->discontinuity_resets;
        le_voice_reference_anchor(reference, now_ns);
        guard->frames_since_move = 0;
        guard->window_mic = guard->window_clean = 0.0;
        why = "AEC reset: reference sequence gap";
    }
    guard->previous_active = reference_active;
    if (!why) {
        if (cleared)
            guard_log(guard, now_ns,
                      "reference placed at playback start (AEC kept)",
                      reference->discontinuities);
        return 0;
    }
    le_voice_aec_reset(aec);
    ++guard->aec_resets;
    guard_log(guard, now_ns, why, reference->discontinuities);
    return 1;
}

static double frame_energy(const int16_t *samples, unsigned int count)
{
    double energy = 0.0;
    unsigned int i;

    for (i = 0; i < count; ++i)
        energy += (double)samples[i] * (double)samples[i];
    return energy;
}

int le_voice_aec_guard_track(struct le_voice_aec_guard *guard,
                             struct le_voice_aec *aec,
                             struct le_voice_reference *reference,
                             const int16_t *microphone,
                             const int16_t *far_end,
                             const int16_t *clean,
                             unsigned int samples,
                             uint64_t now_ns)
{
    unsigned int peak = 0;
    float ratio = 0.0f;
    int64_t delta;
    unsigned int distance;
    char line[160];

    if (!guard || !aec || !reference)
        return 0;
    if (microphone && far_end && clean && samples > 0) {
        double mic_energy = frame_energy(microphone, samples);
        double clean_energy = frame_energy(clean, samples);

        guard->meter_mic += mic_energy;
        guard->meter_clean += clean_energy;
        guard->meter_ref += frame_energy(far_end, samples);
        guard->meter_samples += samples;
        guard->window_mic += mic_energy;
        guard->window_clean += clean_energy;
    }
    ++guard->frames_since_move;
    if (guard->frames_since_move < LE_VOICE_AEC_GUARD_SETTLE_FRAMES ||
        (guard->frames_since_move - LE_VOICE_AEC_GUARD_SETTLE_FRAMES) %
                LE_VOICE_AEC_GUARD_CHECK_FRAMES != 0)
        return 0;
    {
        int removing = guard->window_mic >
                       guard->window_clean * LE_VOICE_AEC_GUARD_MIN_ERLE;

        guard->window_mic = guard->window_clean = 0.0;
        if (le_voice_aec_impulse_peak(aec, &peak, &ratio) < 0)
            return 0;
        ++guard->delay_checks;
        guard->last_peak_sample = (int)peak;
        guard->last_peak_ratio = ratio;
        if (ratio < LE_VOICE_AEC_GUARD_MIN_PEAK_RATIO) {
            guard->steady_peak_checks = 0;
            return 0;
        }
        if (guard->steady_peak_checks > 0 &&
            abs((int)peak - guard->steady_peak_sample) <=
                (int)LE_VOICE_AEC_GUARD_TOLERANCE_SAMPLES) {
            ++guard->steady_peak_checks;
        } else {
            guard->steady_peak_sample = (int)peak;
            guard->steady_peak_checks = 1;
        }
        if (!removing &&
            guard->steady_peak_checks < LE_VOICE_AEC_GUARD_REPEAT_CHECKS)
            return 0;
    }
    delta = (int64_t)peak - (int64_t)LE_VOICE_AEC_GUARD_TARGET_SAMPLES;
    distance = (unsigned int)(delta < 0 ? -delta : delta);
    if (distance <= LE_VOICE_AEC_GUARD_TOLERANCE_SAMPLES)
        return 0;
    /* Peak later than the target: the reference leads the echo by too
     * much, so read older reference (move the cursor back), and the other
     * way round. */
    le_voice_reference_shift(reference, -delta);
    ++guard->delay_moves;
    guard->steady_peak_checks = 0;
    guard->window_mic = guard->window_clean = 0.0;
    if (distance > LE_VOICE_AEC_GUARD_RESET_SAMPLES) {
        le_voice_aec_reset(aec);
        ++guard->aec_resets;
        ++guard->delay_resets;
        guard->frames_since_move = 0;
    } else {
        /* Small drift: the weights are nearly right, give them a second. */
        guard->frames_since_move = LE_VOICE_AEC_GUARD_SETTLE_FRAMES -
                                   LE_VOICE_AEC_GUARD_CHECK_FRAMES;
    }
    snprintf(line, sizeof(line),
             "AEC delay: echo peak at %.1f ms (%.0f dB clear), reference "
             "moved %+.1f ms, holdback now %.1f ms%s",
             peak / 16.0, 10.0 * log10((double)ratio), -delta / 16.0,
             reference->holdback_samples / 16.0,
             distance > LE_VOICE_AEC_GUARD_RESET_SAMPLES ? ", filter reset"
                                                          : "");
    guard_log(guard, now_ns, line, reference->discontinuities);
    return 1;
}

static float power_db(double energy, uint64_t samples)
{
    double mean;

    if (samples == 0)
        return -120.0f;
    mean = energy / (double)samples / (32768.0 * 32768.0);
    return mean > 1e-12 ? (float)(10.0 * log10(mean)) : -120.0f;
}

void le_voice_aec_guard_status(struct le_voice_aec_guard *guard,
                               const struct le_voice_reference *reference,
                               int reference_active,
                               uint64_t aec_frames,
                               uint64_t now_ns,
                               int force)
{
    char text[LE_VOICE_AEC_GUARD_STATUS_BYTES];
    char tmp[sizeof(guard->status_path) + 8];
    FILE *file;
    int length;

    if (!guard || !reference || guard->status_path[0] == '\0')
        return;
    if (!force && guard->last_status_ns != 0 &&
        now_ns - guard->last_status_ns <
            LE_VOICE_AEC_GUARD_STATUS_INTERVAL_NS)
        return;
    guard->last_status_ns = now_ns ? now_ns : 1;
    /* The meter covers playback since the last line; with none, the last
     * measured values stand. */
    if (guard->meter_samples >= 16000U) {
        guard->mic_dbfs = power_db(guard->meter_mic, guard->meter_samples);
        guard->ref_dbfs = power_db(guard->meter_ref, guard->meter_samples);
        guard->erle_db = guard->meter_clean > 0.0
                             ? (float)(10.0 * log10(guard->meter_mic /
                                                    guard->meter_clean))
                             : 0.0f;
        guard->meter_mic = guard->meter_clean = guard->meter_ref = 0.0;
        guard->meter_samples = 0;
    }
    length = snprintf(text, sizeof(text),
                      "ref_packets=%u\nref_malformed=%u\n"
                      "ref_underflows=%u\nref_discontinuities=%u\n"
                      "ref_overruns=%u\nref_active=%d\naec_frames=%llu\n"
                      "aec_resets=%u\nref_edge_clears=%u\n"
                      "aec_discontinuity_resets=%u\n"
                      "erle_db=%.1f\nmic_dbfs=%.1f\nref_dbfs=%.1f\n"
                      "holdback_ms=%.1f\necho_peak_ms=%.1f\n"
                      "echo_peak_clear_db=%.1f\ndelay_checks=%u\n"
                      "delay_moves=%u\ndelay_resets=%u\n"
                      "ref_anchors=%u\n",
                      reference->packets, reference->malformed_packets,
                      reference->underflows, reference->discontinuities,
                      reference->overruns, reference_active ? 1 : 0,
                      (unsigned long long)aec_frames, guard->aec_resets,
                      guard->edge_clears, guard->discontinuity_resets,
                      guard->erle_db, guard->mic_dbfs, guard->ref_dbfs,
                      reference->holdback_samples / 16.0,
                      guard->last_peak_sample / 16.0,
                      guard->last_peak_ratio > 0.0f
                          ? 10.0 * log10((double)guard->last_peak_ratio)
                          : 0.0,
                      guard->delay_checks, guard->delay_moves,
                      guard->delay_resets, reference->anchors);
    if (length <= 0 || (size_t)length >= sizeof(text))
        return;
    snprintf(tmp, sizeof(tmp), "%s.tmp", guard->status_path);
    file = fopen(tmp, "w");
    if (!file)
        return;
    if (fwrite(text, 1, (size_t)length, file) != (size_t)length ||
        fclose(file) != 0) {
        unlink(tmp);
        return;
    }
    if (rename(tmp, guard->status_path) < 0)
        unlink(tmp);
}
