#define _POSIX_C_SOURCE 199309L
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define FRAME 4096u
#define BANDS 16u
#define FMIN_HZ 50.0
#define PEAK_MIN_HZ 80.0

static const char TSV_HEADER[] =
    "run_id\ttime_s\tlabel\trms\tcent_hz\tpeak_hz\tsfm\tcrest\thum50_share\tdt_ms\tsr_hz\n";

static void fft_radix2(double *re, double *im, size_t n) {
    for (size_t i = 1u, j = 0u; i < n; ++i) {
        size_t bit = n >> 1u;
        for (; (j & bit) != 0u; bit >>= 1u) j ^= bit;
        j ^= bit;
        if (i < j) {
            double t = re[i]; re[i] = re[j]; re[j] = t;
            t = im[i]; im[i] = im[j]; im[j] = t;
        }
    }
    for (size_t len = 2u; len <= n; len <<= 1u) {
        double ang = -2.0 * M_PI / (double)len;
        double wr = cos(ang), wi = sin(ang);
        for (size_t i = 0u; i < n; i += len) {
            double cwr = 1.0, cwi = 0.0;
            for (size_t j = 0u; j < len / 2u; ++j) {
                size_t a = i + j, b = i + j + len / 2u;
                double vr = re[b] * cwr - im[b] * cwi;
                double vi = re[b] * cwi + im[b] * cwr;
                re[b] = re[a] - vr; im[b] = im[a] - vi;
                re[a] += vr;       im[a] += vi;
                double nwr = cwr * wr - cwi * wi;
                cwi = cwr * wi + cwi * wr;
                cwr = nwr;
            }
        }
    }
}

