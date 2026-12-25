/* sama_emg.h - muscle (surface EMG) gesture recognition, taught by the wearer.
 * Freestanding C11: only <stddef.h>/<stdint.h> and niyah_vad.h. No malloc, no libm, no I/O.
 *
 *   samples -> high-pass + mains notch -> 10 ms energy per channel -> start/stop detector
 *           -> 640 ms window -> features -> nearest taught gesture, or "none of them"
 *
 * One movement gives at most one result: the muscles must relax before the next one counts. */
#ifndef SAMA_EMG_H
#define SAMA_EMG_H
#include <stddef.h>
#include <stdint.h>
#include "niyah_vad.h"

#define SEMG_MAX_CH    8u
#define SEMG_BINS      8u
#define SEMG_BIN_HOPS  8u
#define SEMG_WIN_HOPS  (SEMG_BINS * SEMG_BIN_HOPS)            /* 640 ms */
#define SEMG_PRE_HOPS  6u                                     /* 60 ms from before the start */
#define SEMG_MAX_FEAT  (SEMG_MAX_CH * (SEMG_BINS + 1u))
#define SEMG_MAX_WORDS 5u
#define SEMG_MAX_REPS  40u
#define SEMG_MAX_SAMP  (SEMG_MAX_WORDS * SEMG_MAX_REPS)
#define SEMG_MIN_REPS  5u
#ifndef SEMG_OPEN
#define SEMG_OPEN      3.5f                                   /* movement starts at this many times the resting level */
#define SEMG_CLOSE     2.5f                                   /* and ends below this */
#endif

/* ---- small maths, so the header needs no libm ---- */
static inline float semg_ln(float x) {
    if (!(x > 1e-30f)) x = 1e-30f;
    int e = 0;
    while (x >= 1.41421356f) { x *= 0.5f; e++; }
    while (x < 0.70710678f) { x *= 2.0f; e--; }
    float t = (x - 1.0f) / (x + 1.0f), t2 = t * t;
    return 2.0f * t * (1.0f + t2 * (1.0f / 3.0f + t2 * (0.2f + t2 / 7.0f))) + 0.69314718f * (float)e;
}
static inline double semg_sin(double x) {                     /* 0 <= x <= pi */
    if (x > 1.5707963267948966) x = 3.141592653589793 - x;
    double x2 = x * x;
    return x * (1 - x2 / 6 * (1 - x2 / 20 * (1 - x2 / 42 * (1 - x2 / 72 * (1 - x2 / 110)))));
}
static inline double semg_cos(double x) { return x <= 1.5707963267948966 ? semg_sin(1.5707963267948966 - x) : -semg_sin(x - 1.5707963267948966); }

typedef struct { float b0, b1, b2, a1, a2; } semg_biquad_t;
static inline semg_biquad_t semg_highpass(double fs, double fc) {
    double w = 6.283185307179586 * fc / fs, c = semg_cos(w), al = semg_sin(w) / 1.4142135623730951, a0 = 1 + al;
    semg_biquad_t q = { (float)((1 + c) / 2 / a0), (float)(-(1 + c) / a0), (float)((1 + c) / 2 / a0), (float)(-2 * c / a0), (float)((1 - al) / a0) };
    return q;
}
static inline semg_biquad_t semg_notch(double fs, double fc, double quality) {
    double w = 6.283185307179586 * fc / fs, c = semg_cos(w), al = semg_sin(w) / (2 * quality), a0 = 1 + al;
    semg_biquad_t q = { (float)(1 / a0), (float)(-2 * c / a0), (float)(1 / a0), (float)(-2 * c / a0), (float)((1 - al) / a0) };
    return q;
}
static inline float semg_bq(const semg_biquad_t *q, float *z, float x) {
    float y = q->b0 * x + z[0];
    z[0] = q->b1 * x - q->a1 * y + z[1];
    z[1] = q->b2 * x - q->a2 * y;
    return y;
}

/* ---- signal -> one feature vector per movement ---- */
typedef struct {
    uint32_t rate_hz, ch, hop, n_feat;
    semg_biquad_t hp, notch;
    float z[SEMG_MAX_CH][4], prev[SEMG_MAX_CH];
    float acc[SEMG_MAX_CH], dacc[SEMG_MAX_CH];                /* energy and slope energy of this hop */
    uint32_t in_hop, settle, calib_left, calib_n;
    float noise[SEMG_MAX_CH], smooth[SEMG_MAX_CH];            /* resting power, smoothed power */
    niyah_vad_t vad;
    float ring[SEMG_PRE_HOPS][SEMG_MAX_CH], dring[SEMG_PRE_HOPS][SEMG_MAX_CH];
    uint32_t ring_n;
    float bin[SEMG_BINS][SEMG_MAX_CH], slope[SEMG_MAX_CH];
    uint32_t win_n;
    int collecting, need_rest;
    uint64_t t, onset;                                        /* sample counters */
    float feat[SEMG_MAX_FEAT];
} semg_t;

