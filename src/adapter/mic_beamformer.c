#include "mic_beamformer.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "mic_array_geometry.h"

#define BEAM_PI 3.14159265358979323846
/* Speech band used to score beams: bins 5..64 are 312 Hz to 4 kHz. */
#define BEAM_SCORE_FIRST_BIN 5
#define BEAM_SCORE_LAST_BIN 64
/* Per-hop power smoothing (one hop is 8 ms). */
#define BEAM_POWER_SMOOTHING 0.8f
/*
 * Each beam keeps a noise floor that falls at once and rises 3 dB per second
 * (minimum tracking).  Beams are scored by power over floor, a running SNR,
 * so a talker's bursts win over a loud steady source such as music from the
 * device's own speaker, which raises its beam's floor as well as its power.
 * The score is smoothed over ~200 ms.
 */
#define BEAM_FLOOR_RISE 1.00554f
#define BEAM_SCORE_SMOOTHING 0.96f
/* A rival beam must score 1.5 dB higher for 12 hops (96 ms) to take over. */
#define BEAM_SWITCH_RATIO 1.4125f
#define BEAM_SWITCH_HOPS 12U
/* While the speaker plays (le_beamformer_hold): 2 dB for 31 hops (248 ms). */
#define BEAM_HOLD_SWITCH_RATIO 1.5849f
#define BEAM_HOLD_SWITCH_HOPS 31U
/*
 * Only a beam that is clearly carrying something above its floor (3 dB) may
 * take over.  Between utterances every beam sits at its floor, and without
 * this gate the selection would random-walk and greet the next utterance
 * pointing the wrong way; with it, the beam stays on the last talker.
 */
#define BEAM_ACTIVE_SCORE 2.0f
/*
 * Spatial score.  A loud source that stays put (a TV, a game, music from
 * another speaker) raises every beam, the beam facing it most, and its
 * loudness and colour keep changing, so power over a per-beam floor jumps
 * around on all beams and the selection used to wander between them
 * (24 switches a minute on a real Echo in front of a TV) and settle on the
 * TV side.  So beams are also compared against their own long-term level, per
 * sub-band, by their share of the band's energy: each beam's share is
 * compared with its long-term share (an ~8 s average of the share, every hop
 * counted alike, so loudness does not weigh in).  A steady source's spatial
 * pattern becomes the long-term shares, so it scores ~1 on every beam
 * however loud it gets or whatever its colour; a talker who starts from a
 * new direction raises their beam's share and scores above 1 there.  The
 * long-term shares follow four times slower while the selected beam stands
 * out within BEAM_TALK_HOPS (3 s) of being chosen, so a wake word does not
 * teach them the talker; only that long, or a beam that stood out by chance
 * would keep them slow and itself standing out.  For the first 2 s they
 * follow fast, so start-up does not leave them on one unlucky first hop.
 */
static const unsigned int beam_band_first[LE_BEAM_BANDS + 1] = {5, 13, 25, 41, 65};
#define BEAM_LONGTERM_RATE 0.001f
#define BEAM_LONGTERM_RATE_SLOW 0.00025f
#define BEAM_LONGTERM_RATE_WARMUP 0.01f
#define BEAM_WARMUP_HOPS 250UL
#define BEAM_TALK_HOPS 375UL
#define BEAM_SPATIAL_SMOOTHING 0.96f
/*
 * Shares move less than powers (a talker's beam holds maybe 1.5-2x its usual
 * share), so the thresholds are smaller than the power ones: the winner must
 * score 0.8 dB above "no different" and 0.5 dB above the selected beam
 * (1 dB while the speaker plays, see le_beamformer_hold) for the usual
 * 96 ms (248 ms).
 */
#define BEAM_SPATIAL_ACTIVE 1.2f
#define BEAM_SPATIAL_RATIO 1.12f
#define BEAM_HOLD_SPATIAL_RATIO 1.25f

struct cplx { double re, im; };

static void mic_position(unsigned int lane, double *x, double *y)
{
    double radius = LE_MIC_ARRAY_RING_RADIUS_UM * 1e-6;
    double angle;

    if (lane == LE_MIC_ARRAY_CENTRE_LANE) {
        *x = 0.0;
        *y = 0.0;
        return;
    }
    angle = (LE_MIC_ARRAY_LANE0_AZIMUTH_DEG +
             (double)lane * LE_MIC_ARRAY_RING_STEP_DEG) * BEAM_PI / 180.0;
    *x = radius * cos(angle);
    *y = radius * sin(angle);
}

