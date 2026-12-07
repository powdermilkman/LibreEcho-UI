/*
 * LE_AUDIO_SINK/1 companion bridge — pinned RC1 Sendspin SDK binding.
 *
 * SdkPlayerListener implements the SDK's PlayerRoleListener and forwards each
 * callback into an EngineSinkSession. It is the thin, testable layer named by
 * the landed UI AGENTS.md C++20 companion exception:
 *
 *   on_audio_write (SDK sync thread)  -> session.write()  (acked BYTES)
 *   on_stream_start / on_stream_end   -> session.start_stream() / session control
 *   main-loop feedback pump           -> session.poll() -> role->notify_audio_played()
 *
 * Threading mirrors the SDK contract exactly: on_audio_write() runs on the sync
 * task's background thread; the start/end callbacks and the feedback pump run on
 * the main loop. EngineSinkSession serializes the two with a bounded per-op
 * timeout, so the main loop is never blocked for more than one short op.
 *
 * notify_audio_played() contract (derived from the pinned source + protocol):
 *
 *   The SDK's sync task (sync_task.cpp process_playback_progress()) does
 *
 *       new_audio_client_playtime = finish_timestamp + frames_to_us(buffered_frames)
 *
 *   where buffered_frames is (frames this sink ACCEPTED - frames it reported
 *   PLAYED). So the timestamp passed for a reported played count must be the
 *   finish time of exactly those played frames, or the SDK double-counts the
 *   still-buffered audio ("double finish-delay").
 *
 *   The engine's PROGRESS reply publishes:
 *     * played_frames     — hardware-played source cursor (what we report);
 *     * submitted_frames  — cumulative frames handed to the hardware timeline;
 *     * finish_us         — estimated finish of the last SUBMITTED source frame.
 *
 *   finish_us is the end of the whole submitted tail, NOT of the played cursor.
 *   The played cursor's own finish is therefore
 *
 *       played_finish_us = finish_us - frames_to_us(submitted_frames - played_frames)
 *
 *   (the still-in-flight hardware frames). Reporting the played delta against
 *   this timestamp makes the SDK's own arithmetic land on the true buffer
 *   endpoint (finish_us + frames_to_us(queued)), and reports nothing the engine
 *   has not actually played — no enqueue-as-playback, no fabricated DAC time.
 *
 *   The report is emitted exactly once per played-cursor advance, including the
 *   final natural tail: the engine keeps publishing progress for a FINISHed
 *   generation, so the last frames played are reported as the cursor reaches the
 *   exact tail.
 *
 *   When the engine has never published a finish forecast (an unmeasured
 *   speaker chain keeps its timing uncalibrated), the played prefix is still
 *   reported, stamped with the local sample time: an approximation that misses
 *   the chain's unmeasured output delay. Suppressing the report instead
 *   deadlocks the SDK (initial_decode only clears on a nonzero played count),
 *   so such a chain stays silent. Once the engine has forecast a finish, the
 *   chain is calibrated and a later gap in the horizon, or a timing ERROR
 *   (xrun, reconcile), stays fail closed: nothing is reported until a valid
 *   horizon returns.
 *
 * This header has the SDK dependency and is compiled only by the companion's
 * own opt-in target, never by the C99 daemon or the dependency-free suite.
 */

#ifndef LIBREECHO_SENDPIN_SDK_PLAYER_LISTENER_H
#define LIBREECHO_SENDPIN_SDK_PLAYER_LISTENER_H

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <thread>
#include <vector>

#include <sendspin/player_role.h>

#include "engine_sink_session.h"
#include "pcm_mute.h"
#include "volume_bridge.h"

namespace libreecho {
namespace sendspin {

class SdkPlayerListener : public ::sendspin::PlayerRoleListener {
public:
    SdkPlayerListener(EngineSinkSession& session, ::sendspin::PlayerRole* role)
        : session_(session), role_(role) {}

    void set_role(::sendspin::PlayerRole* role) { std::lock_guard<std::recursive_mutex> guard(mu_); role_ = role; }

    // Main loop only, like every VolumeBridge call; set before client start.
    void set_volume_bridge(VolumeBridge* bridge) { volume_ = bridge; }

    // --- SDK sync thread ---------------------------------------------------

