/* niyah_vad.h - Zero-dependency freestanding C11 VAD + Silence Gate.
 * Uses only <stddef.h> and <stdint.h> (no malloc, no libc I/O, no libm).
 * Combines asymmetric EMA noise-floor tracking, dual-threshold RMS hysteresis,
 * min_open_frames debouncing, hangover hold, and NaN/Inf/subnormal sanitization. */
#ifndef NIYAH_VAD_H
#define NIYAH_VAD_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    float init_noise_floor;   /* Initial RMS noise floor estimate */
    float min_noise_floor;    /* Lower clamp to prevent subnormals */
    float max_noise_floor;    /* Upper clamp against sustained noise */
    float floor_alpha_down;   /* Fast downward EMA rate in [0, 1] */
    float floor_alpha_up;     /* Slow upward EMA rate in [0, 1] while inactive */
    float open_snr_mult;      /* Open threshold multiplier over noise floor */
    float close_snr_mult;     /* Close threshold multiplier over noise floor */
    float min_open_rms;       /* Absolute minimum RMS to open gate */
    float min_close_rms;      /* Absolute minimum RMS to keep gate open */
    uint32_t min_open_frames; /* Consecutive frames >= open_thresh to open */
    uint32_t hangover_frames; /* Hangover frames after dropping < close_thresh */
} niyah_vad_cfg_t;

typedef struct {
    niyah_vad_cfg_t cfg;
    float noise_floor;
    uint32_t open_run;
    uint32_t hangover_left;
    int active;
    uint64_t frames_total;
    uint64_t frames_active;
    uint64_t nonfinite_samples;
} niyah_vad_t;

typedef struct {
    float rms;
    float noise_floor;
    float open_thresh;
    float close_thresh;
    uint32_t nonfinite_count;
    int active;      /* 0 = silence, 1 = active */
    int in_hangover; /* 1 when active solely due to hangover */
    int transition;  /* +1 silence->active, -1 active->silence, 0 steady */
} niyah_vad_result_t;

static inline int niyah_vad_is_finite_f(float x) {
    return (x == x) && ((x - x) == 0.0f);
}

static inline int niyah_vad_is_finite_d(double x) {
    return (x == x) && ((x - x) == 0.0);
}

static inline float niyah_vad_clamp_f(float v, float lo, float hi) {
    if (!(v >= lo)) return lo;
    if (v > hi) return hi;
    return v;
}

static inline double niyah_vad_sqrt_d(double x) {
    if (!(x > 0.0) || !niyah_vad_is_finite_d(x)) return 0.0;
    double m = x;
    if (m < 1e-24) return 0.0;
    double s = 1.0;
    while (m > 1.0) { m *= 0.25; s *= 2.0; }
    while (m < 0.25) { m *= 4.0; s *= 0.5; }
    double y = 0.5 + 0.5 * m;
    for (int i = 0; i < 6; ++i) {
        y = 0.5 * (y + m / y);
    }
    return s * y;
}

static inline niyah_vad_cfg_t niyah_vad_default_cfg(void) {
    niyah_vad_cfg_t c;
    c.init_noise_floor = 0.002f;
    c.min_noise_floor  = 0.0001f;
    c.max_noise_floor  = 0.050f;
    c.floor_alpha_down = 0.05f;
    c.floor_alpha_up   = 0.005f;
    c.open_snr_mult    = 3.5f;
    c.close_snr_mult   = 2.0f;
    c.min_open_rms     = 0.012f;
    c.min_close_rms    = 0.006f;
    c.min_open_frames  = 2u;
    c.hangover_frames  = 12u;
    return c;
}

