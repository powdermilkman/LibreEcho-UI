#ifndef LE_SOUND_CLASSIFIER_H
#define LE_SOUND_CLASSIFIER_H

/*
 * The model behind sound events: one 0.975 s window of 16 kHz mono audio
 * (LE_SOUND_WINDOW floats in [-1, 1]) in, LE_SOUND_CLASSES AudioSet scores
 * in [0, 1] out. On the device this is YAMNet on ONNX Runtime
 * (sound_classifier_onnx.cpp); host builds link a deterministic fake
 * (sound_classifier_fake.c) so the daemon can be tested without a model.
 */

#ifdef __cplusplus
extern "C" {
#endif

struct le_sound_classifier;

struct le_sound_classifier *le_sound_classifier_create(const char *model_path);
/* 0 on success; scores gets LE_SOUND_CLASSES values. */
int le_sound_classifier_run(struct le_sound_classifier *classifier,
                            const float *window, float *scores);
unsigned int le_sound_classifier_last_us(const struct le_sound_classifier *classifier);
void le_sound_classifier_destroy(struct le_sound_classifier *classifier);

#ifdef __cplusplus
}
#endif

#endif
