#define _POSIX_C_SOURCE 200809L

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "adapter/mic_array_geometry.h"
#include "adapter/mic_beamformer.h"

#define TEST_PI 3.14159265358979323846
#define CHECK(cond)                                                      \
    do {                                                                  \
        if (!(cond)) {                                                    \
            fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__,        \
                    __LINE__, #cond);                                     \
            exit(1);                                                      \
        }                                                                 \
    } while (0)

#define SECONDS 2
#define FRAMES (LE_VOICE_RATE * SECONDS)

static struct le_beamformer bf;

static void position(unsigned int lane, double *x, double *y)
{
    double r = LE_MIC_ARRAY_RING_RADIUS_UM * 1e-6, a;

    if (lane == LE_MIC_ARRAY_CENTRE_LANE) {
        *x = *y = 0.0;
        return;
    }
    a = (LE_MIC_ARRAY_LANE0_AZIMUTH_DEG + lane * LE_MIC_ARRAY_RING_STEP_DEG) *
        TEST_PI / 180.0;
    *x = r * cos(a);
    *y = r * sin(a);
}

/* Lane signals for a plane-wave tone arriving from azimuth_deg. */
static void tone_frame(double t, double hz, double azimuth_deg, double amp,
                       int16_t out[LE_VOICE_LOGICAL_CHANNELS])
{
    double c = LE_MIC_ARRAY_SPEED_OF_SOUND_MM_S * 1e-3;
    double ux = cos(azimuth_deg * TEST_PI / 180.0);
    double uy = sin(azimuth_deg * TEST_PI / 180.0);
    unsigned int m;

    for (m = 0; m < LE_VOICE_LOGICAL_CHANNELS; ++m) {
        double x, y, tau;
        position(m, &x, &y);
        tau = -(x * ux + y * uy) / c;
        out[m] = (int16_t)lrint(amp * sin(2.0 * TEST_PI * hz * (t - tau)));
    }
}

static double rms_tail(const int16_t *s, size_t n, size_t skip)
{
    double acc = 0.0;
    size_t i;

    for (i = skip; i < n; ++i)
        acc += (double)s[i] * s[i];
    return sqrt(acc / (double)(n - skip));
}

/* Steady tone through the beam pinned nearest lock_az; returns linear gain. */
static double run_tone(unsigned int mask, double hz, double azimuth,
                       int lock_az)
{
    static int16_t out[FRAMES];
    size_t i;

    CHECK(le_beamformer_init(&bf, mask, LE_BEAM_DEFAULT_BEAMS) == 0);
    le_beamformer_lock(&bf, lock_az);
    for (i = 0; i < FRAMES; ++i) {
        int16_t frame[LE_VOICE_LOGICAL_CHANNELS];
        tone_frame((double)i / LE_VOICE_RATE, hz, azimuth, 8000.0, frame);
        out[i] = le_beamformer_sample(&bf, frame);
    }
    return rms_tail(out, FRAMES, LE_VOICE_RATE) / (8000.0 / sqrt(2.0));
}

/*
 * Fractionally delayed copies of one broadband signal, as a far-field source
 * at azimuth would put on each lane (windowed-sinc interpolation).
 */
static void noise_source_frames(double azimuth, const float *src, size_t n,
                                int16_t (*out)[LE_VOICE_LOGICAL_CHANNELS])
{
    double c = LE_MIC_ARRAY_SPEED_OF_SOUND_MM_S * 1e-3;
    double ux = cos(azimuth * TEST_PI / 180.0), uy = sin(azimuth * TEST_PI / 180.0);
    unsigned int m;
    size_t i;

    for (m = 0; m < LE_VOICE_LOGICAL_CHANNELS; ++m) {
        double x, y, delay;
        position(m, &x, &y);
        delay = -(x * ux + y * uy) / c * LE_VOICE_RATE;
        for (i = 0; i < n; ++i) {
            double acc = 0.0;
            int k;
            for (k = -16; k <= 16; ++k) {
                double t = k - delay;
                double h = fabs(t) < 1e-9 ? 1.0 : sin(TEST_PI * t) / (TEST_PI * t);
                long j = (long)i - k;
                if (j >= 0 && (size_t)j < n)
                    acc += h * (0.5 + 0.5 * cos(TEST_PI * t / 17.0)) * src[j];
            }
            out[i][m] = (int16_t)lrint(acc);
        }
    }
}

/*
 * Broadband speech-like bursts (250 ms on, 350 ms off, over quiet sensor
 * noise) from azimuth; returns the beam automatic selection settles on.
 */
