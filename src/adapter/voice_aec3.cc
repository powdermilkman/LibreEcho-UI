#include "voice_aec3.h"

#include <modules/audio_processing/include/audio_processing.h>

#include <new>

namespace {

constexpr int kRate = 16000;

using Apm = decltype(webrtc::AudioProcessingBuilder().Create());

struct Aec3 {
  Apm apm;
  webrtc::AudioProcessing::Config config;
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

}  // namespace

extern "C" void *le_voice_aec3_create(void) {
  Aec3 *state = new (std::nothrow) Aec3();

  if (!state)
    return nullptr;
  state->apm = webrtc::AudioProcessingBuilder().Create();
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