    // Returns the engine-acknowledged BYTES (whole frames, <= length). Bytes
    // merely queued to the kernel, or never credited before the deadline, are
    // never counted; the SDK re-issues the unaccepted tail.
    size_t on_audio_write(uint8_t* data, size_t length,
                          uint32_t timeout_ms) override {
        bool full = false;
        const size_t accepted = write_locked(data, length, timeout_ms, &full);
        // A full engine queue frees a period at a time. Wait a little before
        // the SDK offers again (outside the lock, so feedback keeps flowing):
        // offering at once only floods the engine with refusals.
        if (full && accepted < length && timeout_ms > 0)
            std::this_thread::sleep_for(std::chrono::milliseconds(
                std::min<uint32_t>(timeout_ms, kFullBackoffMs)));
        return accepted;
    }

    static constexpr uint32_t kFullBackoffMs = 4;

    // --- SDK main loop -----------------------------------------------------

    // One diagnostic line per start outcome (#392): no line at all means the
    // server never sent a stream start; a line means the engine answered.
    void log_start_result(const char* what, uint64_t n, SinkResult r) const {
        char engine[96];
        if (r == SinkResult::Ok)
            std::snprintf(engine, sizeof engine, "ok");
        else if (r == SinkResult::Timeout)
            std::snprintf(engine, sizeof engine, "timeout (open still in flight)");
        else
            std::snprintf(engine, sizeof engine, "failed: result %d error %u",
                          static_cast<int>(r), static_cast<unsigned>(session_.last_error()));
        std::fprintf(stderr, "sendspind: %s #%llu -> engine %s generation %u\n", what,
                     static_cast<unsigned long long>(n), engine,
                     static_cast<unsigned>(session_.generation()));
    }

    void on_stream_start() override {
        std::lock_guard<std::recursive_mutex> guard(mu_);
        have_boundary_ = false;
        pending_finish_ = false;
        reset_feedback_locked();
        mute_.reset_stream();
        ++stream_starts_;
        // The engine may still be opening its PCM; a timed-out OPEN stays in
        // flight and the feedback loop resumes it (bounded per call).
        const SinkResult started = session_.start_stream();
        log_start_result("stream start", stream_starts_, started);
        pending_start_ = started == SinkResult::Timeout;
        // Any other failure keeps the SDK stream open with no generation: retry
        // from the feedback pump within the bounded re-arm budget.
        if (started != SinkResult::Ok && !pending_start_) session_.request_rearm("stream start");
    }

    // Requires the authenticated downstream SDK lifecycle patches. Natural
    // completion must FINISH rather than CANCEL; removal also cancels a tail
    // that has already been FINISHed but has not reached the hardware playhead.
    void on_stream_end(::sendspin::SendspinStreamEndReason reason) override {
        std::lock_guard<std::recursive_mutex> guard(mu_);
        ++stream_ends_;
        pending_start_ = false;
        if (reason == ::sendspin::SendspinStreamEndReason::NATURAL)
            std::fprintf(stderr, "sendspind: stream end #%llu reason natural\n",
                         static_cast<unsigned long long>(stream_ends_));
        else
            std::fprintf(stderr, "sendspind: stream end #%llu reason other(%d)\n",
                         static_cast<unsigned long long>(stream_ends_), static_cast<int>(reason));
        if (reason == ::sendspin::SendspinStreamEndReason::NATURAL) {
            pending_finish_ = session_.stop_stream() != SinkResult::Ok;
        } else {
            pending_finish_ = false;
            session_.cancel_stream();
        }
    }

    // Server mute silences Sendspin audio only (alarms, timers and voice
    // still play), ramping from the next frame the engine accepts.
    void on_mute_changed(bool muted) override {
        std::lock_guard<std::recursive_mutex> guard(mu_);
        mute_.set_muted(muted, session_.accepted_frames());
    }

    // Server volume is the device master volume, set through audiod. Not
    // under mu_: a slow audiod must never stall the sync thread's writes.
    // If audiod refuses, the next local poll reports the real device level.
    void on_volume_changed(uint8_t volume) override {
        if (volume_ != nullptr && !volume_->apply_server_volume(volume)) volume_->forget();
    }

    bool muted() const { std::lock_guard<std::recursive_mutex> guard(mu_); return mute_.muted(); }

    // Informational main-loop notification only. Fencing here is too late:
    // the sync thread may already have delivered post-seek PCM.
    void on_stream_clear() override {}