/* 0 = ok, -1 = unsupported rate or channel count. mains_hz 0 turns the notch off. */
static inline int semg_init(semg_t *s, uint32_t rate_hz, uint32_t ch, float mains_hz) {
    unsigned char *p = (unsigned char *)s;
    for (size_t i = 0; i < sizeof *s; i++) p[i] = 0;
    if (rate_hz < 500u || rate_hz > 8000u || ch < 1u || ch > SEMG_MAX_CH) return -1;
    if (mains_hz < 0.0f || mains_hz * 2.5f > (float)rate_hz) return -1;
    s->rate_hz = rate_hz; s->ch = ch; s->hop = rate_hz / 100u; s->n_feat = ch * (SEMG_BINS + 1u);
    s->hp = semg_highpass(rate_hz, 30.0);
    if (mains_hz > 0.0f) s->notch = semg_notch(rate_hz, mains_hz, 8.0);
    else s->notch.b0 = 1.0f;
    niyah_vad_cfg_t c = niyah_vad_default_cfg();              /* fed with rest-normalised levels: rest is about 0.01 */
    c.init_noise_floor = c.min_noise_floor = c.max_noise_floor = 0.01f; /* the floor is tracked per channel below */
    c.open_snr_mult = SEMG_OPEN; c.close_snr_mult = SEMG_CLOSE;
    c.min_open_rms = c.min_close_rms = 0.0f;
    c.min_open_frames = 3u; c.hangover_frames = 3u;
    niyah_vad_init(&s->vad, &c);
    s->settle = 30u; s->calib_left = 100u;                    /* 0.3 s filter settling, 1 s resting level */
    return 0;
}

/* Call after lost packets: drops a half-seen movement but keeps the resting level. */
static inline void semg_break(semg_t *s) {
    for (uint32_t c = 0; c < SEMG_MAX_CH; c++) { for (int k = 0; k < 4; k++) s->z[c][k] = 0.0f; s->prev[c] = s->acc[c] = s->dacc[c] = 0.0f; }
    s->in_hop = 0u; s->ring_n = 0u; s->collecting = 0; s->need_rest = 0; s->win_n = 0u; s->settle = 30u;
    niyah_vad_reset(&s->vad);
}

static inline void semg_win_add(semg_t *s, const float *e, const float *d) {
    uint32_t b = s->win_n / SEMG_BIN_HOPS;
    for (uint32_t c = 0; c < s->ch; c++) { s->bin[b][c] += e[c]; s->slope[c] += d[c]; }
    s->win_n++;
}

