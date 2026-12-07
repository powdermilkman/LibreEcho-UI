/*
 * Playback post-filter (residual echo suppressor + low cut) on echo the
 * linear canceller cannot fully remove: a bass-heavy track through a
 * speaker that soft-clips and a room whose low end rings for ~120 ms, with
 * a voice-like talker over it for part of the run.
 *
 * Checks, against the canceller alone on the same audio:
 *   - the post-filter removes at least 8 dB more echo below 250 Hz and at
 *     least 3 dB more above it;
 *   - above 300 Hz the talker stands at least 3 dB further above the
 *     remaining echo, and loses no more than 6 dB to the suppressor (it
 *     cannot tell a quiet talker from echo band by band while the music
 *     is louder than the voice);
 *   - setting 0 leaves the canceller's output bit for bit as it was.
 */
#include "adapter/voice_aec.h"

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define FS LE_VOICE_AEC_RATE
#define N LE_VOICE_AEC_FRAME_SAMPLES
#define SECONDS 24
#define T (FS * SECONDS)
#define IR 3200
#define PI 3.14159265358979323846

static float far_end[T], echo[T], talker[T], out_with[T], out_without[T];
static int16_t plain[T];
static int engine = LE_VOICE_AEC_ENGINE_SPEEX;
/* AEC3 voice_scale for run(); 0 keeps the default. */
static int aec3_voice;
static uint32_t seed = 0x4c45504fU;

static float noise(void)
{
    seed = seed * 1664525U + 1013904223U;
    return (float)((seed >> 8) & 0xffffU) / 32768.0f - 1.0f;
}

struct lp { float b0, b1, b2, a1, a2, z1, z2; };

static void lp_init(struct lp *f, float hz, float q)
{
    double w = 2.0 * PI * hz / FS, c = cos(w), al = sin(w) / (2.0 * q);
    double a0 = 1.0 + al;

    f->b0 = (float)((1.0 - c) / 2.0 / a0);
    f->b1 = (float)((1.0 - c) / a0);
    f->b2 = f->b0;
    f->a1 = (float)(-2.0 * c / a0);
    f->a2 = (float)((1.0 - al) / a0);
    f->z1 = f->z2 = 0.0f;
}

static float lp_run(struct lp *f, float x)
{
    float y = f->b0 * x + f->z1;

    f->z1 = f->b1 * x - f->a1 * y + f->z2;
    f->z2 = f->b2 * x - f->a2 * y;
    return y;
}

static void make_audio(void)
{
    static const float notes[8] = {41, 55, 49, 62, 44, 73, 55, 98};
    static float speaker[T], ir[IR];
    struct lp tone, room, f1, f2;
    double bass = 0.0, lead = 0.0, voice = 0.0;
    size_t i, k;

    lp_init(&tone, 4000.0f, 0.707f);
    for (i = 0; i < T; ++i) {
        float t = (float)(i % (FS / 2)) / FS, f0 = notes[(i / (FS / 2)) % 8];
        float kick = expf(-t * 25.0f) *
                     sinf((float)(2.0 * PI) * (50.0f + 80.0f * expf(-t * 40.0f)) * t);

        bass += 2.0 * PI * f0 / FS;
        lead += 2.0 * PI * f0 * 4.03 / FS;
        far_end[i] = 0.5f * lp_run(&tone, 0.45f * (float)sin(bass) +
                                              0.15f * (float)sin(2.0 * bass) +
                                              0.6f * kick + 0.12f * (float)sin(lead) +
                                              0.1f * (float)sin(lead * 1.26));
        /* The speaker compresses its own excursion. */
        speaker[i] = 0.4f * 2.0f * far_end[i] +
                     0.6f * tanhf(2.5f * 2.0f * far_end[i]) / 2.5f;
    }
    lp_init(&room, 200.0f, 0.707f);
    for (k = 0; k < IR; ++k) {
        float fast = expf(-(float)k / (FS * 0.04f));
        float slow = expf(-(float)k / (FS * 0.12f));

        ir[k] = (k == 160 ? 1.0f : 0.0f) +
                (k > 160 ? 0.3f * fast * noise() +
                               0.6f * slow * lp_run(&room, noise())
                         : 0.0f);
    }
    for (i = 0; i < T; ++i) {
        float sum = 0.0f;

        for (k = 0; k < IR && k <= i; ++k)
            sum += ir[k] * speaker[i - k];
        echo[i] = 0.5f * sum;
    }
    lp_init(&f1, 900.0f, 2.0f);
    lp_init(&f2, 2500.0f, 1.5f);
    for (i = 0; i < T; ++i) {
        float t = (float)i / FS, g = 0.0f;
        int on = t > 16.0f && fmodf(t, 1.0f) < 0.6f;
        int h;

        voice += 2.0 * PI * (120.0 + 20.0 * sin(2.0 * PI * 3.0 * t)) / FS;
        for (h = 1; h < 30; ++h)
            g += (float)sin(h * voice) / (float)h;
        talker[i] = on ? 0.05f * (lp_run(&f1, g) + 0.5f * lp_run(&f2, g)) : 0.0f;
    }
}