    uint32_t on_stream_boundary(uint32_t token) override {
        std::lock_guard<std::recursive_mutex> guard(mu_);
        if (have_boundary_ && token == boundary_token_) return 0;
        have_boundary_ = true;
        boundary_token_ = token;
        if (!session_.streaming()) return 0;
        const uint64_t accepted = session_.accepted_frames();
        if (accepted < reported_frames_ || accepted - reported_frames_ > UINT32_MAX) {
            session_.request_rearm("boundary accounting");
            return 0;
        }
        // Retire the old generation's *SDK accounting*, not hardware playback.
        // CANCEL discards unrendered frames only; already submitted hardware
        // frames remain untouched. Those frames are abandoned from this stream's
        // feedback ledger, never falsely emitted via notify_audio_played().
        // New-generation timing still includes the real hardware horizon.
        const uint32_t retired = static_cast<uint32_t>(accepted - reported_frames_);
        if (session_.cancel_stream() != SinkResult::Ok) {
            // Nothing verifiably retired; re-arm a fresh generation instead.
            session_.request_rearm("boundary cancel");
            return 0;
        }
        reset_feedback_locked();
        mute_.reset_stream();
        const SinkResult started = session_.start_stream();
        pending_start_ = started == SinkResult::Timeout;
        if (started != SinkResult::Ok && !pending_start_) session_.request_rearm("boundary restart");
        return retired;
    }

    // Frequency (Hz) the engine reports frames in; the frozen ABI is 48 kHz.
    static constexpr uint32_t kRateHz = LE_AUDIO_SINK_OUTPUT_RATE;

    // frames -> microseconds, checked against 64-bit overflow.
    static bool frames_to_us(uint64_t frames, uint64_t* out_us) {
        if (frames > UINT64_MAX / 1000000u) return false;
        *out_us = frames * 1000000u / kRateHz;
        return true;
    }

    // Derive the finish time of the played cursor from an engine timing sample.
    // Returns false (never a fabricated value) when the sample is invalid, the
    // cursors are inconsistent, or the back-off would underflow.
    static bool derive_played_finish_us(const EngineSinkTiming& timing,
                                        int64_t* out_finish_us) {
        if (!timing.valid || timing.finish_us == 0) return false;
        if (timing.submitted_frames < timing.played_frames) return false;
        const uint64_t in_flight = timing.submitted_frames - timing.played_frames;
        uint64_t in_flight_us = 0;
        if (!frames_to_us(in_flight, &in_flight_us)) return false;
        if (in_flight_us > timing.finish_us || timing.finish_us > INT64_MAX) return false;
        *out_finish_us = static_cast<int64_t>(timing.finish_us - in_flight_us);
        return true;
    }

    // Main-loop feedback pump: report the engine's played-cursor delta with the
    // finish time of exactly those played frames (see the file header).
    // Returns true when a report was made.
    bool pump_feedback() {
        std::lock_guard<std::recursive_mutex> guard(mu_);
        if (role_ == nullptr) return false;
        // The engine dropped the live generation under a still-open SDK stream
        // (for example a PCM error while voice output held the speaker). Open a
        // successor so playback resumes without the server restarting the stream.
        // The feedback ledger restarts with the successor's own played cursor.
        if (session_.rearm_pending() && session_.rearm_stream() == SinkResult::Ok) {
            reset_feedback_locked();
            mute_.reset_stream();
        }
        if (pending_start_) {
            const auto result = session_.start_stream();
            if (result == SinkResult::Timeout) return false;
            // Logged once, on the transition out of the in-flight state.
            log_start_result("pending stream start resolved", stream_starts_, result);
            pending_start_ = false;
            if (result != SinkResult::Ok) {
                session_.request_rearm("stream start");
                return false;
            }
        }
        if (pending_finish_) {
            const auto result = session_.stop_stream();
            if (result == SinkResult::Ok || result == SinkResult::NotOpen) pending_finish_ = false;
            else return false;
        }
        EngineSinkTiming timing{};
        if (session_.poll(&timing) != SinkResult::Ok) return false;
        // A physically played tail may have its CREDIT held for the SDK's
        // identical retry. Report only the known acknowledged source prefix;
        // derive that prefix's finish time from the same engine endpoint.
        timing.played_frames = std::min(timing.played_frames, session_.accepted_frames());
        if (timing.played_frames < reported_frames_) return false;
        const uint64_t delta = timing.played_frames - reported_frames_;
        if (delta == 0) return false;
        int64_t finish_us = 0;
        if (timing.valid && timing.finish_us != 0) {
            horizon_seen_ = true;
            if (!derive_played_finish_us(timing, &finish_us)) return false;
        } else {
            // A calibrated engine (it has forecast before) or an explicit
            // timing ERROR: the gap is transient, so never fabricate a finish.
            if (timing.error || horizon_seen_) return false;
            // The engine reports TIMING_INVALID while its speaker chain's output
            // latency is unmeasured. Refusing the report too would deadlock the
            // SDK: initial_decode only clears on a nonzero played count, so it
            // would send priming silence forever and no announcement would open
            // the sink. Report the played prefix with the sample time as its
            // finish, the closest estimate available without a forecast.
            finish_us = now_monotonic_us();
        }
        if (finish_us < last_report_timestamp_us_) return false;  // never regress
        const uint64_t chunk =
            std::min<uint64_t>(delta, static_cast<uint64_t>(UINT32_MAX));
        role_->notify_audio_played(static_cast<uint32_t>(chunk), finish_us);
        reported_frames_ += chunk;
        last_report_timestamp_us_ = finish_us;
        last_report_frames_ = static_cast<uint32_t>(chunk);
        ++report_count_;
        return true;
    }