/*
 * Solve A x = b for a small dense complex system by Gaussian elimination with
 * partial pivoting.  A and b are overwritten.  Returns -1 when singular.
 */
static int solve(struct cplx a[LE_VOICE_LOGICAL_CHANNELS]
                              [LE_VOICE_LOGICAL_CHANNELS],
                 struct cplx b[LE_VOICE_LOGICAL_CHANNELS], unsigned int n)
{
    unsigned int col, row, k;

    for (col = 0; col < n; ++col) {
        unsigned int pivot = col;
        double best = a[col][col].re * a[col][col].re +
                      a[col][col].im * a[col][col].im;
        struct cplx inv;
        double norm;

        for (row = col + 1; row < n; ++row) {
            double mag = a[row][col].re * a[row][col].re +
                         a[row][col].im * a[row][col].im;
            if (mag > best) {
                best = mag;
                pivot = row;
            }
        }
        if (best < 1e-30)
            return -1;
        if (pivot != col) {
            struct cplx t;
            for (k = 0; k < n; ++k) {
                t = a[col][k]; a[col][k] = a[pivot][k]; a[pivot][k] = t;
            }
            t = b[col]; b[col] = b[pivot]; b[pivot] = t;
        }
        norm = a[col][col].re * a[col][col].re +
               a[col][col].im * a[col][col].im;
        inv.re = a[col][col].re / norm;
        inv.im = -a[col][col].im / norm;
        for (row = col + 1; row < n; ++row) {
            struct cplx f;
            f.re = a[row][col].re * inv.re - a[row][col].im * inv.im;
            f.im = a[row][col].re * inv.im + a[row][col].im * inv.re;
            for (k = col; k < n; ++k) {
                a[row][k].re -= f.re * a[col][k].re - f.im * a[col][k].im;
                a[row][k].im -= f.re * a[col][k].im + f.im * a[col][k].re;
            }
            b[row].re -= f.re * b[col].re - f.im * b[col].im;
            b[row].im -= f.re * b[col].im + f.im * b[col].re;
        }
    }
    for (row = n; row-- > 0;) {
        struct cplx s = b[row];
        double norm;
        for (k = row + 1; k < n; ++k) {
            s.re -= a[row][k].re * b[k].re - a[row][k].im * b[k].im;
            s.im -= a[row][k].re * b[k].im + a[row][k].im * b[k].re;
        }
        norm = a[row][row].re * a[row][row].re +
               a[row][row].im * a[row][row].im;
        b[row].re = (s.re * a[row][row].re + s.im * a[row][row].im) / norm;
        b[row].im = (s.im * a[row][row].re - s.re * a[row][row].im) / norm;
    }
    return 0;
}

/*
 * MVDR weights against a noise model q (Hermitian, trace n; left unchanged)
 * loaded by mu, for steering vector d:
 * w = (q + mu I)^-1 d / (d^H (q + mu I)^-1 d).  Returns the white-noise gain
 * 1/|w|^2, or a negative value when singular.
 */
static double mvdr(struct cplx q[LE_VOICE_LOGICAL_CHANNELS]
                                      [LE_VOICE_LOGICAL_CHANNELS],
                   const struct cplx d[LE_VOICE_LOGICAL_CHANNELS],
                   unsigned int n, double mu,
                   struct cplx w[LE_VOICE_LOGICAL_CHANNELS])
{
    struct cplx a[LE_VOICE_LOGICAL_CHANNELS][LE_VOICE_LOGICAL_CHANNELS];
    struct cplx denom = {0.0, 0.0};
    double norm, energy = 0.0;
    unsigned int i, j;

    for (i = 0; i < n; ++i) {
        for (j = 0; j < n; ++j) {
            a[i][j] = q[i][j];
            if (i == j)
                a[i][j].re += mu;
        }
        w[i] = d[i];
    }
    if (solve(a, w, n) < 0)
        return -1.0;
    for (i = 0; i < n; ++i) {
        /* d^H x */
        denom.re += d[i].re * w[i].re + d[i].im * w[i].im;
        denom.im += d[i].re * w[i].im - d[i].im * w[i].re;
    }
    norm = denom.re * denom.re + denom.im * denom.im;
    if (norm < 1e-30)
        return -1.0;
    for (i = 0; i < n; ++i) {
        struct cplx v = w[i];
        w[i].re = (v.re * denom.re + v.im * denom.im) / norm;
        w[i].im = (v.im * denom.re - v.re * denom.im) / norm;
        energy += w[i].re * w[i].re + w[i].im * w[i].im;
    }
    return energy > 0.0 ? 1.0 / energy : -1.0;
}

