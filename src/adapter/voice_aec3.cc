#include "voice_aec3.h"

/* The library is built without debug dumps; its internal headers need this. */
#ifndef WEBRTC_APM_DEBUG_DUMP
#define WEBRTC_APM_DEBUG_DUMP 0
#endif

#include <api/audio/echo_canceller3_config.h>
#include <api/audio/echo_control.h>
#include <modules/audio_processing/aec3/echo_canceller3.h>
#include <modules/audio_processing/include/audio_processing.h>

#include <memory>
#include <new>

namespace {

constexpr int kRate = 16000;

using Apm = decltype(webrtc::AudioProcessingBuilder().Create());

/*
 * AEC3 is built with its stock config except the suppressor's upper-band
 * mask in normal (echo-dominant) operation.  With loud music it rarely
 * decides the near end dominates, so that mask decides how much 1-4 kHz
 * voice survives.  Scaling both thresholds by voice_scale lets more through:
 * on Echo recordings x4 kept ~6 dB more voice at 1-4 kHz for ~4 dB less music
 * removed there, with bass removal unchanged.  voice_scale 1 is stock.
 */
class Factory : public webrtc::EchoControlFactory {
 public:
  explicit Factory(int voice_scale) : voice_scale_(voice_scale) {}

  std::unique_ptr<webrtc::EchoControl> Create(int sample_rate_hz,
                                              int num_render_channels,
                                              int num_capture_channels) override {
    webrtc::EchoCanceller3Config config;

    config.suppressor.normal_tuning.mask_hf.enr_transparent *=
        static_cast<float>(voice_scale_);
    config.suppressor.normal_tuning.mask_hf.enr_suppress *=
        static_cast<float>(voice_scale_);
    webrtc::EchoCanceller3Config::Validate(&config);
    return std::unique_ptr<webrtc::EchoControl>(new webrtc::EchoCanceller3(
        config, sample_rate_hz, static_cast<size_t>(num_render_channels),
        static_cast<size_t>(num_capture_channels)));
  }

 private:
  int voice_scale_;
};

struct Aec3 {
  Apm apm;
  webrtc::AudioProcessing::Config config;
  int voice_scale;
  int channels;
};

void Apply(Aec3 *state, bool noise_suppression) {
  state->config.echo_canceller.enabled = true;
  state->config.echo_canceller.mobile_mode = false;
  state->config.high_pass_filter.enabled = true;
  state->config.noise_suppression.enabled = noise_suppression;
  state->config.noise_suppression.level =
      webrtc::AudioProcessing::Config::NoiseSuppression::kModerate;
  state->config.gain_controller1.enabled = false;
  state->config.gain_controller2.enabled = false;
  state->apm->ApplyConfig(state->config);
}

Apm Build(int voice_scale) {
  return webrtc::AudioProcessingBuilder()
      .SetEchoControlFactory(std::unique_ptr<webrtc::EchoControlFactory>(
          new Factory(voice_scale)))
      .Create();
}

int ClampScale(int voice_scale) {
  return voice_scale < 1 ? 1 : voice_scale > 8 ? 8 : voice_scale;
}

}  // namespace

extern "C" void *le_voice_aec3_create(int voice_scale) {
  Aec3 *state = new (std::nothrow) Aec3();

  if (!state)
    return nullptr;
  state->channels = 1;
  state->voice_scale = ClampScale(voice_scale);
  state->apm = Build(state->voice_scale);
  if (!state->apm) {
    delete state;
    return nullptr;
  }
  Apply(state, true);
  return state;
}

extern "C" void le_voice_aec3_set_noise_suppression(void *aec3, int enabled) {
  Aec3 *state = static_cast<Aec3 *>(aec3);

  if (state && state->config.noise_suppression.enabled != (enabled != 0))
    Apply(state, enabled != 0);
}

extern "C" int le_voice_aec3_set_voice_scale(void *aec3, int voice_scale) {
  Aec3 *state = static_cast<Aec3 *>(aec3);
  Apm apm;

  if (!state)
    return -1;
  voice_scale = ClampScale(voice_scale);
  if (voice_scale == state->voice_scale)
    return 0;
  apm = Build(voice_scale);
  if (!apm)
    return -1;
  state->apm = apm;
  state->voice_scale = voice_scale;
  state->apm->ApplyConfig(state->config);
  return 0;
}

extern "C" int le_voice_aec3_process(void *aec3, const int16_t *microphone,
                                     const int16_t *reference,
                                     int16_t *output) {
  Aec3 *state = static_cast<Aec3 *>(aec3);
  webrtc::StreamConfig stream(kRate, 1);
  int16_t reference_out[kRate / 100];

  if (!state || !microphone || !reference || !output)
    return -1;
  if (state->apm->ProcessReverseStream(reference, stream, stream,
                                       reference_out) != 0)
    return -1;
  state->apm->set_stream_delay_ms(0);
  return state->apm->ProcessStream(microphone, stream, stream, output) == 0
             ? 0
             : -1;
}

extern "C" void *le_voice_aec3_create_lanes(int voice_scale, int channels) {
  Aec3 *state;

  if (channels < 1 || channels > LE_VOICE_AEC3_MAX_LANES)
    return nullptr;
  state = new (std::nothrow) Aec3();
  if (!state)
    return nullptr;
  state->channels = channels;
  state->voice_scale = ClampScale(voice_scale);
  state->apm = Build(state->voice_scale);
  if (!state->apm) {
    delete state;
    return nullptr;
  }
  /* Without this the APM mixes the capture down to one channel. */
  state->config.pipeline.multi_channel_capture = true;
  state->config.echo_canceller.enabled = true;
  state->config.echo_canceller.mobile_mode = false;
  state->config.high_pass_filter.enabled = false;
  state->config.noise_suppression.enabled = false;
  state->config.gain_controller1.enabled = false;
  state->config.gain_controller2.enabled = false;
  state->apm->ApplyConfig(state->config);
  return state;
}

extern "C" int le_voice_aec3_process_lanes(void *aec3,
                                           const int16_t *microphones,
                                           const int16_t *reference,
                                           int16_t *output) {
  Aec3 *state = static_cast<Aec3 *>(aec3);
  int16_t reference_out[kRate / 100];

  if (!state || !microphones || !reference || !output)
    return -1;
  webrtc::StreamConfig render(kRate, 1);
  webrtc::StreamConfig capture(kRate, static_cast<size_t>(state->channels));
  if (state->apm->ProcessReverseStream(reference, render, render,
                                       reference_out) != 0)
    return -1;
  state->apm->set_stream_delay_ms(0);
  return state->apm->ProcessStream(microphones, capture, capture, output) == 0
             ? 0
             : -1;
}

extern "C" int le_voice_aec3_stats(void *aec3, double *erle_db,
                                   int *delay_ms) {
  Aec3 *state = static_cast<Aec3 *>(aec3);

  if (!state || !erle_db || !delay_ms)
    return -1;
  webrtc::AudioProcessingStats stats = state->apm->GetStatistics();
  *erle_db = stats.echo_return_loss_enhancement
                 ? *stats.echo_return_loss_enhancement
                 : -1.0;
  *delay_ms = stats.delay_ms ? *stats.delay_ms : -1;
  return 0;
}

extern "C" void le_voice_aec3_destroy(void *aec3) {
  delete static_cast<Aec3 *>(aec3);
}