static int run_bursts(unsigned int mask, double azimuth)
{
    static float src[FRAMES];
    static int16_t frames[FRAMES][LE_VOICE_LOGICAL_CHANNELS];
    unsigned int seed = 777;
    size_t i;

    for (i = 0; i < FRAMES; ++i) {
        int on = (i % 9600) < 4000 && i > 4800;
        seed = seed * 1103515245U + 12345U;
        src[i] = on ? (float)((int)((seed >> 16) % 8001) - 4000) : 0.0f;
    }
    noise_source_frames(azimuth, src, FRAMES, frames);
    CHECK(le_beamformer_init(&bf, mask, LE_BEAM_DEFAULT_BEAMS) == 0);
    for (i = 0; i < FRAMES; ++i) {
        unsigned int m;
        for (m = 0; m < LE_VOICE_LOGICAL_CHANNELS; ++m) {
            seed = seed * 1103515245U + 12345U;
            frames[i][m] = (int16_t)(frames[i][m] + (int)((seed >> 16) % 61) - 30);
        }
        (void)le_beamformer_sample(&bf, frames[i]);
    }
    return le_beamformer_selected_azimuth(&bf);
}

/*
 * Speech-like bursts from 0 deg, then from 180 deg.  Returns how many samples
 * after the second talker starts the selection reaches 180 deg, or -1.
 */
static long run_talker_change(int hold)
{
    enum { HALF = FRAMES };
    static float src[2 * HALF];
    static int16_t frames[2 * HALF][LE_VOICE_LOGICAL_CHANNELS];
    static int16_t second[2 * HALF][LE_VOICE_LOGICAL_CHANNELS];
    unsigned int seed = 4242;
    long switched = -1;
    size_t i;

    for (i = 0; i < 2 * HALF; ++i) {
        int on = (i % 9600) < 4000 && i > 4800;
        seed = seed * 1103515245U + 12345U;
        src[i] = on ? (float)((int)((seed >> 16) % 8001) - 4000) : 0.0f;
    }
    noise_source_frames(0.0, src, 2 * HALF, frames);
    noise_source_frames(180.0, src, 2 * HALF, second);
    CHECK(le_beamformer_init(&bf, LE_BEAM_DEFAULT_MIC_MASK,
                             LE_BEAM_DEFAULT_BEAMS) == 0);
    le_beamformer_hold(&bf, hold);
    for (i = 0; i < 2 * HALF; ++i) {
        int16_t *frame = i < HALF ? frames[i] : second[i];
        unsigned int m;

        for (m = 0; m < LE_VOICE_LOGICAL_CHANNELS; ++m) {
            seed = seed * 1103515245U + 12345U;
            frame[m] = (int16_t)(frame[m] + (int)((seed >> 16) % 61) - 30);
        }
        (void)le_beamformer_sample(&bf, frame);
        if (i == HALF - 1)
            CHECK(le_beamformer_selected_azimuth(&bf) == 0);
        if (i >= HALF && switched < 0 &&
            le_beamformer_selected_azimuth(&bf) == 180)
            switched = (long)(i - HALF);
    }
    return switched;
}

/*
 * While the speaker plays, selection is stickier (the echo canceller runs on
 * the selected beam) but a talker on the far side still takes it over.
 */
static void test_playback_hold(void)
{
    long normal = run_talker_change(0);
    long held = run_talker_change(1);

    printf("mic-beamformer: new talker taken over after %.0f ms, "
           "%.0f ms while playback holds the beam\n",
           normal * 1000.0 / LE_VOICE_RATE, held * 1000.0 / LE_VOICE_RATE);
    CHECK(normal >= 0);
    CHECK(held >= 0);
    CHECK(held > normal);
    CHECK(held < LE_VOICE_RATE);
    CHECK(bf.held_switches >= 1);
    le_beamformer_hold(&bf, 0);
    CHECK(bf.hold == 0);
}

/*
 * The Echo's own music: the down-firing driver reaches every microphone at
 * about the same time and level, music_db above a talker's bursts from
 * talker_az (which start after 6 s), with its loudness changing every 60 ms
 * and room reflections from three directions 8-10 dB down.  The playback
 * hold is on, as waked sets it.  Returns ms until the selection reaches the
 * talker's beam (and stays there to the end), or -1.
 */
#define MUSIC_SECONDS 10
#define MUSIC_FRAMES (LE_VOICE_RATE * MUSIC_SECONDS)