/*
 * MVDR against q with the smallest loading (found by bisection in log
 * steps) that keeps white-noise gain above LE_BEAM_WNG_MIN_DB, so the beam
 * never trades robustness to microphone mismatch and sensor noise for
 * directivity.  Returns -1 when no loading gives a usable solution.
 */
static int loaded_mvdr(struct cplx q[LE_VOICE_LOGICAL_CHANNELS]
                                          [LE_VOICE_LOGICAL_CHANNELS],
                       const struct cplx d[LE_VOICE_LOGICAL_CHANNELS],
                       unsigned int n, int steps,
                       struct cplx w[LE_VOICE_LOGICAL_CHANNELS])
{
    double wng_min = pow(10.0, LE_BEAM_WNG_MIN_DB / 10.0);
    double lo = 1e-6, hi = 1e3;
    int step;

    if (mvdr(q, d, n, lo, w) >= wng_min)
        return 0;
    for (step = 0; step < steps; ++step) {
        double mid = sqrt(lo * hi);
        if (mvdr(q, d, n, mid, w) >= wng_min)
            hi = mid;
        else
            lo = mid;
    }
    return mvdr(q, d, n, hi, w) < 0.0 ? -1 : 0;
}

/* Spherically diffuse coherence sin(x)/x, x = 2 pi f r / c, as a matrix. */
static void diffuse(const double px[], const double py[], unsigned int n,
                    double frequency,
                    struct cplx q[LE_VOICE_LOGICAL_CHANNELS]
                                 [LE_VOICE_LOGICAL_CHANNELS])
{
    double c = LE_MIC_ARRAY_SPEED_OF_SOUND_MM_S * 1e-3;
    unsigned int i, j;

    for (i = 0; i < n; ++i) {
        for (j = 0; j < n; ++j) {
            double r = hypot(px[i] - px[j], py[i] - py[j]);
            double x = 2.0 * BEAM_PI * frequency * r / c;
            q[i][j].re = x < 1e-9 ? 1.0 : sin(x) / x;
            q[i][j].im = 0.0;
        }
    }
}

static void steering(const double px[], const double py[], unsigned int n,
                     double frequency, double azimuth,
                     struct cplx d[LE_VOICE_LOGICAL_CHANNELS])
{
    double c = LE_MIC_ARRAY_SPEED_OF_SOUND_MM_S * 1e-3;
    double ux = cos(azimuth), uy = sin(azimuth);
    unsigned int m;

    for (m = 0; m < n; ++m) {
        /* A plane wave from the look direction reaches a microphone further
           along it earlier: arrival delay is -(p . u) / c. */
        double tau = -(px[m] * ux + py[m] * uy) / c;
        double phase = -2.0 * BEAM_PI * frequency * tau;
        d[m].re = cos(phase);
        d[m].im = sin(phase);
    }
}

static int design(struct le_beamformer *bf)
{
    struct cplx gamma[LE_VOICE_LOGICAL_CHANNELS][LE_VOICE_LOGICAL_CHANNELS];
    unsigned int n = bf->mic_count, k, b, i;

    for (i = 0; i < n; ++i)
        mic_position(bf->mics[i], &bf->mic_x[i], &bf->mic_y[i]);
    for (k = 0; k < LE_BEAM_BINS; ++k) {
        double frequency = (double)k * LE_VOICE_RATE / LE_BEAM_FFT;
        struct cplx d[LE_VOICE_LOGICAL_CHANNELS], w[LE_VOICE_LOGICAL_CHANNELS];

        diffuse(bf->mic_x, bf->mic_y, n, frequency, gamma);
        /*
         * Each beam gets its own loading.  Beams are not all alike: a
         * four-microphone square only repeats every 90 degrees, so a beam
         * aimed at a microphone needs different loading from one aimed
         * between two.
         */
        for (b = 0; b < bf->beam_count; ++b) {
            steering(bf->mic_x, bf->mic_y, n, frequency,
                     bf->azimuth_deg[b] * BEAM_PI / 180.0, d);
            if (loaded_mvdr(gamma, d, n, 40, w) < 0)
                return -1;
            for (i = 0; i < n; ++i) {
                /* Store conj(w) so the hot loop is a plain multiply-add. */
                bf->w_re[b][k][i] = (float)w[i].re;
                bf->w_im[b][k][i] = (float)-w[i].im;
            }
        }
    }
    return 0;
}

