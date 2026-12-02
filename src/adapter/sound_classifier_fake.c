/*
 * Host stand-in for the sound classifier. A window whose mean sample is
 * (class + 1) * 64 / 32768 (a constant stream value of (class + 1) * 64)
 * scores 0.9 for that class and nothing else; any other window scores zero.
 * The model path must name a readable file, as on the device.
 */
#include "sound_classifier.h"
#include "sound_events.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

struct le_sound_classifier { unsigned int runs; };

struct le_sound_classifier *le_sound_classifier_create(const char *model_path)
{
    if (!model_path || access(model_path, R_OK) != 0)
        return NULL;
    return calloc(1, sizeof(struct le_sound_classifier));
}

int le_sound_classifier_run(struct le_sound_classifier *classifier,
                            const float *window, float *scores)
{
    double sum = 0.0;
    long value;
    unsigned int i;

    classifier->runs++;
    memset(scores, 0, LE_SOUND_CLASSES * sizeof(*scores));
    for (i = 0; i < LE_SOUND_WINDOW; i++)
        sum += window[i];
    value = lround(sum / LE_SOUND_WINDOW * 32768.0);
    if (value > 0 && value % 64 == 0 && value / 64 - 1 < (long)LE_SOUND_CLASSES)
        scores[value / 64 - 1] = 0.9f;
    return 0;
}

unsigned int le_sound_classifier_last_us(const struct le_sound_classifier *classifier)
{
    (void)classifier;
    return 0;
}

void le_sound_classifier_destroy(struct le_sound_classifier *classifier)
{
    free(classifier);
}