    // Explicit natural end (companion control path; not the ambiguous callback).
    SinkResult stop_stream(bool* completed_out = nullptr) {
        std::lock_guard<std::recursive_mutex> guard(mu_);
        return session_.stop_stream(completed_out);
    }

    uint64_t reported_frames() const { std::lock_guard<std::recursive_mutex> guard(mu_); return reported_frames_; }
    uint64_t stream_starts() const { std::lock_guard<std::recursive_mutex> guard(mu_); return stream_starts_; }
    uint64_t stream_ends() const { std::lock_guard<std::recursive_mutex> guard(mu_); return stream_ends_; }
    // Observability for tests (and truthful status): the pair last handed to
    // notify_audio_played().
    uint32_t last_report_frames() const { std::lock_guard<std::recursive_mutex> guard(mu_); return last_report_frames_; }
    int64_t last_report_timestamp_us() const { std::lock_guard<std::recursive_mutex> guard(mu_); return last_report_timestamp_us_; }
    uint64_t report_count() const { std::lock_guard<std::recursive_mutex> guard(mu_); return report_count_; }
    // A stream is open on the engine sink (between stream start and its end).
    bool streaming() const { std::lock_guard<std::recursive_mutex> guard(mu_); return session_.streaming(); }

private:
    // CLOCK_MONOTONIC microseconds, the domain the engine's finish_us uses.
    static int64_t now_monotonic_us() {
        return static_cast<int64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
                                        std::chrono::steady_clock::now().time_since_epoch())
                                        .count());
    }
    size_t write_locked(uint8_t* data, size_t length, uint32_t timeout_ms, bool* full) {
        std::lock_guard<std::recursive_mutex> guard(mu_);
        if (!session_.streaming()) return 0;
        size_t accepted;
        // Source-only mute, applied to a copy: the SDK re-presents frames the
        // engine did not accept, so the input must stay unscaled.
        const size_t frames = length / LE_AUDIO_SINK_BYTES_PER_FRAME;
        if (frames != 0 && (mute_.muted() || mute_.gain_at(session_.accepted_frames()) !=
                                                 PcmMute::kUnity)) {
            scratch_.resize(frames * LE_AUDIO_SINK_OUTPUT_CHANNELS);
            std::memcpy(scratch_.data(), data, frames * LE_AUDIO_SINK_BYTES_PER_FRAME);
            mute_.apply(scratch_.data(), scratch_.data(), frames,
                        LE_AUDIO_SINK_OUTPUT_CHANNELS, session_.accepted_frames());
            accepted = session_.write(reinterpret_cast<uint8_t*>(scratch_.data()),
                                      frames * LE_AUDIO_SINK_BYTES_PER_FRAME, timeout_ms);
        } else {
            accepted = session_.write(data, length, timeout_ms);
        }
        *full = session_.last_write_full();
        return accepted;
    }

    void reset_feedback_locked() {
        reported_frames_ = 0;
        last_report_timestamp_us_ = 0;
        last_report_frames_ = 0;
        report_count_ = 0;
    }
    mutable std::recursive_mutex mu_;
    bool pending_finish_ = false;
    bool pending_start_ = false;
    bool have_boundary_ = false;
    uint32_t boundary_token_ = 0;
    EngineSinkSession& session_;
    ::sendspin::PlayerRole* role_ = nullptr;
    uint64_t reported_frames_ = 0;
    uint32_t last_report_frames_ = 0;
    int64_t last_report_timestamp_us_ = 0;
    uint64_t report_count_ = 0;
    // The engine has published a finish forecast on this session, so its
    // chain is calibrated. Deliberately not reset per stream: calibration is
    // a property of the speaker chain, not of one stream.
    bool horizon_seen_ = false;
    uint64_t stream_starts_ = 0;
    uint64_t stream_ends_ = 0;
    PcmMute mute_;
    std::vector<int16_t> scratch_;
    VolumeBridge* volume_ = nullptr;
};

}  // namespace sendspin
}  // namespace libreecho

#endif  // LIBREECHO_SENDPIN_SDK_PLAYER_LISTENER_H