static long run_own_music(double music_db, double talker_az)
{
    static float music[MUSIC_FRAMES], speech[MUSIC_FRAMES], copy[MUSIC_FRAMES];
    static int16_t room[MUSIC_FRAMES][LE_VOICE_LOGICAL_CHANNELS];
    static int16_t part[MUSIC_FRAMES][LE_VOICE_LOGICAL_CHANNELS];
    static const double reflect_az[3] = {60.0, 170.0, 290.0};
    static const unsigned int reflect_delay[3] = {90, 210, 400};
    static const float reflect_gain[3] = {0.4f, 0.35f, 0.3f};
    double music_gain = pow(10.0, music_db / 20.0);
    unsigned int seed = 31337, r, m;
    size_t i, talk_start = 6 * LE_VOICE_RATE;
    float level = 1.0f;
    long reached = -1;

    for (i = 0; i < MUSIC_FRAMES; ++i) {
        if (i % 960 == 0) {
            seed = seed * 1103515245U + 12345U;
            level = 0.4f + (float)((seed >> 16) % 600) / 1000.0f;
        }
        seed = seed * 1103515245U + 12345U;
        music[i] = (float)(music_gain * level *
                           ((int)((seed >> 16) % 8001) - 4000) * 0.3);
        seed = seed * 1103515245U + 12345U;
        speech[i] = (i >= talk_start && (i - talk_start) % 9600 < 4000)
                        ? (float)((int)((seed >> 16) % 8001) - 4000) * 0.3f
                        : 0.0f;
    }
    noise_source_frames(talker_az, speech, MUSIC_FRAMES, room);
    for (i = 0; i < MUSIC_FRAMES; ++i)
        for (m = 0; m < LE_VOICE_LOGICAL_CHANNELS; ++m) {
            /* Same on every lane, with a little per-lane spread. */
            int v = room[i][m] + (int)lrintf(music[i] * (1.0f + 0.03f * (float)m));
            room[i][m] = (int16_t)(v > 32767 ? 32767 : v < -32768 ? -32768 : v);
        }
    for (r = 0; r < 3; ++r) {
        for (i = 0; i < MUSIC_FRAMES; ++i)
            copy[i] = i >= reflect_delay[r]
                          ? reflect_gain[r] * music[i - reflect_delay[r]]
                          : 0.0f;
        noise_source_frames(reflect_az[r], copy, MUSIC_FRAMES, part);
        for (i = 0; i < MUSIC_FRAMES; ++i)
            for (m = 0; m < LE_VOICE_LOGICAL_CHANNELS; ++m) {
                int v = room[i][m] + part[i][m];
                room[i][m] = (int16_t)(v > 32767 ? 32767 : v < -32768 ? -32768 : v);
            }
    }
    CHECK(le_beamformer_init(&bf, LE_BEAM_DEFAULT_MIC_MASK,
                             LE_BEAM_DEFAULT_BEAMS) == 0);
    le_beamformer_hold(&bf, 1);
    for (i = 0; i < MUSIC_FRAMES; ++i) {
        int16_t frame[LE_VOICE_LOGICAL_CHANNELS];
        int err;

        for (m = 0; m < LE_VOICE_LOGICAL_CHANNELS; ++m) {
            seed = seed * 1103515245U + 12345U;
            frame[m] = (int16_t)(room[i][m] + (int)((seed >> 16) % 61) - 30);
        }
        (void)le_beamformer_sample(&bf, frame);
        if (i < talk_start)
            continue;
        err = abs(le_beamformer_selected_azimuth(&bf) - (int)talker_az) % 360;
        if (err > 180)
            err = 360 - err;
        if (err <= 15) {
            if (reached < 0)
                reached = (long)((i - talk_start) * 1000 / LE_VOICE_RATE);
        } else {
            reached = -1;
        }
    }
    return reached;
}

/*
 * A talker must still win the beam over the Echo's own music, which is
 * louder at the microphones than they are (Austin, 2026-12-04: "the
 * beamform didn't seem to really find me while music was playing").
 */
static void test_talker_over_own_music(void)
{
    static const double levels[3] = {0.0, 10.0, 15.0};
    unsigned int l;

    for (l = 0; l < 3; ++l) {
        long first = run_own_music(levels[l], 240.0);
        long second = run_own_music(levels[l], 90.0);

        printf("mic-beamformer: own music %+.0f dB over the talker: beam on "
               "the talker after %ld ms (240 deg), %ld ms (90 deg)\n",
               levels[l], first, second);
        /* Up to 10 dB louder, within a second (two bursts). */
        if (levels[l] <= 10.0) {
            CHECK(first >= 0 && first < 1000);
            CHECK(second >= 0 && second < 1000);
        }
    }
}