/*
 * Learned null.  The noise covariance of every bin from NULL_FIRST_BIN up is
 * learned (an ~2 s average) only while the selected beam is no louder than
 * the average beam, and not while the speaker plays (see
 * le_beamformer_hold).  The selection avoids a steady source, so with only
 * the TV on the selected beam is one of the quiet ones; a talker on it makes
 * it the loudest, and is not learned as noise.  The selected beam is then redesigned,
 * NULL_BINS_PER_HOP bins per hop so no hop runs long, against
 * (1 - NULL_LEARNED_WEIGHT) diffuse + NULL_LEARNED_WEIGHT learned (scaled to
 * the same trace), with the same white-noise gain floor as the fixed beams.
 * Keeping some diffuse model and the floor stops the beam from chasing
 * every detail of the room.  Below ~300 Hz the array is too small to null
 * anything, so those bins keep the fixed weights.
 */
#define NULL_FIRST_BIN 5U
#define NULL_LAST_BIN (LE_BEAM_BINS - 2U)
#define NULL_LEARN_RATE 0.004f
#define NULL_MIN_LEARNED 250UL
#define NULL_BINS_PER_HOP 4U
#define NULL_LEARNED_WEIGHT 0.9
#define NULL_REPORT_SMOOTHING 0.999f

static void null_design_bin(struct le_beamformer *bf, unsigned int k)
{
    struct cplx q[LE_VOICE_LOGICAL_CHANNELS][LE_VOICE_LOGICAL_CHANNELS];
    struct cplx d[LE_VOICE_LOGICAL_CHANNELS], w[LE_VOICE_LOGICAL_CHANNELS];
    double frequency = (double)k * LE_VOICE_RATE / LE_BEAM_FFT;
    double trace = 0.0, scale;
    unsigned int n = bf->mic_count, b = bf->null_beam, i, j;

    for (i = 0; i < n; ++i)
        trace += bf->cov_re[k][i][i];
    if (trace > 1e-6) {
        diffuse(bf->mic_x, bf->mic_y, n, frequency, q);
        scale = NULL_LEARNED_WEIGHT * (double)n / trace;
        for (i = 0; i < n; ++i) {
            for (j = 0; j < n; ++j) {
                /* Only the upper triangle is learned; R is Hermitian. */
                double re = i <= j ? bf->cov_re[k][i][j] : bf->cov_re[k][j][i];
                double im = i <= j ? bf->cov_im[k][i][j] : -bf->cov_im[k][j][i];

                q[i][j].re = (1.0 - NULL_LEARNED_WEIGHT) * q[i][j].re + scale * re;
                q[i][j].im = (1.0 - NULL_LEARNED_WEIGHT) * q[i][j].im + scale * im;
            }
        }
        steering(bf->mic_x, bf->mic_y, n, frequency,
                 bf->azimuth_deg[b] * BEAM_PI / 180.0, d);
        if (loaded_mvdr(q, d, n, 24, w) == 0) {
            for (i = 0; i < n; ++i) {
                bf->a_re[k][i] = (float)w[i].re;
                bf->a_im[k][i] = (float)-w[i].im;
            }
            return;
        }
    }
    for (i = 0; i < n; ++i) {
        bf->a_re[k][i] = bf->w_re[b][k][i];
        bf->a_im[k][i] = bf->w_im[b][k][i];
    }
}

static void null_update(struct le_beamformer *bf,
                        float xr[][LE_BEAM_BINS], float xi[][LE_BEAM_BINS],
                        int quiet)
{
    unsigned int n = bf->mic_count, k, i, j, done;

    if (quiet && !bf->hold) {
        float rate = bf->null_learned ? NULL_LEARN_RATE : 1.0f;

        for (k = NULL_FIRST_BIN; k <= NULL_LAST_BIN; ++k) {
            for (i = 0; i < n; ++i) {
                for (j = i; j < n; ++j) {
                    /* x_i conj(x_j) */
                    float re = xr[i][k] * xr[j][k] + xi[i][k] * xi[j][k];
                    float im = xi[i][k] * xr[j][k] - xr[i][k] * xi[j][k];
                    bf->cov_re[k][i][j] += rate * (re - bf->cov_re[k][i][j]);
                    bf->cov_im[k][i][j] += rate * (im - bf->cov_im[k][i][j]);
                }
            }
        }
        ++bf->null_learned;
        bf->null_dirty = 1;
    }
    if (bf->null_beam != bf->selected) {
        /* New beam: fixed weights until a whole sweep is designed for it. */
        bf->null_beam = bf->selected;
        bf->null_ready = 0;
        bf->null_next_bin = NULL_FIRST_BIN;
    }
    if (bf->null_learned < NULL_MIN_LEARNED)
        return;
    /* Sweep while one is under way, when there is none yet, or when the
       field has been learned since; a held beam keeps its weights. */
    if (bf->null_next_bin == NULL_FIRST_BIN && bf->null_ready &&
        (!bf->null_dirty || bf->hold))
        return;
    if (bf->null_next_bin == NULL_FIRST_BIN)
        bf->null_dirty = 0;
    for (done = 0; done < NULL_BINS_PER_HOP; ++done) {
        null_design_bin(bf, bf->null_next_bin);
        if (++bf->null_next_bin > NULL_LAST_BIN) {
            bf->null_next_bin = NULL_FIRST_BIN;
            bf->null_ready = 1;
            break;
        }
    }
}