int main(int argc, char **argv) {
    long sr_long = (argc > 1) ? strtol(argv[1], NULL, 10) : 48000L;
    if (sr_long < 8000L || sr_long > 192000L) {
        fprintf(stderr, "usage: %s [sample_rate] [tsv_path] < s16le_mono_pcm\n", argv[0]);
        return 2;
    }
    double sr = (double)sr_long;
    double fmax = sr * 0.475;
    if (fmax > 12000.0) fmax = 12000.0;

    FILE *tsv = NULL;
    if (argc > 2) {
        tsv = fopen(argv[2], "a+");
        if (!tsv) { perror(argv[2]); return 1; }
        if (fseek(tsv, 0L, SEEK_END) != 0) { perror(argv[2]); fclose(tsv); return 1; }
        long tsv_size = ftell(tsv);
        if (tsv_size < 0L) { perror(argv[2]); fclose(tsv); return 1; }
        if (tsv_size == 0L) {
            fputs(TSV_HEADER, tsv);
        } else {
            char line[256];
            rewind(tsv);
            if (!fgets(line, sizeof(line), tsv) || strcmp(line, TSV_HEADER) != 0) {
                fprintf(stderr, "%s: refusing to append: header mismatch\n", argv[2]);
                fclose(tsv);
                return 1;
            }
            if (fseek(tsv, 0L, SEEK_END) != 0) { perror(argv[2]); fclose(tsv); return 1; }
        }
    }
    struct timespec run_ts;
    clock_gettime(CLOCK_REALTIME, &run_ts);
    long long run_id = (long long)run_ts.tv_sec * 1000000000LL + (long long)run_ts.tv_nsec;

    static int16_t raw[FRAME];
    static double re[FRAME], im[FRAME], mag[FRAME / 2u + 1u];
    const char *levels[] = {" ", "▁", "▂", "▃", "▄", "▅", "▆", "▇", "█"};
    double time_s = 0.0;

    for (;;) {
        size_t got = 0u;
        while (got < FRAME) {
            size_t n = fread(raw + got, sizeof(int16_t), FRAME - got, stdin);
            if (n == 0u) break;
            got += n;
        }
        if (got < 1024u) break;

        double sumsq = 0.0, peak_abs = 0.0;
        for (size_t i = 0u; i < FRAME; ++i) {
            double x = (i < got) ? (double)raw[i] / 32768.0 : 0.0;
            if (i < got) {
                sumsq += x * x;
                if (fabs(x) > peak_abs) peak_abs = fabs(x);
            }
            double win = 0.5 - 0.5 * cos(2.0 * M_PI * (double)i / (double)(FRAME - 1u));
            re[i] = x * win;
            im[i] = 0.0;
        }
        double rms = sqrt(sumsq / (double)got);
        double crest = (rms > 1e-12) ? peak_abs / rms : 0.0;

        fft_radix2(re, im, FRAME);
        double bin_hz = sr / (double)FRAME;
        size_t kmax = (size_t)(fmax / bin_hz);
        if (kmax > FRAME / 2u) kmax = FRAME / 2u;
        for (size_t k = 0u; k <= FRAME / 2u; ++k)
            mag[k] = sqrt(re[k] * re[k] + im[k] * im[k]);

        double mag_sum = 0.0, cent_num = 0.0, log_sum = 0.0;
        size_t sfm_count = 0u, peak_bin = 0u;
        double hum_power = 0.0, total_power = 0.0;
        for (size_t k = 1u; k <= kmax; ++k) {
            double f = (double)k * bin_hz;
            double p = mag[k] * mag[k];
            if (f >= 20.0) total_power += p;
            if (f >= 47.0 && f <= 53.0) hum_power += p;
            if (f < FMIN_HZ) continue;
            mag_sum += mag[k];
            cent_num += f * mag[k];
            log_sum += log(mag[k] + 1e-12);
            ++sfm_count;
            if (f >= PEAK_MIN_HZ && mag[k] > 0.0 && (peak_bin == 0u || mag[k] > mag[peak_bin])) peak_bin = k;
        }
        double cent = (mag_sum > 0.0) ? cent_num / mag_sum : 0.0;
        double sfm = 0.0;
        if (sfm_count > 0u && mag_sum > 0.0)
            sfm = exp(log_sum / (double)sfm_count) / (mag_sum / (double)sfm_count);
        double hum50 = (total_power > 0.0) ? hum_power / total_power : 0.0;
        double peak_hz = (double)peak_bin * bin_hz;

        const char *label = (rms < 0.008) ? "SILENCE"
                          : (cent < 1200.0) ? "LOW"
                          : (cent < 3800.0) ? "MID" : "BRIGHT";
        time_s += (double)got / sr;
        double dt_ms = (double)got * 1000.0 / sr;

        printf("Time: %.2fs [LIVE_SYS_C] %-7s rms=%.4f cent=%.2fk peak=%.3fk "
               "sfm=%.2f crest=%.1f hum50=%.3f dt=%.1fms bands=",
               time_s, label, rms, cent / 1000.0, peak_hz / 1000.0,
               sfm, crest, hum50, dt_ms);
        for (size_t b = 0u; b < BANDS; ++b) {
            double lo = FMIN_HZ * pow(fmax / FMIN_HZ, (double)b / (double)BANDS);
            double hi = FMIN_HZ * pow(fmax / FMIN_HZ, (double)(b + 1u) / (double)BANDS);
            size_t k_lo = (size_t)ceil(lo / bin_hz);
            size_t k_hi = (size_t)floor(hi / bin_hz);
            if (k_lo < 1u) k_lo = 1u;
            if (k_hi < k_lo) k_hi = k_lo;
            if (k_hi > kmax) k_hi = kmax;
            double p = 0.0;
            for (size_t k = k_lo; k <= k_hi; ++k) p += mag[k] * mag[k];
            double amp = 2.0 * sqrt(p) / (double)FRAME;
            double db = (amp > 1e-9) ? 20.0 * log10(amp) : -90.0;
            double t = (db + 70.0) / 50.0;
            if (t < 0.0) t = 0.0;
            if (t > 1.0) t = 1.0;
            int lvl = (int)lround(t * 8.0);
            int r = (t < 0.5) ? (int)lround(510.0 * t) : 255;
            int g = (t < 0.5) ? 255 : (int)lround(510.0 * (1.0 - t));
            printf("\033[38;2;%d;%d;40m%s\033[0m", r, g, levels[lvl]);
        }
        printf("\n");
        fflush(stdout);

        if (tsv) {
            fprintf(tsv, "%lld\t%.2f\t%s\t%.4f\t%.1f\t%.1f\t%.2f\t%.1f\t%.4f\t%.1f\t%ld\n",
                    run_id, time_s, label, rms, cent, peak_hz, sfm, crest, hum50, dt_ms, sr_long);
            fflush(tsv);
        }
        if (got < FRAME) break;
    }
    if (tsv) fclose(tsv);
    return 0;
}