/*
 * A game or TV: broadband sound from tv_az whose loudness jumps every 60 ms
 * (random level, sometimes a gap), over quiet sensor noise.  With talker set,
 * speech-like bursts from talker_az start at talker_from seconds.  Returns
 * the number of beam switches in the last tail_s seconds before the talker,
 * and the selected azimuth at the end in *final_az.
 */
#define TV_SECONDS 14
#define TV_FRAMES (LE_VOICE_RATE * TV_SECONDS)

/* Output RMS over the last 6 s of the latest run_tv. */
static double tv_out_rms;

static unsigned long run_tv(double tv_az, int talker, double talker_az,
                            double talker_from, double tail_s, int *final_az,
                            int *switched_at_ms, int null_on)
{
    double out_sum = 0.0;
    static float tv[TV_FRAMES], speech[TV_FRAMES];
    static int16_t a[TV_FRAMES][LE_VOICE_LOGICAL_CHANNELS];
    static int16_t b[TV_FRAMES][LE_VOICE_LOGICAL_CHANNELS];
    static double cached_tv_az = -1.0;
    unsigned int seed = 99, speech_seed = 4242;
    unsigned long before = 0, at_tail = 0;
    size_t talk_start = (size_t)(talker_from * LE_VOICE_RATE);
    size_t tail_start = talk_start - (size_t)(tail_s * LE_VOICE_RATE);
    float level = 0.0f, scene = 1.0f;
    static float scene_of[TV_FRAMES / 24000 + 1];
    size_t i;

    for (i = 0; i < TV_FRAMES; ++i) {
        speech_seed = speech_seed * 1103515245U + 12345U;
        speech[i] = (talker && i >= talk_start && (i - talk_start) % 9600 < 4000)
                        ? (float)((int)((speech_seed >> 16) % 8001) - 4000) * 1.2f
                        : 0.0f;
    }
    /* The TV is the same every run, so it is simulated once. */
    if (tv_az != cached_tv_az) {
        cached_tv_az = tv_az;
        for (i = 0; i < TV_FRAMES; ++i) {
            float noise;
            if (i % 960 == 0) {
                seed = seed * 1103515245U + 12345U;
                level = ((seed >> 16) % 10) < 2 ? 0.05f
                                                 : 0.2f + (float)((seed >> 16) % 800) / 1000.0f;
            }
            if (i % 24000 == 0) {
                /* Quieter and louder scenes every 1.5 s. */
                seed = seed * 1103515245U + 12345U;
                scene = 0.08f + (float)((seed >> 16) % 920) / 1000.0f;
                scene_of[i / 24000] = scene;
            }
            seed = seed * 1103515245U + 12345U;
            noise = (float)((int)((seed >> 16) % 8001) - 4000);
            tv[i] = scene * level * noise;
        }
        /*
         * A real room: stereo speakers 40 degrees apart around tv_az, each with
         * its own content and loudness, plus reflections from six other
         * directions, 4-37 ms later and 4-9 dB down.
         */
        {
            static float right[TV_FRAMES], copy[TV_FRAMES];
            static int16_t part[TV_FRAMES][LE_VOICE_LOGICAL_CHANNELS];
            static const double reflect_az[6] = {20.0, 75.0, 170.0, 215.0, 260.0, 320.0};
            static const unsigned int reflect_delay[6] = {64, 150, 230, 330, 450, 590};
            static const float reflect_gain[6] = {0.6f, 0.5f, 0.45f, 0.4f, 0.4f, 0.35f};
            float level_r = 0.0f;
            float lp = 0.0f, prev = 0.0f, tilt = 0.5f;
            unsigned int r;
            size_t j;
            unsigned int m;

            for (j = 0; j < TV_FRAMES; ++j) {
                if (j % 1440 == 0) {
                    seed = seed * 1103515245U + 12345U;
                    level_r = 0.1f + (float)((seed >> 16) % 900) / 1000.0f;
                }
                seed = seed * 1103515245U + 12345U;
                right[j] = scene_of[j / 24000] * level_r *
                           (float)((int)((seed >> 16) % 8001) - 4000);
            }
            /* The sound's colour changes too (bass-heavy, then bright): each
             * 60 ms gets its own mix of low-passed and high-passed noise, which
             * shifts how loud each beam is, as real game audio does. */
            for (r = 0; r < 2; ++r) {
                float *x = r ? right : tv;

                lp = prev = 0.0f;
                for (j = 0; j < TV_FRAMES; ++j) {
                    float hp;

                    if (j % 960 == 0) {
                        seed = seed * 1103515245U + 12345U;
                        tilt = (float)((seed >> 16) % 1000) / 1000.0f;
                    }
                    lp += 0.08f * (x[j] - lp);
                    hp = x[j] - prev;
                    prev = x[j];
                    x[j] = tilt * 3.0f * lp + (1.0f - tilt) * 0.7f * hp;
                }
            }
            noise_source_frames(tv_az - 20.0, tv, TV_FRAMES, a);
            noise_source_frames(tv_az + 20.0, right, TV_FRAMES, part);
            for (j = 0; j < TV_FRAMES; ++j)
                for (m = 0; m < LE_VOICE_LOGICAL_CHANNELS; ++m)
                    a[j][m] = (int16_t)(a[j][m] + part[j][m]);
            for (r = 0; r < 6; ++r) {
                for (j = 0; j < TV_FRAMES; ++j)
                    copy[j] = j >= reflect_delay[r]
                                  ? reflect_gain[r] * (tv[j - reflect_delay[r]] +
                                                       right[j - reflect_delay[r]])
                                  : 0.0f;
                noise_source_frames(reflect_az[r], copy, TV_FRAMES, part);
                for (j = 0; j < TV_FRAMES; ++j)
                    for (m = 0; m < LE_VOICE_LOGICAL_CHANNELS; ++m) {
                        int v = a[j][m] + part[j][m];
                        a[j][m] = (int16_t)(v > 32767 ? 32767 : v < -32768 ? -32768 : v);
                    }
            }
        }
    }
    if (talker)
        noise_source_frames(talker_az, speech, TV_FRAMES, b);
    else
        memset(b, 0, sizeof(b));
    seed = 555;
    CHECK(le_beamformer_init(&bf, LE_BEAM_DEFAULT_MIC_MASK,
                             LE_BEAM_DEFAULT_BEAMS) == 0);
    le_beamformer_null(&bf, null_on);
    if (switched_at_ms)
        *switched_at_ms = -1;
    for (i = 0; i < TV_FRAMES; ++i) {
        int16_t frame[LE_VOICE_LOGICAL_CHANNELS];
        unsigned int m;
        int16_t out;

        for (m = 0; m < LE_VOICE_LOGICAL_CHANNELS; ++m) {
            seed = seed * 1103515245U + 12345U;
            frame[m] = (int16_t)(a[i][m] + b[i][m] +
                                 (int)((seed >> 16) % 61) - 30);
        }
        out = le_beamformer_sample(&bf, frame);
        if (i >= TV_FRAMES - 6 * LE_VOICE_RATE)
            out_sum += (double)out * out;
        if (i == tail_start)
            at_tail = bf.switches;
        if (i == talk_start)
            before = bf.switches;
        if (talker && switched_at_ms && *switched_at_ms < 0 && i > talk_start) {
            int err = abs(le_beamformer_selected_azimuth(&bf) - (int)talker_az) % 360;
            if (err > 180)
                err = 360 - err;
            if (err <= 30)
                *switched_at_ms = (int)((i - talk_start) * 1000 / LE_VOICE_RATE);
        }
    }
    tv_out_rms = sqrt(out_sum / (6.0 * LE_VOICE_RATE));
    if (!talker)
        before = bf.switches;
    if (final_az)
        *final_az = le_beamformer_selected_azimuth(&bf);
    return before - at_tail;
}