/* Feed one sample per channel. Returns 1 when a movement is complete and s->feat is ready. */
static inline int semg_push(semg_t *s, const float *x) {
    for (uint32_t c = 0; c < s->ch; c++) {
        float v = niyah_vad_is_finite_f(x[c]) ? x[c] : 0.0f;
        v = semg_bq(&s->notch, &s->z[c][2], semg_bq(&s->hp, &s->z[c][0], v));
        float d = v - s->prev[c];
        s->prev[c] = v; s->acc[c] += v * v; s->dacc[c] += d * d;
    }
    s->t++;
    if (++s->in_hop < s->hop) return 0;

    float e[SEMG_MAX_CH], d[SEMG_MAX_CH], level[SEMG_MAX_CH];
    for (uint32_t c = 0; c < s->ch; c++) { e[c] = s->acc[c] / (float)s->hop; d[c] = s->dacc[c] / (float)s->hop; s->acc[c] = s->dacc[c] = 0.0f; }
    s->in_hop = 0u;
    if (s->settle > 0u) { s->settle--; return 0; }
    if (s->calib_left > 0u) {
        s->calib_n++; s->calib_left--;
        for (uint32_t c = 0; c < s->ch; c++) s->noise[c] += (e[c] - s->noise[c]) / (float)s->calib_n;
        return 0;
    }
    for (uint32_t c = 0; c < s->ch; c++) {
        if (!(s->noise[c] > 1e-20f)) s->noise[c] = 1e-20f;
        s->smooth[c] += 0.4f * (e[c] - s->smooth[c]);
        level[c] = 0.01f * (float)niyah_vad_sqrt_d((double)(s->smooth[c] / s->noise[c]));
    }
    niyah_vad_result_t r = niyah_vad_process_frame(&s->vad, level, s->ch);
    if (!r.active) s->need_rest = 0;
    /* Falls fast, rises slowly and never by more than 0.3 % per hop: a long grip or a bad start wears off by itself. */
    for (uint32_t c = 0; c < s->ch; c++) {
        if (e[c] < s->noise[c]) s->noise[c] += 0.05f * (e[c] - s->noise[c]);
        else { float up = 0.003f * (e[c] - s->noise[c]), cap = 0.003f * s->noise[c]; s->noise[c] += up < cap ? up : cap; }
    }

    if (r.active && !s->collecting && !s->need_rest) {        /* start: take the hops just before it too */
        for (uint32_t b = 0; b < SEMG_BINS; b++) for (uint32_t c = 0; c < SEMG_MAX_CH; c++) s->bin[b][c] = 0.0f;
        for (uint32_t c = 0; c < SEMG_MAX_CH; c++) s->slope[c] = 0.0f;
        s->win_n = 0u; s->collecting = 1;
        uint32_t have = s->ring_n < SEMG_PRE_HOPS ? s->ring_n : SEMG_PRE_HOPS;
        for (uint32_t k = 0; k < have; k++) { uint32_t i = (s->ring_n - have + k) % SEMG_PRE_HOPS; semg_win_add(s, s->ring[i], s->dring[i]); }
        s->onset = s->t - (uint64_t)s->hop * 3u;
    }
    uint32_t w = s->ring_n++ % SEMG_PRE_HOPS;
    for (uint32_t c = 0; c < s->ch; c++) { s->ring[w][c] = e[c]; s->dring[w][c] = d[c]; }
    if (!s->collecting) return 0;
    semg_win_add(s, e, d);
    if (s->win_n < SEMG_WIN_HOPS) return 0;

    s->collecting = 0; s->need_rest = 1;
    float mean = 0.0f;
    for (uint32_t c = 0; c < s->ch; c++) {
        float total = 0.0f;
        for (uint32_t b = 0; b < SEMG_BINS; b++) {
            total += s->bin[b][c];
            mean += s->feat[b * s->ch + c] = 0.5f * semg_ln(s->bin[b][c] / (float)SEMG_BIN_HOPS / s->noise[c] + 1.0f);
        }
        s->feat[SEMG_BINS * s->ch + c] = 0.5f * semg_ln((s->slope[c] + 1e-30f) / (total + 1e-30f));
    }
    mean *= 0.8f / (float)(SEMG_BINS * s->ch);                /* the pattern matters more than how hard the muscle works */
    for (uint32_t i = 0; i < SEMG_BINS * s->ch; i++) s->feat[i] -= mean;
    return 1;
}

/* ---- taught samples -> model -> decision ---- */
typedef struct {
    uint32_t n, n_feat, n_words;
    uint8_t  y[SEMG_MAX_SAMP];
    float    x[SEMG_MAX_SAMP][SEMG_MAX_FEAT];
} semg_set_t;

typedef struct {
    uint32_t n_feat, n_words;
    float mean[SEMG_MAX_WORDS][SEMG_MAX_FEAT];
    float chol[SEMG_MAX_FEAT][SEMG_MAX_FEAT];                 /* lower triangle of the shared covariance */
    float max_dist, min_margin;
    uint32_t loo_ok, loo_n;                                   /* leave-one-out check on the taught samples */
} semg_model_t;

typedef struct { int word; int best; float dist, margin; } semg_result_t; /* word = -1: not a taught gesture */

