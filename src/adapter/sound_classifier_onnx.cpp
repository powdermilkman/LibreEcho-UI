/*
 * YAMNet on ONNX Runtime for sound events. The model is Google's YAMNet as
 * published for MediaPipe (int8 weights, waveform in, 521 scores out),
 * converted to ONNX with tf2onnx; input "waveform_binary" [15600] float,
 * one output [1, 521]. One thread, no spinning and no arena: it runs at most
 * twice a second and only while the room is loud, so idle cost matters more
 * than latency.
 */
#include "sound_classifier.h"
#include "sound_events.h"

/* ORT's source tree and its installed prefix lay the header out differently. */
#if __has_include(<onnxruntime/core/session/onnxruntime_cxx_api.h>)
#include <onnxruntime/core/session/onnxruntime_cxx_api.h>
#else
#include <onnxruntime_cxx_api.h>
#endif

#include <chrono>
#include <cstdio>
#include <cstring>
#include <memory>
#include <stdexcept>
#include <string>

struct le_sound_classifier {
    Ort::Env env{ORT_LOGGING_LEVEL_WARNING, "soundd"};
    std::unique_ptr<Ort::Session> session;
    std::string input_name;
    std::string output_name;
    unsigned int last_us = 0;
};

extern "C" struct le_sound_classifier *le_sound_classifier_create(const char *model_path)
{
    if (!model_path)
        return nullptr;
    try {
        std::unique_ptr<le_sound_classifier> c(new le_sound_classifier());
        Ort::SessionOptions options;
        Ort::AllocatorWithDefaultOptions allocator;

        options.SetIntraOpNumThreads(1);
        options.SetInterOpNumThreads(1);
        options.AddConfigEntry("session.intra_op.allow_spinning", "0");
        options.AddConfigEntry("session.inter_op.allow_spinning", "0");
        options.SetGraphOptimizationLevel(GraphOptimizationLevel::ORT_ENABLE_ALL);
        options.DisableCpuMemArena();
        c->session.reset(new Ort::Session(c->env, model_path, options));
        if (c->session->GetInputCount() != 1 || c->session->GetOutputCount() != 1)
            throw std::runtime_error("expected one input and one output");
        c->input_name = c->session->GetInputNameAllocated(0, allocator).get();
        c->output_name = c->session->GetOutputNameAllocated(0, allocator).get();
        {
            auto shape = c->session->GetOutputTypeInfo(0)
                             .GetTensorTypeAndShapeInfo().GetShape();
            if (shape.empty() || shape.back() != (int64_t)LE_SOUND_CLASSES)
                throw std::runtime_error("expected 521 output classes");
        }
        return c.release();
    } catch (const std::exception &e) {
        std::fprintf(stderr, "soundd: model %s: %s\n", model_path, e.what());
        return nullptr;
    }
}

extern "C" int le_sound_classifier_run(struct le_sound_classifier *c,
                                       const float *window, float *scores)
{
    try {
        auto start = std::chrono::steady_clock::now();
        Ort::MemoryInfo memory = Ort::MemoryInfo::CreateCpu(OrtArenaAllocator, OrtMemTypeDefault);
        int64_t shape[1] = {(int64_t)LE_SOUND_WINDOW};
        Ort::Value input = Ort::Value::CreateTensor<float>(
            memory, const_cast<float *>(window), LE_SOUND_WINDOW, shape, 1);
        const char *in[1] = {c->input_name.c_str()};
        const char *out[1] = {c->output_name.c_str()};
        auto result = c->session->Run(Ort::RunOptions{nullptr}, in, &input, 1, out, 1);
        auto info = result[0].GetTensorTypeAndShapeInfo();
        if (info.GetElementCount() != LE_SOUND_CLASSES)
            return -1;
        std::memcpy(scores, result[0].GetTensorData<float>(), LE_SOUND_CLASSES * sizeof(float));
        c->last_us = (unsigned int)std::chrono::duration_cast<std::chrono::microseconds>(
                         std::chrono::steady_clock::now() - start).count();
        return 0;
    } catch (const std::exception &e) {
        std::fprintf(stderr, "soundd: inference failed: %s\n", e.what());
        return -1;
    }
}

extern "C" unsigned int le_sound_classifier_last_us(const struct le_sound_classifier *c)
{
    return c ? c->last_us : 0;
}

extern "C" void le_sound_classifier_destroy(struct le_sound_classifier *c)
{
    delete c;
}