/*
 * A TV or game on one side must not keep moving the selection around (it
 * did: 24 switches a minute on a real Echo), and a talker elsewhere must
 * still take the beam over.
 */
static void test_tv_does_not_steer(void)
{
    int final_az = 0, switched_ms = -1;
    unsigned long wander = run_tv(120.0, 0, 0.0, 12.0, 8.0, &final_az, NULL, 0);

    int tv_err;

    printf("mic-beamformer: TV at 120 deg, nobody talking: %lu switches in "
           "the last 8 s, beam at %d deg\n", wander, final_az);
    CHECK(wander <= 1);
    tv_err = abs(final_az - 120) % 360;
    if (tv_err > 180)
        tv_err = 360 - tv_err;
    /* Not left pointing at the TV. */
    CHECK(tv_err > 30);
    /* A talker away from wherever the beam settled takes it over. */
    {
        double talker_az = (double)((final_az + 120) % 360);

        if (fabs(talker_az - 120.0) < 60.0)
            talker_az = (double)((final_az + 240) % 360);
        (void)run_tv(120.0, 1, talker_az, 8.0, 4.0, &final_az, &switched_ms, 0);
        printf("mic-beamformer: talker at %.0f deg over the TV: beam there "
               "after %d ms, ends at %d deg\n", talker_az, switched_ms,
               final_az);
    }
    CHECK(switched_ms >= 0 && switched_ms < 2000);
}