static void fft(const struct le_beamformer *bf, float re[], float im[])
{
    unsigned int i, j = 0, len;

    for (i = 1; i < LE_BEAM_FFT; ++i) {
        unsigned int bit = LE_BEAM_FFT >> 1;
        for (; j & bit; bit >>= 1)
            j ^= bit;
        j ^= bit;
        if (i < j) {
            float t = re[i]; re[i] = re[j]; re[j] = t;
            t = im[i]; im[i] = im[j]; im[j] = t;
        }
    }
    for (len = 2; len <= LE_BEAM_FFT; len <<= 1) {
        unsigned int half = len >> 1, stride = LE_BEAM_FFT / len;
        for (i = 0; i < LE_BEAM_FFT; i += len) {
            for (j = 0; j < half; ++j) {
                float wr = bf->twiddle_re[j * stride];
                float wi = bf->twiddle_im[j * stride];
                unsigned int p = i + j, q = p + half;
                float tr = re[q] * wr - im[q] * wi;
                float ti = re[q] * wi + im[q] * wr;
                re[q] = re[p] - tr; im[q] = im[p] - ti;
                re[p] += tr; im[p] += ti;
            }
        }
    }
}

int le_beamformer_init(struct le_beamformer *bf,
                       unsigned int mic_mask, unsigned int beam_count)
{
    unsigned int i;

    memset(bf, 0, sizeof(*bf));
    if (beam_count == 0 || beam_count > LE_BEAM_MAX_BEAMS)
        return -1;
    mic_mask &= LE_BEAM_ALL_MIC_MASK;
    for (i = 0; i < LE_VOICE_LOGICAL_CHANNELS; ++i)
        if (mic_mask & (1U << i))
            bf->mics[bf->mic_count++] = (uint8_t)i;
    if (bf->mic_count < 2)
        return -1;
    bf->mic_mask = mic_mask;
    bf->beam_count = beam_count;
    bf->locked = -1;
    for (i = 0; i < beam_count; ++i)
        bf->azimuth_deg[i] = (int)(i * 360U / beam_count);
    for (i = 0; i < LE_BEAM_FFT; ++i)
        /* Periodic sqrt-Hann for analysis and synthesis: at 50% overlap the
           product sums to exactly one, so a pass-through reconstructs. */
        bf->window[i] = (float)sqrt(0.5 - 0.5 * cos(2.0 * BEAM_PI * i /
                                                   LE_BEAM_FFT));
    for (i = 0; i < LE_BEAM_FFT / 2; ++i) {
        bf->twiddle_re[i] = (float)cos(-2.0 * BEAM_PI * i / LE_BEAM_FFT);
        bf->twiddle_im[i] = (float)sin(-2.0 * BEAM_PI * i / LE_BEAM_FFT);
    }
    return design(bf);
}