static int16_t clip(float v)
{
    return v > 32767.0f ? 32767 : v < -32768.0f ? -32768 : (int16_t)lrintf(v);
}

/* Run the canceller (and post-filter `post`, or none when post < 0). */
static int run(int post, int with_talker, float *out, int16_t *raw)
{
    struct le_voice_aec aec;
    size_t f, i;
    uint32_t keep = seed;

    seed = 0x12345678U;
    if (le_voice_aec_init(&aec, N, LE_VOICE_AEC_DEFAULT_FILTER_SAMPLES) < 0 ||
        le_voice_aec_set_post(&aec, post < 0 ? 0U : (unsigned int)post) < 0 ||
        (aec3_voice && le_voice_aec_set_aec3_voice(&aec, aec3_voice) < 0) ||
        le_voice_aec_set_engine(&aec, engine) < 0)
        return -1;
    for (f = 0; f < T; f += N) {
        int16_t mic[N], ref[N], clean[N];

        for (i = 0; i < N; ++i) {
            mic[i] = clip((echo[f + i] + (with_talker ? talker[f + i] : 0.0f) +
                           0.003f * noise()) * 32767.0f);
            ref[i] = clip(far_end[f + i] * 32767.0f);
        }
        le_voice_aec_process(&aec, mic, ref, clean);
        if (post >= 0)
            le_voice_aec_post(&aec, clean);
        for (i = 0; i < N; ++i) {
            if (out)
                out[f + i] = clean[i];
            if (raw)
                raw[f + i] = clean[i];
        }
    }
    le_voice_aec_destroy(&aec);
    seed = keep;
    return 0;
}

/* Echo removed below/above 250 Hz over 10-16 s (echo only). */
static void erle(const float *out, double *low_db, double *high_db)
{
    struct lp a, b;
    double el = 0, eh = 0, ol = 0, oh = 0;
    size_t i;

    lp_init(&a, 250.0f, 0.707f);
    lp_init(&b, 250.0f, 0.707f);
    for (i = 0; i < T; ++i) {
        float m = echo[i] * 32767.0f, ml = lp_run(&a, m), olow = lp_run(&b, out[i]);

        if (i < 10U * FS || i >= 16U * FS)
            continue;
        el += (double)ml * ml;
        eh += (double)(m - ml) * (m - ml);
        ol += (double)olow * olow;
        oh += (double)(out[i] - olow) * (out[i] - olow);
    }
    *low_db = 10.0 * log10(el / (ol + 1.0));
    *high_db = 10.0 * log10(eh / (oh + 1.0));
}

/* How much of the talker above 300 Hz survives (dB), from the difference
 * between a run with the talker and one without. */
static double talker_kept(int post)
{
    struct lp a, b;
    double kept = 0, sent = 0;
    size_t i;

    if (run(post, 1, out_with, NULL) < 0 || run(post, 0, out_without, NULL) < 0)
        return -1000.0;
    lp_init(&a, 300.0f, 0.707f);
    lp_init(&b, 300.0f, 0.707f);
    for (i = 16U * FS; i < T; ++i) {
        float d = out_with[i] - out_without[i], t = talker[i] * 32767.0f;
        float dh = d - lp_run(&a, d), th = t - lp_run(&b, t);

        kept += (double)dh * dh;
        sent += (double)th * th;
    }
    return 10.0 * log10(kept / sent);
}