/*
 * Gain for a talker at azimuth_deg through the beamformer as it stands
 * (held, so nothing more is learned and the beam stays put), relative to the
 * fixed beam, in dB.
 */
static double talker_gain_db(double azimuth_deg)
{
    static struct le_beamformer nulled, fixed;
    static float speech[LE_VOICE_RATE];
    static int16_t frames[LE_VOICE_RATE][LE_VOICE_LOGICAL_CHANNELS];
    unsigned int seed = 7;
    double with = 0.0, without = 0.0;
    size_t i;

    for (i = 0; i < LE_VOICE_RATE; ++i) {
        seed = seed * 1103515245U + 12345U;
        speech[i] = (float)((int)((seed >> 16) % 8001) - 4000);
    }
    noise_source_frames(azimuth_deg, speech, LE_VOICE_RATE, frames);
    nulled = bf;
    fixed = bf;
    le_beamformer_null(&fixed, 0);
    le_beamformer_hold(&nulled, 1);
    le_beamformer_hold(&fixed, 1);
    for (i = 0; i < LE_VOICE_RATE; ++i) {
        double a = le_beamformer_sample(&nulled, frames[i]);
        double b = le_beamformer_sample(&fixed, frames[i]);
        if (i >= LE_VOICE_RATE / 8) {
            with += a * a;
            without += b * b;
        }
    }
    CHECK(nulled.selected == bf.selected);
    return 10.0 * log10((with + 1.0) / (without + 1.0));
}

/*
 * The learned null: off, nothing changes; on, the TV comes down on the
 * selected beam and a talker on that beam does not, also when they talked
 * while it was learning.
 */
static void test_learned_null(void)
{
    int final_az = 0, settled_az;
    double off_rms, on_rms, on_axis, off_axis, reduction;

    (void)run_tv(120.0, 0, 0.0, 12.0, 8.0, &settled_az, NULL, 0);
    off_rms = tv_out_rms;
    CHECK(le_beamformer_null_reduction_db(&bf) == 0.0f);
    (void)run_tv(120.0, 0, 0.0, 12.0, 8.0, &final_az, NULL, 1);
    on_rms = tv_out_rms;
    reduction = le_beamformer_null_reduction_db(&bf);
    CHECK(final_az == settled_az);
    CHECK(bf.null_ready);
    on_axis = talker_gain_db((double)final_az);
    off_axis = talker_gain_db((double)final_az + 15.0);
    printf("mic-beamformer: learned null, TV at 120 deg, beam at %d deg: TV "
           "%.1f dB (reported %.1f dB), talker on the beam %+.2f dB, 15 deg "
           "off %+.2f dB\n", final_az,
           20.0 * log10(on_rms / off_rms), reduction, on_axis, off_axis);
    CHECK(on_rms < off_rms * 0.92);      /* at least 0.7 dB off the TV */
    CHECK(reduction > 0.5f);
    CHECK(fabs(on_axis) < 0.5);
    CHECK(off_axis > -2.0);
    /* A talker who speaks while it learns must not be learned as noise. */
    {
        double talker_az = (double)((final_az + 120) % 360);

        if (fabs(talker_az - 120.0) < 60.0)
            talker_az = (double)((final_az + 240) % 360);
        (void)run_tv(120.0, 1, talker_az, 4.0, 2.0, &final_az, NULL, 1);
        on_axis = talker_gain_db(talker_az);
        printf("mic-beamformer: learned null with a talker at %.0f deg "
               "from 4 s: beam at %d deg, talker %+.2f dB\n", talker_az,
               final_az, on_axis);
        CHECK(final_az == (int)talker_az);
        CHECK(on_axis > -1.0);
    }
}