static void process_hop(struct le_beamformer *bf)
{
    static float xr[LE_VOICE_LOGICAL_CHANNELS][LE_BEAM_BINS];
    static float xi[LE_VOICE_LOGICAL_CHANNELS][LE_BEAM_BINS];
    float re[LE_BEAM_FFT], im[LE_BEAM_FFT];
    float yr[LE_BEAM_BINS], yi[LE_BEAM_BINS];
    unsigned int m, k, b, best = 0;

    for (m = 0; m < bf->mic_count; ++m) {
        for (k = 0; k < LE_BEAM_FFT; ++k) {
            re[k] = bf->input[m][k] * bf->window[k];
            im[k] = 0.0f;
        }
        fft(bf, re, im);
        for (k = 0; k < LE_BEAM_BINS; ++k) {
            xr[m][k] = re[k];
            xi[m][k] = im[k];
        }
    }
    for (b = 0; b < bf->beam_count; ++b) {
        float energy = 0.0f;
        unsigned int q;

        for (q = 0; q < LE_BEAM_BANDS; ++q) {
            float band = 0.0f;

            for (k = beam_band_first[q]; k < beam_band_first[q + 1]; ++k) {
                float sr = 0.0f, si = 0.0f;
                for (m = 0; m < bf->mic_count; ++m) {
                    sr += bf->w_re[b][k][m] * xr[m][k] - bf->w_im[b][k][m] * xi[m][k];
                    si += bf->w_re[b][k][m] * xi[m][k] + bf->w_im[b][k][m] * xr[m][k];
                }
                band += sr * sr + si * si;
            }
            energy += band;
            if (!bf->primed)
                bf->band_power[b][q] = band + 1e-3f;
            bf->band_power[b][q] = BEAM_POWER_SMOOTHING * bf->band_power[b][q] +
                                   (1.0f - BEAM_POWER_SMOOTHING) * band;
        }
        if (!bf->primed) {
            /* Start every beam at its first measurement, scored 0 dB. */
            bf->power[b] = bf->floor[b] = energy;
            bf->score[b] = 1.0f;
            bf->spatial[b] = 1.0f;
        }
        bf->power[b] = BEAM_POWER_SMOOTHING * bf->power[b] +
                       (1.0f - BEAM_POWER_SMOOTHING) * energy;
        if (bf->floor[b] <= 0.0f || bf->power[b] < bf->floor[b])
            bf->floor[b] = bf->power[b];
        else
            bf->floor[b] *= BEAM_FLOOR_RISE;
        bf->score[b] = BEAM_SCORE_SMOOTHING * bf->score[b] +
                       (1.0f - BEAM_SCORE_SMOOTHING) *
                       (bf->power[b] / (bf->floor[b] + 1e-3f));
    }
    {
        /* Spatial score (see BEAM_SPATIAL_ACTIVE). */
        float rise[LE_BEAM_MAX_BEAMS] = {0.0f};
        int standing_out = bf->primed &&
                           bf->spatial[bf->selected] > BEAM_SPATIAL_ACTIVE &&
                           bf->hops - bf->switch_hop < BEAM_TALK_HOPS;
        float rate = bf->hops < BEAM_WARMUP_HOPS ? BEAM_LONGTERM_RATE_WARMUP
                     : standing_out             ? BEAM_LONGTERM_RATE_SLOW
                                                : BEAM_LONGTERM_RATE;
        unsigned int q;

        for (q = 0; q < LE_BEAM_BANDS; ++q) {
            float total = 0.0f;

            for (b = 0; b < bf->beam_count; ++b)
                total += bf->band_power[b][q];
            total += 1e-9f;
            for (b = 0; b < bf->beam_count; ++b) {
                float share = bf->band_power[b][q] / total;

                if (!bf->primed)
                    bf->band_longterm[b][q] = share;
                rise[b] += share / (bf->band_longterm[b][q] + 1e-9f);
                bf->band_longterm[b][q] += rate * (share -
                                                   bf->band_longterm[b][q]);
            }
        }
        for (b = 0; b < bf->beam_count; ++b) {
            bf->spatial[b] = BEAM_SPATIAL_SMOOTHING * bf->spatial[b] +
                             (1.0f - BEAM_SPATIAL_SMOOTHING) *
                                 (rise[b] / (float)LE_BEAM_BANDS);
            if (bf->spatial[b] > bf->spatial[best])
                best = b;
        }
    }
    bf->primed = 1;
    ++bf->hops;
    if (bf->locked >= 0) {
        bf->selected = (unsigned int)bf->locked;
        bf->candidate_frames = 0;
    } else if (best != bf->selected && bf->score[best] > BEAM_ACTIVE_SCORE &&
        bf->spatial[best] > BEAM_SPATIAL_ACTIVE &&
        bf->spatial[best] > bf->spatial[bf->selected] *
                                (bf->hold ? BEAM_HOLD_SPATIAL_RATIO
                                          : BEAM_SPATIAL_RATIO)) {
        if (best == bf->candidate) {
            if (++bf->candidate_frames >=
                (bf->hold ? BEAM_HOLD_SWITCH_HOPS : BEAM_SWITCH_HOPS)) {
                bf->selected = best;
                bf->candidate_frames = 0;
                bf->switch_hop = bf->hops;
                ++bf->switches;
                if (bf->hold)
                    ++bf->held_switches;
            }
        } else {
            bf->candidate = best;
            bf->candidate_frames = 1;
        }
    } else {
        bf->candidate_frames = 0;
    }
    if (bf->null_enabled) {
        float mean = 0.0f;

        for (b = 0; b < bf->beam_count; ++b)
            mean += bf->power[b];
        mean /= (float)bf->beam_count;
        /* Quiet: the selected beam is no louder than the average beam. */
        null_update(bf, xr, xi, bf->power[bf->selected] <= mean);
    }
    b = bf->selected;
    for (k = 0; k < LE_BEAM_BINS; ++k) {
        float sr = 0.0f, si = 0.0f;
        for (m = 0; m < bf->mic_count; ++m) {
            sr += bf->w_re[b][k][m] * xr[m][k] - bf->w_im[b][k][m] * xi[m][k];
            si += bf->w_re[b][k][m] * xi[m][k] + bf->w_im[b][k][m] * xr[m][k];
        }
        yr[k] = sr;
        yi[k] = si;
    }
    if (bf->null_enabled && bf->null_ready && bf->null_beam == b) {
        float fixed = 0.0f, nulled = 0.0f;

        for (k = NULL_FIRST_BIN; k <= NULL_LAST_BIN; ++k) {
            float sr = 0.0f, si = 0.0f;
            for (m = 0; m < bf->mic_count; ++m) {
                sr += bf->a_re[k][m] * xr[m][k] - bf->a_im[k][m] * xi[m][k];
                si += bf->a_re[k][m] * xi[m][k] + bf->a_im[k][m] * xr[m][k];
            }
            if (k <= BEAM_SCORE_LAST_BIN) {
                fixed += yr[k] * yr[k] + yi[k] * yi[k];
                nulled += sr * sr + si * si;
            }
            yr[k] = sr;
            yi[k] = si;
        }
        bf->null_fixed_power = NULL_REPORT_SMOOTHING * bf->null_fixed_power +
                               (1.0f - NULL_REPORT_SMOOTHING) * fixed;
        bf->null_out_power = NULL_REPORT_SMOOTHING * bf->null_out_power +
                             (1.0f - NULL_REPORT_SMOOTHING) * nulled;
    }
    /* Inverse real FFT via the conjugate trick on the Hermitian spectrum. */
    for (k = 0; k < LE_BEAM_BINS; ++k) {
        re[k] = yr[k];
        im[k] = -yi[k];
    }
    im[0] = 0.0f;
    im[LE_BEAM_FFT / 2] = 0.0f;
    for (k = LE_BEAM_BINS; k < LE_BEAM_FFT; ++k) {
        re[k] = yr[LE_BEAM_FFT - k];
        im[k] = yi[LE_BEAM_FFT - k];
    }
    fft(bf, re, im);
    for (k = 0; k < LE_BEAM_FFT; ++k)
        re[k] *= bf->window[k] / LE_BEAM_FFT;
    for (k = 0; k < LE_BEAM_HOP; ++k) {
        float v = bf->overlap[k] + re[k];
        long rounded = lrintf(v);
        if (rounded > INT16_MAX) rounded = INT16_MAX;
        if (rounded < INT16_MIN) rounded = INT16_MIN;
        bf->output[k] = (int16_t)rounded;
        bf->overlap[k] = re[k + LE_BEAM_HOP];
    }
}

