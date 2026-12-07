/*
 * Replay an echo-canceller capture (see aec_analyze.py) through waked's own
 * canceller and each playback post-filter setting, offline, so the stages
 * can be compared on real room audio before a build.
 *
 * For each setting 0-3 (LE_VOICE_AEC_POST_*: 0 canceller only, 1 + residual
 * suppressor, 2 + low cut, 3 + both) it writes CAPTURE-postN.wav and prints
 * how much echo was removed (mic energy over output energy, playback frames
 * only) in three bands.  Also writes CAPTURE-mic.wav for reference.
 *
 * Build (needs speexdsp headers and library):
 *   cc -O2 -Isrc tools/dev/aec_replay.c src/adapter/voice_aec.c \
 *      -lspeexdsp -lm -o aec_replay
 * Usage: aec_replay CAPTURE.raw
 */
#include "adapter/voice_aec.h"

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHANNELS 4

struct band { double a1, a2, b0, b1, b2, z1, z2; };

static void low_pass(struct band *f, double hz)
{
    double w = 2.0 * 3.14159265358979323846 * hz / LE_VOICE_AEC_RATE;
    double c = cos(w), alpha = sin(w) / (2.0 * 0.70710678), a0 = 1.0 + alpha;

    memset(f, 0, sizeof(*f));
    f->b0 = (1.0 - c) / 2.0 / a0;
    f->b1 = (1.0 - c) / a0;
    f->b2 = f->b0;
    f->a1 = -2.0 * c / a0;
    f->a2 = (1.0 - alpha) / a0;
}

static double run(struct band *f, double x)
{
    double y = f->b0 * x + f->z1;

    f->z1 = f->b1 * x - f->a1 * y + f->z2;
    f->z2 = f->b2 * x - f->a2 * y;
    return y;
}

/* Energy in <250 Hz, 250-1000 Hz and >1000 Hz of one sample stream. */
struct meter { struct band low, mid; double e[3]; };

static void meter_init(struct meter *m)
{
    memset(m, 0, sizeof(*m));
    low_pass(&m->low, 250.0);
    low_pass(&m->mid, 1000.0);
}

static void meter_add(struct meter *m, double x, int count)
{
    double low = run(&m->low, x), below_1k = run(&m->mid, x);

    if (!count)
        return;
    m->e[0] += low * low;
    m->e[1] += (below_1k - low) * (below_1k - low);
    m->e[2] += (x - below_1k) * (x - below_1k);
}

static int write_wav(const char *path, const int16_t *pcm, size_t samples)
{
    FILE *f = fopen(path, "wb");
    uint32_t rate = LE_VOICE_AEC_RATE, bytes = (uint32_t)(samples * 2U);
    uint32_t riff = 36U + bytes, fmt = 16U, byte_rate = rate * 2U;
    uint16_t pcm_format = 1, channels = 1, align = 2, bits = 16;

    if (!f)
        return -1;
    fwrite("RIFF", 1, 4, f); fwrite(&riff, 4, 1, f); fwrite("WAVEfmt ", 1, 8, f);
    fwrite(&fmt, 4, 1, f); fwrite(&pcm_format, 2, 1, f); fwrite(&channels, 2, 1, f);
    fwrite(&rate, 4, 1, f); fwrite(&byte_rate, 4, 1, f); fwrite(&align, 2, 1, f);
    fwrite(&bits, 2, 1, f); fwrite("data", 1, 4, f); fwrite(&bytes, 4, 1, f);
    fwrite(pcm, 2, samples, f);
    return fclose(f);
}

int main(int argc, char **argv)
{
    FILE *f;
    long size;
    size_t frames, i;
    int16_t *data, *mic, *ref, *out;
    unsigned char *playing;
    char path[4096];
    unsigned int post;
    struct meter mic_meter;

    if (argc != 2) {
        fprintf(stderr, "usage: %s CAPTURE.raw\n", argv[0]);
        return 2;
    }
    f = fopen(argv[1], "rb");
    if (!f || fseek(f, 0, SEEK_END) || (size = ftell(f)) <= 0 ||
        fseek(f, 0, SEEK_SET)) {
        perror(argv[1]);
        return 1;
    }
    frames = (size_t)size / (CHANNELS * 2U);
    frames -= frames % LE_VOICE_AEC_FRAME_SAMPLES;
    data = malloc(frames * CHANNELS * 2U);
    mic = malloc(frames * 2U);
    ref = malloc(frames * 2U);
    out = malloc(frames * 2U);
    playing = malloc(frames);
    if (!data || !mic || !ref || !out || !playing ||
        fread(data, CHANNELS * 2U, frames, f) != frames) {
        fprintf(stderr, "could not read %s\n", argv[1]);
        return 1;
    }
    fclose(f);
    for (i = 0; i < frames; ++i) {
        mic[i] = data[i * CHANNELS];
        ref[i] = data[i * CHANNELS + 1];
        playing[i] = (data[i * CHANNELS + 3] & 1) != 0;
    }
    snprintf(path, sizeof(path), "%s-mic.wav", argv[1]);
    write_wav(path, mic, frames);
    meter_init(&mic_meter);
    for (i = 0; i < frames; ++i)
        meter_add(&mic_meter, mic[i], playing[i]);
    {
        size_t played = 0;

        for (i = 0; i < frames; ++i)
            played += playing[i];
        printf("%.1f s, %.1f s with playback\n",
               frames / (double)LE_VOICE_AEC_RATE,
               played / (double)LE_VOICE_AEC_RATE);
    }
    printf("echo removed (dB)       <250 Hz  250-1k  >1 kHz\n");
    for (post = 0; post <= LE_VOICE_AEC_POST_ALL; ++post) {
        struct le_voice_aec aec;
        struct meter out_meter;
        static const char *const names[] = {
            "canceller only", "+ suppressor", "+ low cut", "+ both"};

        if (le_voice_aec_init(&aec, LE_VOICE_AEC_FRAME_SAMPLES,
                              LE_VOICE_AEC_DEFAULT_FILTER_SAMPLES) < 0 ||
            le_voice_aec_set_post(&aec, post) < 0) {
            fprintf(stderr, "AEC init failed\n");
            return 1;
        }
        for (i = 0; i < frames; i += LE_VOICE_AEC_FRAME_SAMPLES) {
            if (playing[i]) {
                le_voice_aec_process(&aec, mic + i, ref + i, out + i);
                le_voice_aec_post(&aec, out + i);
            } else {
                le_voice_aec_post_idle(&aec);
                memcpy(out + i, mic + i, LE_VOICE_AEC_FRAME_SAMPLES * 2U);
            }
        }
        le_voice_aec_destroy(&aec);
        meter_init(&out_meter);
        for (i = 0; i < frames; ++i)
            meter_add(&out_meter, out[i], playing[i]);
        printf("%u %-18s %7.1f %7.1f %7.1f\n", post, names[post],
               10.0 * log10((mic_meter.e[0] + 1.0) / (out_meter.e[0] + 1.0)),
               10.0 * log10((mic_meter.e[1] + 1.0) / (out_meter.e[1] + 1.0)),
               10.0 * log10((mic_meter.e[2] + 1.0) / (out_meter.e[2] + 1.0)));
        snprintf(path, sizeof(path), "%s-post%u.wav", argv[1], post);
        write_wav(path, out, frames);
    }
    return 0;
}