static void test_parse(void)
{
    CHECK(le_beamformer_parse_mics("0,1,3,4") == LE_BEAM_DEFAULT_MIC_MASK);
    CHECK(le_beamformer_parse_mics("all") == LE_BEAM_ALL_MIC_MASK);
    CHECK(le_beamformer_parse_mics("6") == (1U << 6));
    CHECK(le_beamformer_parse_mics("7") == 0);
    CHECK(le_beamformer_parse_mics("0,,1") == 0);
    CHECK(le_beamformer_parse_mics("0,0") == 0);
    CHECK(le_beamformer_parse_mics("") == 0);
    CHECK(le_beamformer_parse_mics(NULL) == 0);
    CHECK(le_beamformer_init(&bf, 1U << 3, 8) < 0);
    CHECK(le_beamformer_init(&bf, LE_BEAM_DEFAULT_MIC_MASK, 0) < 0);
    CHECK(le_beamformer_init(&bf, LE_BEAM_DEFAULT_MIC_MASK,
                             LE_BEAM_MAX_BEAMS + 1) < 0);
    puts("mic-beamformer: microphone subsets parse and validate");
}

/*
 * A tone on a beam axis must pass at unity gain through that beam, for every
 * microphone subset, and speech-like bursts must steer selection to it.
 */
static void test_on_axis_unity_and_selection(void)
{
    static const unsigned int masks[] = {
        LE_BEAM_DEFAULT_MIC_MASK, LE_BEAM_ALL_MIC_MASK,
        (1U << 0) | (1U << 3)};
    static const double tones[] = {500.0, 1000.0, 2000.0, 3500.0};
    unsigned int mi, ti, beam;

    for (mi = 0; mi < sizeof(masks) / sizeof(masks[0]); ++mi) {
        for (ti = 0; ti < sizeof(tones) / sizeof(tones[0]); ++ti) {
            for (beam = 0; beam < LE_BEAM_DEFAULT_BEAMS; ++beam) {
                int az = (int)(beam * 360 / LE_BEAM_DEFAULT_BEAMS);
                double db = 20.0 * log10(run_tone(masks[mi], tones[ti], az, az));
                if (fabs(db) > 1.0)
                    fprintf(stderr, "mask %#x %g Hz beam %d: %.2f dB\n",
                            masks[mi], tones[ti], az, db);
                CHECK(fabs(db) <= 1.0);
            }
        }
    }
    /* A two-microphone pair cannot tell mirror images apart; skip it. */
    for (mi = 0; mi < 2; ++mi) {
        for (beam = 0; beam < LE_BEAM_DEFAULT_BEAMS; beam += 2) {
            int az = (int)(beam * 360 / LE_BEAM_DEFAULT_BEAMS);
            int picked = run_bursts(masks[mi], az);
            int err = abs(picked - az) % 360;

            /*
             * Hysteresis (1.5 dB) may leave selection on a neighbouring beam,
             * which costs well under a decibel (see test_between_beams).
             */
            if (err > 180)
                err = 360 - err;
            if (err > 360 / LE_BEAM_DEFAULT_BEAMS)
                fprintf(stderr, "mask %#x bursts from %d: picked %d\n",
                        masks[mi], az, picked);
            CHECK(err <= 360 / LE_BEAM_DEFAULT_BEAMS);
        }
    }
    puts("mic-beamformer: on-axis tones pass at unity; bursts select their beam");
}

/* A steady source (music, hum) must not capture the selection. */
static void test_steady_source_ignored(void)
{
    double gain = run_tone(LE_BEAM_DEFAULT_MIC_MASK, 1000.0, 90.0, -1);

    (void)gain;
    CHECK(le_beamformer_selected_azimuth(&bf) == 0);
    puts("mic-beamformer: a steady tone does not steer the selection");
}

/* Midway between two beams the loss must stay small. */
static void test_between_beams(void)
{
    double half = 180.0 / LE_BEAM_DEFAULT_BEAMS;
    double db4 = 20.0 * log10(run_tone(LE_BEAM_DEFAULT_MIC_MASK, 2000.0, half, 0));
    double db7 = 20.0 * log10(run_tone(LE_BEAM_ALL_MIC_MASK, 2000.0, half, 0));

    printf("mic-beamformer: 2 kHz %.0f deg off-axis: 4 mics %.2f dB, 7 mics %.2f dB\n",
           half, db4, db7);
    CHECK(db4 > -2.0);
    CHECK(db7 > -2.0);
}

/*
 * Uncorrelated noise on each lane: the selected beam's output noise relative
 * to one microphone is the white-noise gain.  The design floor is -3 dB, so the
 * beam must never amplify sensor noise by more than that.
 */