int16_t le_beamformer_sample(struct le_beamformer *bf,
                             const int16_t logical[LE_VOICE_LOGICAL_CHANNELS])
{
    unsigned int pos = LE_BEAM_HOP + bf->fill, m;
    int16_t out = bf->output[bf->fill];

    for (m = 0; m < bf->mic_count; ++m)
        bf->input[m][pos] = (float)logical[bf->mics[m]];
    if (++bf->fill == LE_BEAM_HOP) {
        process_hop(bf);
        for (m = 0; m < bf->mic_count; ++m)
            memmove(bf->input[m], bf->input[m] + LE_BEAM_HOP,
                    LE_BEAM_HOP * sizeof(float));
        bf->fill = 0;
    }
    return out;
}

void le_beamformer_lock(struct le_beamformer *bf, int azimuth_deg)
{
    unsigned int b, best = 0;
    int best_err = 360;

    if (azimuth_deg < 0) {
        bf->locked = -1;
        return;
    }
    azimuth_deg %= 360;
    for (b = 0; b < bf->beam_count; ++b) {
        int err = abs(bf->azimuth_deg[b] - azimuth_deg);
        if (err > 180)
            err = 360 - err;
        if (err < best_err) {
            best_err = err;
            best = b;
        }
    }
    bf->locked = (int)best;
    bf->selected = best;
}