int main(void)
{
    double low0, high0, low3, high3, kept0, kept3;
    size_t i;

    make_audio();
    /* Setting 0 is the canceller alone. */
    if (run(-1, 1, NULL, plain) < 0 || run(0, 1, out_with, NULL) < 0) {
        fprintf(stderr, "AEC init failed\n");
        return 1;
    }
    for (i = 0; i < T; ++i)
        if ((float)plain[i] != out_with[i]) {
            fprintf(stderr, "post-filter 0 changed sample %zu\n", i);
            return 1;
        }
    if (run(0, 0, out_without, NULL) < 0)
        return 1;
    erle(out_without, &low0, &high0);
    if (run(LE_VOICE_AEC_POST_ALL, 0, out_without, NULL) < 0)
        return 1;
    erle(out_without, &low3, &high3);
    kept0 = talker_kept(0);
    kept3 = talker_kept(LE_VOICE_AEC_POST_ALL);
    printf("voice_aec_post: echo removed <250 Hz %.1f -> %.1f dB, "
           ">250 Hz %.1f -> %.1f dB; talker >300 Hz %.1f -> %.1f dB\n",
           low0, low3, high0, high3, kept0, kept3);
    if (low3 - low0 < 8.0 || high3 - high0 < 3.0) {
        fprintf(stderr, "post-filter removed too little echo\n");
        return 1;
    }
    /* Talker over remaining echo: talker kept minus echo left (high band). */
    printf("voice_aec_post: talker over remaining echo above 250 Hz "
           "improves by %.1f dB\n", (kept3 + high3) - (kept0 + high0));
    if ((kept3 + high3) - (kept0 + high0) < 3.0 || kept0 - kept3 > 6.0) {
        fprintf(stderr, "post-filter cut the talker by %.1f dB\n", kept0 - kept3);
        return 1;
    }
#ifdef LE_TEST_AEC3
    /* The same audio through AEC3 with its noise suppressor and the low cut. */
    {
        double low_a, high_a, kept_a;

        if (!le_voice_aec3_available()) {
            fprintf(stderr, "built without AEC3\n");
            return 1;
        }
        engine = LE_VOICE_AEC_ENGINE_AEC3;
        if (run(LE_VOICE_AEC_POST_ALL, 0, out_without, NULL) < 0) {
            fprintf(stderr, "AEC3 did not start\n");
            return 1;
        }
        erle(out_without, &low_a, &high_a);
        kept_a = talker_kept(LE_VOICE_AEC_POST_ALL);
        printf("voice_aec3: echo removed <250 Hz %.1f dB, >250 Hz %.1f dB "
               "(Speex + post-filter %.1f / %.1f); talker >300 Hz %.1f dB\n",
               low_a, high_a, low3, high3, kept_a);
        if (low_a < 15.0 || high_a < 10.0) {
            fprintf(stderr, "AEC3 removed too little echo\n");
            return 1;
        }
        /* Stock suppressor tuning: must not keep more of the talker. */
        {
            double low_s, high_s, kept_s;

            aec3_voice = 1;
            if (run(LE_VOICE_AEC_POST_ALL, 0, out_without, NULL) < 0) {
                fprintf(stderr, "AEC3 voice 1 did not start\n");
                return 1;
            }
            erle(out_without, &low_s, &high_s);
            kept_s = talker_kept(LE_VOICE_AEC_POST_ALL);
            aec3_voice = 0;
            printf("voice_aec3: voice 1 (stock) echo removed %.1f / %.1f dB, "
                   "talker %.1f dB; voice %d talker %.1f dB\n",
                   low_s, high_s, kept_s, LE_VOICE_AEC3_VOICE_SCALE_DEFAULT,
                   kept_a);
            if (kept_a + 0.5 < kept_s) {
                fprintf(stderr, "AEC3 default voice kept less talker than stock\n");
                return 1;
            }
        }
    }
#endif
    return 0;
}
