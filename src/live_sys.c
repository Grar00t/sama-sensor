/* src/live_sys.c - zero-dependency C11 live spectral classifier */
#define _POSIX_C_SOURCE 199309L
#include <math.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

static volatile sig_atomic_t g_stop = 0;
static void on_sig(int sig) { (void)sig; g_stop = 1; }

static double now_sec(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

/* Goertzel narrowband RMS for hum checks (50/60/100/120 Hz) */
static double goertzel_rms(const double *x, size_t n, double sr, double f0) {
    double k = floor(0.5 + ((double)n * f0) / sr);
    double w = (2.0 * M_PI * k) / (double)n;
    double coeff = 2.0 * cos(w);
    double s0 = 0.0, s1 = 0.0, s2 = 0.0;
    for (size_t i = 0; i < n; ++i) {
        s0 = x[i] + coeff * s1 - s2;
        s2 = s1;
        s1 = s0;
    }
    double power = s1 * s1 + s2 * s2 - coeff * s1 * s2;
    if (power < 0.0) power = 0.0;
    return sqrt(power) * (2.0 / (double)n) * 0.7071067811865476;
}

/* In-place radix-2 Cooley-Tukey FFT (power-of-two n) */
static void fft_radix2(double *re, double *im, size_t n) {
    for (size_t i = 1, j = 0; i < n; ++i) {
        size_t bit = n >> 1;
        for (; j & bit; bit >>= 1) j ^= bit;
        j ^= bit;
        if (i < j) {
            double tr = re[i]; re[i] = re[j]; re[j] = tr;
            double ti = im[i]; im[i] = im[j]; im[j] = ti;
        }
    }
    for (size_t len = 2; len <= n; len <<= 1) {
        double ang = -2.0 * M_PI / (double)len;
        double wlen_r = cos(ang), wlen_i = sin(ang);
        for (size_t i = 0; i < n; i += len) {
            double wr = 1.0, wi = 0.0;
            for (size_t j = 0; j < len / 2; ++j) {
                size_t u = i + j, v = i + j + len / 2;
                double vr = re[v] * wr - im[v] * wi;
                double vi = re[v] * wi + im[v] * wr;
                re[v] = re[u] - vr; im[v] = im[u] - vi;
                re[u] += vr; im[u] += vi;
                double nwr = wr * wlen_r - wi * wlen_i;
                wi = wr * wlen_i + wi * wlen_r;
                wr = nwr;
            }
        }
    }
}

static size_t next_pow2(size_t n) {
    size_t p = 1;
    while (p < n && p < (1u << 20)) p <<= 1;
    return p;
}

int main(int argc, char **argv) {
    const char *sr_str = (argc > 1) ? argv[1] : "48000";
    const char *log_path = (argc > 2) ? argv[2] : "live_events_c.tsv";
    double sr = atof(sr_str);
    if (sr <= 0.0) sr = 48000.0;

    signal(SIGINT, on_sig);
    signal(SIGTERM, on_sig);

    FILE *logf = fopen(log_path, "a");
    if (logf) {
        fseek(logf, 0, SEEK_END);
        if (ftell(logf) == 0) {
            fprintf(logf, "time_s\tlabel\trms\tcent\tpeak\tsfm\tcrest\thum50_share\n");
        }
    }

    const size_t cap = 65536u;
    int16_t *raw = malloc(cap * sizeof(int16_t));
    if (!raw) return 1;

    double t0 = now_sec(), prev = t0;
    while (!g_stop) {
        size_t n = fread(raw, sizeof(int16_t), cap, stdin);
        if (n < 64u) break;

        double now = now_sec();
        double dt_ms = (now - prev) * 1000.0;
        prev = now;

        double sum_sq = 0.0, peak_abs = 0.0;
        for (size_t i = 0; i < n; ++i) {
            double v = (double)raw[i] / 32768.0;
            sum_sq += v * v;
            double av = fabs(v);
            if (av > peak_abs) peak_abs = av;
        }
        double rms = sqrt(sum_sq / (double)n);
        double crest = peak_abs / (rms + 1e-9);

        double hum50 = goertzel_rms(NULL, 0, sr, 50.0); /* placeholder guard below */
        (void)hum50;

        size_t nfft = next_pow2(n);
        double *re = calloc(nfft, sizeof(double));
        double *im = calloc(nfft, sizeof(double));
        double *x = malloc(n * sizeof(double));
        if (!re || !im || !x) { free(re); free(im); free(x); break; }

        double spec_sum = 1e-9, wspec_sum = 0.0, log_sum = 0.0;
        double peak_mag = -1.0;
        size_t peak_bin = 0;
        size_t half = nfft / 2u;

        for (size_t i = 0; i < n; ++i) {
            x[i] = (double)raw[i] / 32768.0;
            double w = 0.5 * (1.0 - cos(2.0 * M_PI * (double)i / (double)(n - 1u)));
            re[i] = x[i] * w;
        }
        fft_radix2(re, im, nfft);

        for (size_t k = 0; k <= half; ++k) {
            double mag = hypot(re[k], im[k]);
            double freq = (double)k * sr / (double)nfft;
            spec_sum += mag;
            wspec_sum += freq * mag;
            log_sum += log(mag + 1e-9);
            if (mag > peak_mag) { peak_mag = mag; peak_bin = k; }
        }

        /* Compute 50 Hz Goertzel RMS on x[] */
        double k50 = floor(0.5 + ((double)n * 50.0) / sr);
        double w50 = (2.0 * M_PI * k50) / (double)n;
        double c50 = 2.0 * cos(w50);
        double s0 = 0.0, s1 = 0.0, s2 = 0.0;
        for (size_t i = 0; i < n; ++i) {
            s0 = x[i] + c50 * s1 - s2; s2 = s1; s1 = s0;
        }
        double p50 = fmax(0.0, s1 * s1 + s2 * s2 - c50 * s1 * s2);
        double hum50_rms = sqrt(p50) * (2.0 / (double)n) * 0.7071067811865476;
        double hum50_share = (hum50_rms * hum50_rms) / (rms * rms + 1e-24);

        double cent = wspec_sum / spec_sum;
        double peak_hz = (double)peak_bin * sr / (double)nfft;
        double geo = exp(log_sum / (double)(half + 1u));
        double arith = spec_sum / (double)(half + 1u);
        double sfm = geo / arith;

        const char *label = (rms < 0.015) ? "NOISE"
            : (hum50_share > 0.35) ? "HUM_50HZ"
            : (cent > 3800.0) ? "HIGH_BRIGHT" : "MID_MELODY";

        double el = now - t0;
        printf("Time: %.2fs [LIVE_SYS_C] %s rms=%.4f cent-1:%.2fk peak=%.2fk sfm=%.2f crest=%.1f hum50=%.2f dt=%.1fms\n",
               el, label, rms, cent / 1000.0, peak_hz / 1000.0, sfm, crest, hum50_share, dt_ms);
        fflush(stdout);

        if (logf) {
            fprintf(logf, "%.2f\t%s\t%.4f\t%.1f\t%.1f\t%.2f\t%.1f\t%.2f\n",
                    el, label, rms, cent, peak_hz, sfm, crest, hum50_share);
            fflush(logf);
        }
        free(re); free(im); free(x);
    }

    free(raw);
    if (logf) fclose(logf);
    return 0;
}