float le_beamformer_beam_power(const struct le_beamformer *bf, unsigned int b)
{
    return b < bf->beam_count ? bf->power[b] : 0.0f;
}

void le_beamformer_hold(struct le_beamformer *bf, int hold)
{
    if (bf)
        bf->hold = hold ? 1 : 0;
}

void le_beamformer_null(struct le_beamformer *bf, int enabled)
{
    if (!bf || !!enabled == bf->null_enabled)
        return;
    bf->null_enabled = enabled ? 1 : 0;
    /* Off forgets the room, so turning it on later starts afresh. */
    memset(bf->cov_re, 0, sizeof(bf->cov_re));
    memset(bf->cov_im, 0, sizeof(bf->cov_im));
    bf->null_ready = 0;
    bf->null_dirty = 0;
    bf->null_learned = 0;
    bf->null_beam = bf->selected;
    bf->null_next_bin = NULL_FIRST_BIN;
    bf->null_fixed_power = 0.0f;
    bf->null_out_power = 0.0f;
}

float le_beamformer_null_reduction_db(const struct le_beamformer *bf)
{
    if (!bf || !bf->null_enabled || !bf->null_ready ||
        bf->null_out_power <= 0.0f || bf->null_fixed_power <= 0.0f)
        return 0.0f;
    return 10.0f * log10f(bf->null_fixed_power / bf->null_out_power);
}

int le_beamformer_selected_azimuth(const struct le_beamformer *bf)
{
    return bf->azimuth_deg[bf->selected];
}

unsigned int le_beamformer_parse_mics(const char *text)
{
    unsigned int mask = 0;
    const char *p = text;

    if (!text || !*text)
        return 0;
    if (!strcmp(text, "all"))
        return LE_BEAM_ALL_MIC_MASK;
    while (*p) {
        if (*p < '0' || *p >= '0' + LE_VOICE_LOGICAL_CHANNELS)
            return 0;
        if (mask & (1U << (*p - '0')))
            return 0;
        mask |= 1U << (*p - '0');
        ++p;
        if (*p == ',')
            ++p;
        else if (*p)
            return 0;
    }
    return mask;
}

int le_mic_mix_parse(const char *text)
{
    static const char *const names[LE_MIC_MIX_COUNT] = {
        "beamformer", "average", "single"
    };
    int mode;

    if (!text)
        return -1;
    for (mode = 0; mode < LE_MIC_MIX_COUNT; ++mode)
        if (!strcmp(text, names[mode]))
            return mode;
    return -1;
}

const char *le_mic_mix_name(int mode)
{
    switch (mode) {
    case LE_MIC_MIX_BEAMFORMER:
        return "beamformer";
    case LE_MIC_MIX_AVERAGE:
        return "average";
    case LE_MIC_MIX_SINGLE:
        return "single";
    default:
        return NULL;
    }
}

int16_t le_mic_mix_average(const int16_t logical[LE_VOICE_LOGICAL_CHANNELS],
                           unsigned int mic_mask)
{
    long sum = 0;
    unsigned int i, count = 0;

    for (i = 0; i < LE_VOICE_LOGICAL_CHANNELS; ++i) {
        if (!(mic_mask & (1U << i)))
            continue;
        sum += logical[i];
        ++count;
    }
    if (count == 0)
        return 0;
    /* Round half away from zero so the mean is symmetric about silence. */
    return (int16_t)(sum >= 0 ? (sum + count / 2) / count
                              : -((-sum + count / 2) / count));
}

int le_mic_mix_single_lane(unsigned int mic_mask)
{
    unsigned int i;

    for (i = 0; i < LE_VOICE_LOGICAL_CHANNELS; ++i)
        if (mic_mask & (1U << i))
            return (int)i;
    return -1;
}

int16_t le_mic_mix_single(const int16_t logical[LE_VOICE_LOGICAL_CHANNELS],
                          unsigned int mic_mask, int lane)
{
    if (lane < 0 || lane >= LE_VOICE_LOGICAL_CHANNELS)
        lane = le_mic_mix_single_lane(mic_mask);
    return lane < 0 ? 0 : logical[lane];
}