static inline void niyah_vad_init(niyah_vad_t *v, const niyah_vad_cfg_t *cfg) {
    if (!v) return;
    niyah_vad_cfg_t c = cfg ? *cfg : niyah_vad_default_cfg();

    c.min_noise_floor = niyah_vad_clamp_f(c.min_noise_floor, 1e-6f, 0.5f);
    if (!(c.max_noise_floor >= c.min_noise_floor)) c.max_noise_floor = c.min_noise_floor;
    c.init_noise_floor = niyah_vad_clamp_f(c.init_noise_floor, c.min_noise_floor, c.max_noise_floor);
    c.floor_alpha_down = niyah_vad_clamp_f(c.floor_alpha_down, 0.0f, 1.0f);
    c.floor_alpha_up   = niyah_vad_clamp_f(c.floor_alpha_up, 0.0f, 1.0f);
    c.open_snr_mult    = niyah_vad_clamp_f(c.open_snr_mult, 1.0f, 100.0f);
    c.close_snr_mult   = niyah_vad_clamp_f(c.close_snr_mult, 0.0f, c.open_snr_mult);
    if (!niyah_vad_is_finite_f(c.min_open_rms) || c.min_open_rms < 0.0f) c.min_open_rms = 0.0f;
    if (!niyah_vad_is_finite_f(c.min_close_rms) || c.min_close_rms < 0.0f) c.min_close_rms = 0.0f;
    if (c.min_close_rms > c.min_open_rms) c.min_close_rms = c.min_open_rms * 0.6f;
    if (c.min_open_frames == 0u) c.min_open_frames = 1u;

    v->cfg = c;
    v->noise_floor = c.init_noise_floor;
    v->open_run = 0u;
    v->hangover_left = 0u;
    v->active = 0;
    v->frames_total = 0u;
    v->frames_active = 0u;
    v->nonfinite_samples = 0u;
}

static inline void niyah_vad_reset(niyah_vad_t *v) {
    if (!v) return;
    niyah_vad_cfg_t c = v->cfg;
    niyah_vad_init(v, &c);
}

static inline niyah_vad_result_t niyah_vad_process_frame(niyah_vad_t *v, const float *x, size_t n) {
    niyah_vad_result_t r;
    r.rms = 0.0f;
    r.noise_floor = 0.0f;
    r.open_thresh = 0.0f;
    r.close_thresh = 0.0f;
    r.nonfinite_count = 0u;
    r.active = 0;
    r.in_hangover = 0;
    r.transition = 0;
    if (!v) return r;

    double sum_sq = 0.0;
    uint32_t nf = 0u;
    if (x && n > 0u) {
        for (size_t i = 0; i < n; ++i) {
            float s = x[i];
            if (!niyah_vad_is_finite_f(s)) {
                nf++;
                continue;
            }
            if (s > -1e-20f && s < 1e-20f) s = 0.0f; /* flush subnormals */
            double ds = (double)s;
            sum_sq += ds * ds;
        }
    }

    float rms = (n > 0u) ? (float)niyah_vad_sqrt_d(sum_sq / (double)n) : 0.0f;

    float open_th = v->noise_floor * v->cfg.open_snr_mult;
    if (open_th < v->cfg.min_open_rms) open_th = v->cfg.min_open_rms;
    float close_th = v->noise_floor * v->cfg.close_snr_mult;
    if (close_th < v->cfg.min_close_rms) close_th = v->cfg.min_close_rms;
    if (close_th > open_th) close_th = open_th * 0.6f;

    int prev_active = v->active;
    int in_hangover = 0;

    if (!v->active) {
        if (rms >= open_th) {
            v->open_run++;
            if (v->open_run >= v->cfg.min_open_frames) {
                v->active = 1;
                v->open_run = 0u;
                v->hangover_left = v->cfg.hangover_frames;
            }
        } else {
            v->open_run = 0u;
        }
    } else {
        if (rms >= close_th) {
            v->hangover_left = v->cfg.hangover_frames;
        } else if (v->hangover_left > 0u) {
            v->hangover_left--;
            in_hangover = 1;
        } else {
            v->active = 0;
            v->open_run = 0u;
        }
    }

    /* Update floor after evaluating frame against current thresholds */
    if (rms < v->noise_floor) {
        v->noise_floor += v->cfg.floor_alpha_down * (rms - v->noise_floor);
    } else if (!v->active && rms < open_th) {
        v->noise_floor += v->cfg.floor_alpha_up * (rms - v->noise_floor);
    }
    v->noise_floor = niyah_vad_clamp_f(v->noise_floor,
                                       v->cfg.min_noise_floor,
                                       v->cfg.max_noise_floor);

    v->frames_total++;
    if (v->active) v->frames_active++;
    v->nonfinite_samples += (uint64_t)nf;

    r.rms = rms;
    r.noise_floor = v->noise_floor;
    r.open_thresh = open_th;
    r.close_thresh = close_th;
    r.nonfinite_count = nf;
    r.active = v->active;
    r.in_hangover = in_hangover;
    r.transition = v->active - prev_active;
    return r;
}

#ifdef __cplusplus
}
#endif

#endif