static void test_sensor_noise(void)
{
    static const unsigned int masks[] = {LE_BEAM_DEFAULT_MIC_MASK,
                                         LE_BEAM_ALL_MIC_MASK};
    static int16_t out[FRAMES];
    unsigned int mi;

    for (mi = 0; mi < 2; ++mi) {
        unsigned int seed = 12345;
        size_t i;
        double in_rms = 1000.0, out_rms, db;

        CHECK(le_beamformer_init(&bf, masks[mi], LE_BEAM_DEFAULT_BEAMS) == 0);
        for (i = 0; i < FRAMES; ++i) {
            int16_t frame[LE_VOICE_LOGICAL_CHANNELS];
            unsigned int m;

            /* Rotate the pinned beam so every beam's noise is checked. */
            if (i % (FRAMES / LE_BEAM_DEFAULT_BEAMS) == 0)
                le_beamformer_lock(&bf, (int)(i / (FRAMES / LE_BEAM_DEFAULT_BEAMS)) *
                                        360 / LE_BEAM_DEFAULT_BEAMS);
            for (m = 0; m < LE_VOICE_LOGICAL_CHANNELS; ++m) {
                double u1, u2;
                seed = seed * 1103515245U + 12345U;
                u1 = ((seed >> 8) + 1.0) / 16777217.0;
                seed = seed * 1103515245U + 12345U;
                u2 = (seed >> 8) / 16777216.0;
                frame[m] = (int16_t)lrint(in_rms * sqrt(-2.0 * log(u1)) *
                                          cos(2.0 * TEST_PI * u2));
            }
            out[i] = le_beamformer_sample(&bf, frame);
        }
        out_rms = rms_tail(out, FRAMES, LE_VOICE_RATE);
        db = 20.0 * log10(out_rms / in_rms);
        printf("mic-beamformer: white sensor noise, %u mics: %+.2f dB\n",
               bf.mic_count, db);
        CHECK(db < 3.5);
    }
}

static void test_mix_modes(void)
{
    int16_t frame[LE_VOICE_LOGICAL_CHANNELS] = {100, -100, 7, 0, 300, 301, 9999};

    CHECK(le_mic_mix_parse("beamformer") == LE_MIC_MIX_BEAMFORMER);
    CHECK(le_mic_mix_parse("average") == LE_MIC_MIX_AVERAGE);
    CHECK(le_mic_mix_parse("single") == LE_MIC_MIX_SINGLE);
    CHECK(le_mic_mix_parse("Average") == -1);
    CHECK(le_mic_mix_parse("") == -1);
    CHECK(le_mic_mix_parse(NULL) == -1);
    CHECK(strcmp(le_mic_mix_name(LE_MIC_MIX_AVERAGE), "average") == 0);
    CHECK(le_mic_mix_name(LE_MIC_MIX_COUNT) == NULL);
    int16_t pair[LE_VOICE_LOGICAL_CHANNELS] = {1, 2, 0, 0, 0, 0, 0};

    CHECK(le_mic_mix_average(frame, LE_BEAM_DEFAULT_MIC_MASK) == 75);
    CHECK(le_mic_mix_average(pair, 3U) == 2);
    pair[0] = -1;
    pair[1] = -2;
    CHECK(le_mic_mix_average(pair, 3U) == -2);
    CHECK(le_mic_mix_average(frame, (1U << 0) | (1U << 1)) == 0);
    CHECK(le_mic_mix_average(frame, 1U << 6) == 9999);
    CHECK(le_mic_mix_average(frame, 0) == 0);
    CHECK(le_mic_mix_single_lane(LE_BEAM_DEFAULT_MIC_MASK) == 0);
    CHECK(le_mic_mix_single_lane(1U << 4) == 4);
    CHECK(le_mic_mix_single_lane(0) == -1);
    {
        int16_t lanes[LE_VOICE_LOGICAL_CHANNELS] = {10, 20, 30, 40, 50, 60, 70};

        CHECK(le_mic_mix_single(lanes, LE_BEAM_DEFAULT_MIC_MASK, -1) == 10);
        CHECK(le_mic_mix_single(lanes, LE_BEAM_DEFAULT_MIC_MASK, 4) == 50);
        CHECK(le_mic_mix_single(lanes, LE_BEAM_DEFAULT_MIC_MASK, 6) == 70);
        CHECK(le_mic_mix_single(lanes, LE_BEAM_DEFAULT_MIC_MASK, 9) == 10);
        CHECK(le_mic_mix_single(lanes, 0, -1) == 0);
    }
    puts("mic-beamformer: mix modes parse, average and pick a lane");
}

int main(void)
{
    test_parse();
    test_mix_modes();
    test_on_axis_unity_and_selection();
    test_steady_source_ignored();
    test_tv_does_not_steer();
    test_learned_null();
    test_talker_over_own_music();
    test_playback_hold();
    test_between_beams();
    test_sensor_noise();
    return 0;
}