static inline int semg_fit_skip(semg_model_t *m, const semg_set_t *s, uint32_t skip) {
    uint32_t D = s->n_feat, W = s->n_words, cnt[SEMG_MAX_WORDS] = {0}, used = 0u;
    m->n_feat = D; m->n_words = W;
    for (uint32_t k = 0; k < W; k++) for (uint32_t j = 0; j < D; j++) m->mean[k][j] = 0.0f;
    for (uint32_t i = 0; i < s->n; i++) if (i != skip) { cnt[s->y[i]]++; used++; for (uint32_t j = 0; j < D; j++) m->mean[s->y[i]][j] += s->x[i][j]; }
    for (uint32_t k = 0; k < W; k++) { if (cnt[k] < 2u) return -1; for (uint32_t j = 0; j < D; j++) m->mean[k][j] /= (float)cnt[k]; }
    for (uint32_t a = 0; a < D; a++) for (uint32_t b = 0; b <= a; b++) {
        float v = 0.0f;
        for (uint32_t i = 0; i < s->n; i++) if (i != skip) v += (s->x[i][a] - m->mean[s->y[i]][a]) * (s->x[i][b] - m->mean[s->y[i]][b]);
        m->chol[a][b] = v / (float)(used - W);
    }
    float tr = 0.0f;                                          /* few samples, many features: pull towards a round shape */
    for (uint32_t a = 0; a < D; a++) tr += m->chol[a][a];
    tr /= (float)D;
    for (uint32_t a = 0; a < D; a++) for (uint32_t b = 0; b <= a; b++) m->chol[a][b] = 0.6f * m->chol[a][b] + (a == b ? 0.4f * tr + 1e-6f : 0.0f);
    for (uint32_t a = 0; a < D; a++) for (uint32_t b = 0; b <= a; b++) {
        float v = m->chol[a][b];
        for (uint32_t k = 0; k < b; k++) v -= m->chol[a][k] * m->chol[b][k];
        if (a == b) { if (!(v > 0.0f)) return -1; m->chol[a][a] = (float)niyah_vad_sqrt_d((double)v); }
        else m->chol[a][b] = v / m->chol[b][b];
    }
    return 0;
}

static inline float semg_dist(const semg_model_t *m, uint32_t k, const float *x) {
    float y[SEMG_MAX_FEAT], sum = 0.0f;
    for (uint32_t a = 0; a < m->n_feat; a++) {
        float v = x[a] - m->mean[k][a];
        for (uint32_t b = 0; b < a; b++) v -= m->chol[a][b] * y[b];
        y[a] = v / m->chol[a][a]; sum += y[a] * y[a];
    }
    return sum / (float)m->n_feat;
}

static inline semg_result_t semg_classify(const semg_model_t *m, const float *x) {
    semg_result_t r = { -1, -1, 1e30f, 0.0f };
    float second = 1e30f;
    for (uint32_t k = 0; k < m->n_words; k++) {
        float d = semg_dist(m, k, x);
        if (d < r.dist) { second = r.dist; r.dist = d; r.best = (int)k; } else if (d < second) second = d;
    }
    r.margin = second - r.dist;
    if (r.best >= 0 && r.dist <= m->max_dist && r.margin >= m->min_margin) r.word = r.best;
    return r;
}

/* Needs 2+ words with SEMG_MIN_REPS samples each. The acceptance limit comes from samples the model
 * has not seen (leave-one-out), not from the ones it was built on. 0 = ok. */
static inline int semg_fit(semg_model_t *m, const semg_set_t *s) {
    uint32_t cnt[SEMG_MAX_WORDS] = {0};
    if (s->n_words < 2u || s->n_words > SEMG_MAX_WORDS || s->n > SEMG_MAX_SAMP || s->n_feat < 1u || s->n_feat > SEMG_MAX_FEAT) return -1;
    for (uint32_t i = 0; i < s->n; i++) { if (s->y[i] >= s->n_words) return -1; cnt[s->y[i]]++; }
    for (uint32_t k = 0; k < s->n_words; k++) if (cnt[k] < SEMG_MIN_REPS) return -1;
    float own[SEMG_MAX_SAMP];
    uint32_t ok = 0u;
    m->max_dist = 1e30f; m->min_margin = 0.0f;
    for (uint32_t i = 0; i < s->n; i++) {
        if (semg_fit_skip(m, s, i) != 0) return -1;
        own[i] = semg_dist(m, s->y[i], s->x[i]);
        if (semg_classify(m, s->x[i]).best == (int)s->y[i]) ok++;
    }
    for (uint32_t i = 1; i < s->n; i++) { float v = own[i]; uint32_t j = i; while (j > 0u && own[j - 1u] > v) { own[j] = own[j - 1u]; j--; } own[j] = v; }
    if (semg_fit_skip(m, s, 0xFFFFFFFFu) != 0) return -1;
    m->max_dist = own[(s->n * 9u) / 10u] * 1.1f;
    m->min_margin = 0.15f;
    m->loo_ok = ok; m->loo_n = s->n;
    return 0;
}
#endif
