// Replay an aec-capture (see aec_analyze.py) through WebRTC's AEC3, offline,
// to compare it with waked's Speex canceller (aec_replay.c) on the same audio.
//
// Writes CAPTURE-aec3[-ns].wav and prints echo removed (mic energy over
// output energy, playback frames only) in the same three bands as
// aec_replay, for: AEC3 alone, AEC3 + its noise suppressor, and AEC3 + the
// same 150 Hz low cut waked uses.  Also prints the CPU time per 10 ms frame
// on this machine.
//
// Needs webrtc-audio-processing 1.x or 2.x (brew install webrtc-audio-processing):
//   c++ -std=c++17 -O2 tools/dev/aec3_replay.cc \
//       $(pkg-config --cflags --libs webrtc-audio-processing-2 2>/dev/null || \
//         pkg-config --cflags --libs webrtc-audio-processing-1) -o aec3_replay
// Usage: aec3_replay CAPTURE.raw [stream_delay_ms]
#include <modules/audio_processing/include/audio_processing.h>

#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace {

constexpr int kRate = 16000;
constexpr int kFrame = 160;
constexpr int kChannels = 4;

struct Biquad {
  double b0 = 0, b1 = 0, b2 = 0, a1 = 0, a2 = 0, z1 = 0, z2 = 0;
  double Run(double x) {
    double y = b0 * x + z1;
    z1 = b1 * x - a1 * y + z2;
    z2 = b2 * x - a2 * y;
    return y;
  }
};

Biquad Make(double hz, double q, bool high) {
  Biquad f;
  double w = 2.0 * M_PI * hz / kRate, c = std::cos(w);
  double alpha = std::sin(w) / (2.0 * q), a0 = 1.0 + alpha;
  f.b0 = (high ? (1.0 + c) : (1.0 - c)) / 2.0 / a0;
  f.b1 = (high ? -(1.0 + c) : (1.0 - c)) / a0;
  f.b2 = f.b0;
  f.a1 = -2.0 * c / a0;
  f.a2 = (1.0 - alpha) / a0;
  return f;
}

struct Meter {
  Biquad low = Make(250, 0.7071, false), mid = Make(1000, 0.7071, false);
  double e[3] = {0, 0, 0};
  void Add(double x, bool count) {
    double l = low.Run(x), m = mid.Run(x);
    if (!count) return;
    e[0] += l * l;
    e[1] += (m - l) * (m - l);
    e[2] += (x - m) * (x - m);
  }
};

void WriteWav(const std::string& path, const std::vector<int16_t>& pcm) {
  FILE* f = std::fopen(path.c_str(), "wb");
  if (!f) return;
  uint32_t bytes = pcm.size() * 2, riff = 36 + bytes, fmt = 16, rate = kRate,
           byte_rate = kRate * 2;
  uint16_t one = 1, align = 2, bits = 16;
  std::fwrite("RIFF", 1, 4, f); std::fwrite(&riff, 4, 1, f);
  std::fwrite("WAVEfmt ", 1, 8, f); std::fwrite(&fmt, 4, 1, f);
  std::fwrite(&one, 2, 1, f); std::fwrite(&one, 2, 1, f);
  std::fwrite(&rate, 4, 1, f); std::fwrite(&byte_rate, 4, 1, f);
  std::fwrite(&align, 2, 1, f); std::fwrite(&bits, 2, 1, f);
  std::fwrite("data", 1, 4, f); std::fwrite(&bytes, 4, 1, f);
  std::fwrite(pcm.data(), 2, pcm.size(), f);
  std::fclose(f);
}

}  // namespace

int main(int argc, char** argv) {
  if (argc < 2) {
    std::fprintf(stderr, "usage: %s CAPTURE.raw [stream_delay_ms]\n", argv[0]);
    return 2;
  }
  int delay_ms = argc > 2 ? std::atoi(argv[2]) : 0;
  FILE* f = std::fopen(argv[1], "rb");
  if (!f) { std::perror(argv[1]); return 1; }
  std::vector<int16_t> data;
  int16_t buf[4096];
  size_t n;
  while ((n = std::fread(buf, 2, 4096, f)) > 0) data.insert(data.end(), buf, buf + n);
  std::fclose(f);
  size_t frames = data.size() / kChannels;
  frames -= frames % kFrame;
  std::vector<int16_t> mic(frames), ref(frames);
  std::vector<bool> playing(frames);
  for (size_t i = 0; i < frames; ++i) {
    mic[i] = data[i * kChannels];
    ref[i] = data[i * kChannels + 1];
    playing[i] = data[i * kChannels + 3] & 1;
  }
  Meter mic_meter;
  for (size_t i = 0; i < frames; ++i) mic_meter.Add(mic[i], playing[i]);
  std::printf("echo removed (dB)          <250 Hz  250-1k  >1 kHz   us/frame\n");
  const char* names[] = {"AEC3", "AEC3 + noise supp.", "AEC3 + low cut"};
  const char* suffix[] = {"-aec3.wav", "-aec3-ns.wav", "-aec3-lowcut.wav"};
  for (int mode = 0; mode < 3; ++mode) {
    auto apm = webrtc::AudioProcessingBuilder().Create();
    webrtc::AudioProcessing::Config config;
    config.echo_canceller.enabled = true;
    config.echo_canceller.mobile_mode = false;
    config.high_pass_filter.enabled = true;
    config.noise_suppression.enabled = mode == 1;
    config.noise_suppression.level =
        webrtc::AudioProcessing::Config::NoiseSuppression::kModerate;
    config.gain_controller1.enabled = false;
    config.gain_controller2.enabled = false;
    apm->ApplyConfig(config);
    webrtc::StreamConfig sc(kRate, 1);
    std::vector<int16_t> out(frames);
    Biquad hp1 = Make(150, 0.5411961, true), hp2 = Make(150, 1.3065630, true);
    auto start = std::chrono::steady_clock::now();
    size_t processed = 0;
    for (size_t i = 0; i < frames; i += kFrame) {
      if (!playing[i]) {
        std::memcpy(&out[i], &mic[i], kFrame * 2);
        continue;
      }
      int16_t r[kFrame], o[kFrame];
      apm->ProcessReverseStream(&ref[i], sc, sc, r);
      apm->set_stream_delay_ms(delay_ms);
      apm->ProcessStream(&mic[i], sc, sc, o);
      ++processed;
      for (int k = 0; k < kFrame; ++k) {
        double y = o[k];
        if (mode == 2) y = hp2.Run(hp1.Run(y));
        out[i + k] = (int16_t)std::lround(std::fmax(-32768.0, std::fmin(32767.0, y)));
      }
    }
    double us = std::chrono::duration<double, std::micro>(
                    std::chrono::steady_clock::now() - start).count() /
                (processed ? processed : 1);
    Meter out_meter;
    for (size_t i = 0; i < frames; ++i) out_meter.Add(out[i], playing[i]);
    std::printf("%-24s %7.1f %7.1f %7.1f %9.0f\n", names[mode],
                10 * std::log10((mic_meter.e[0] + 1) / (out_meter.e[0] + 1)),
                10 * std::log10((mic_meter.e[1] + 1) / (out_meter.e[1] + 1)),
                10 * std::log10((mic_meter.e[2] + 1) / (out_meter.e[2] + 1)), us);
    WriteWav(std::string(argv[1]) + suffix[mode], out);
  }
  return 0;
}
