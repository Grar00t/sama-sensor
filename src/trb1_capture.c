#define _POSIX_C_SOURCE 200809L

#include "niyah_vad.h"
#include "tarab_udp.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <inttypes.h>
#include <limits.h>
#include <math.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define SAMPLE_RATE_HZ       16000u
#define DEFAULT_STREAM_ID    0x4E594831u /* "NYH1" */
#define DEFAULT_BIND_IP      "127.0.0.1"
#define DEFAULT_BIND_PORT    8765u
#define DEFAULT_OUT_DIR      "captures"
#define DEFAULT_GAP_MS       200u
#define DEFAULT_FLUSH_MS     450u
#define DEFAULT_MIN_MS       250u
#define DEFAULT_MAX_MS       15000u
#define PREROLL_SAMPLES      4800u /* 300 ms at 16 kHz */
#define UDP_BUF_CAP          65535u
#define QUEUE_CAP            32u
#define MAX_PKT_SAMPLES      16384u

typedef struct {
    const char *bind_ip;
    uint16_t    bind_port;
    uint32_t    stream_id;
    const char *out_dir;
    uint64_t    gap_samples;
    uint64_t    flush_ms;
    uint64_t    min_samples;
    uint64_t    max_samples;
    float       vad_open_rms;
    bool        dry_run;
} capture_cfg_t;

typedef struct {
    uint64_t utt_id;
    uint64_t start_pos;
    uint64_t last_end_pos;
    uint64_t gap_before_samples;
    uint64_t last_rx_ms;
    uint32_t seq_start;
    uint32_t seq_end;
    uint32_t pkts;
    double   sum_sq;      /* speech frames only, pre-roll excluded */
    float    peak;        /* speech frames only */
    float   *pcm;         /* owned; transferred to queue on flush */
    size_t   pcm_len;
    size_t   pcm_cap;
    size_t   preroll_samples;
    bool     active;
} segment_t;

typedef struct {
    pthread_mutex_t mu;
    pthread_cond_t  cv;
    segment_t       items[QUEUE_CAP];
    size_t          head;
    size_t          tail;
    size_t          count;
    bool            stop;
    uint64_t        enqueued;
    uint64_t        dropped;
    uint64_t        write_ok;
    uint64_t        write_err;
    uint64_t        dry_ok;
} seg_queue_t;

typedef struct {
    const capture_cfg_t *cfg;
    seg_queue_t         *q;
} worker_ctx_t;

typedef struct {
    float    buf[PREROLL_SAMPLES];
    size_t   head;
    size_t   len;
    uint64_t end_pos;
} preroll_t;

static volatile sig_atomic_t g_stop = 0;

static void on_sig(int sig) {
    (void)sig;
    g_stop = 1;
}

static uint64_t now_ms(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0u;
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)(ts.tv_nsec / 1000000L);
}

static bool parse_u32_range(const char *s, uint32_t lo, uint32_t hi, uint32_t *out) {
    if (!s || s[0] == '\0' || s[0] == '-' || isspace((unsigned char)s[0])) return false;
    errno = 0;
    char *end = NULL;
    unsigned long v = strtoul(s, &end, 0);
    if (errno != 0 || end == s || *end != '\0' || v < (unsigned long)lo || v > (unsigned long)hi) {
        return false;
    }
    *out = (uint32_t)v;
    return true;
}

static bool json_escape(const char *src, char *dst, size_t cap) {
    size_t j = 0u;
    for (const unsigned char *p = (const unsigned char *)src; *p != '\0'; ++p) {
        unsigned char c = *p;
        const char *esc = NULL;
        switch (c) {
            case '"':  esc = "\\\""; break;
            case '\\': esc = "\\\\"; break;
            case '\b': esc = "\\b";  break;
            case '\f': esc = "\\f";  break;
            case '\n': esc = "\\n";  break;
            case '\r': esc = "\\r";  break;
            case '\t': esc = "\\t";  break;
            default:   break;
        }
        if (esc) {
            if (j + 2u >= cap) return false;
            dst[j++] = esc[0];
            dst[j++] = esc[1];
        } else if (c < 0x20u) {
            if (j + 6u >= cap) return false;
            int n = snprintf(dst + j, cap - j, "\\u%04x", (unsigned int)c);
            if (n != 6) return false;
            j += 6u;
        } else {
            if (j + 1u >= cap) return false;
            dst[j++] = (char)c;
        }
    }
    dst[j] = '\0';
    return true;
}

static bool seg_reserve(segment_t *seg, size_t extra) {
    size_t need = seg->pcm_len + extra;
    if (need <= seg->pcm_cap) return true;
    size_t cap = seg->pcm_cap ? seg->pcm_cap : 8192u;
    while (cap < need) {
        if (cap > SIZE_MAX / 2u) return false;
        cap *= 2u;
    }
    float *p = (float *)realloc(seg->pcm, cap * sizeof(float));
    if (!p) return false;
    seg->pcm = p;
    seg->pcm_cap = cap;
    return true;
}

static bool seg_append(segment_t *seg, const float *x, size_t n) {
    if (!seg_reserve(seg, n)) return false;
    memcpy(seg->pcm + seg->pcm_len, x, n * sizeof(float));
    seg->pcm_len += n;
    return true;
}

static bool seg_append_silence(segment_t *seg, size_t n) {
    if (!seg_reserve(seg, n)) return false;
    memset(seg->pcm + seg->pcm_len, 0, n * sizeof(float));
    seg->pcm_len += n;
    return true;
}

static void seg_discard(segment_t *seg) {
    free(seg->pcm);
    memset(seg, 0, sizeof(*seg));
}

static void seg_add_stats(segment_t *seg, const float *x, size_t n) {
    for (size_t i = 0u; i < n; ++i) {
        double d = (double)x[i];
        seg->sum_sq += d * d;
        float a = x[i] < 0.0f ? -x[i] : x[i];
        if (a > seg->peak) seg->peak = a;
    }
}

static void preroll_clear(preroll_t *pr) {
    pr->head = 0u;
    pr->len = 0u;
    pr->end_pos = 0u;
}

static void preroll_push(preroll_t *pr, const float *x, size_t n, uint64_t pos) {
    if (pr->len > 0u && pos != pr->end_pos) preroll_clear(pr);
    for (size_t i = 0u; i < n; ++i) {
        if (pr->len < PREROLL_SAMPLES) {
            pr->buf[(pr->head + pr->len) % PREROLL_SAMPLES] = x[i];
            pr->len++;
        } else {
            pr->buf[pr->head] = x[i];
            pr->head = (pr->head + 1u) % PREROLL_SAMPLES;
        }
    }
    pr->end_pos = pos + (uint64_t)n;
}

static bool preroll_copy_to_seg(preroll_t *pr, segment_t *seg) {
    if (pr->len == 0u) return true;
    size_t first = PREROLL_SAMPLES - pr->head;
    if (first > pr->len) first = pr->len;
    if (!seg_append(seg, pr->buf + pr->head, first)) return false;
    if (pr->len > first) {
        if (!seg_append(seg, pr->buf, pr->len - first)) return false;
    }
    return true;
}

static int build_segment_json(const segment_t *seg, const char *wav_name,
                              char *out, size_t cap) {
    size_t speech = seg->pcm_len - seg->preroll_samples;
    double rms = (speech > 0u) ? sqrt(seg->sum_sq / (double)speech) : 0.0;
    if (!isfinite(rms)) rms = 0.0;
    double rms_db = (rms > 1e-12) ? (20.0 * log10(rms)) : -120.0;
    if (!isfinite(rms_db)) rms_db = -120.0;

    char esc_wav[256];
    if (!json_escape(wav_name, esc_wav, sizeof(esc_wav))) return -1;

    int n = snprintf(
        out, cap,
        "{\"schema\":\"tarab.capture.segment.v1\","
        "\"utterance_id\":\"utt-%05" PRIu64 "\","
        "\"wav\":\"%s\","
        "\"sample_rate\":%u,"
        "\"start_sample\":%" PRIu64 ","
        "\"end_sample\":%" PRIu64 ","
        "\"preroll_samples\":%zu,"
        "\"speech_samples\":%zu,"
        "\"duration_ms\":%.1f,"
        "\"speech_ms\":%.1f,"
        "\"gap_before_ms\":%.1f,"
        "\"rms_db\":%.2f,"
        "\"peak\":%.4f,"
        "\"packets\":%" PRIu32 ","
        "\"seq_start\":%" PRIu32 ","
        "\"seq_end\":%" PRIu32 "}",
        seg->utt_id, esc_wav, SAMPLE_RATE_HZ,
        seg->start_pos, seg->last_end_pos,
        seg->preroll_samples, speech,
        ((double)seg->pcm_len * 1000.0) / (double)SAMPLE_RATE_HZ,
        ((double)speech * 1000.0) / (double)SAMPLE_RATE_HZ,
        ((double)seg->gap_before_samples * 1000.0) / (double)SAMPLE_RATE_HZ,
        rms_db, (double)seg->peak, seg->pkts, seg->seq_start, seg->seq_end);
    if (n < 0 || (size_t)n >= cap) return -1;
    return n;
}

static bool write_wav_s16(const char *path, const float *pcm, size_t n) {
    if (n > (SIZE_MAX - 44u) / 2u) return false;
    uint32_t data_bytes = (uint32_t)(n * 2u);
    uint8_t hdr[44];
    memcpy(hdr + 0, "RIFF", 4);
    tudp_put32(hdr + 4, 36u + data_bytes);
    memcpy(hdr + 8, "WAVE", 4);
    memcpy(hdr + 12, "fmt ", 4);
    tudp_put32(hdr + 16, 16u);
    hdr[20] = 1u; hdr[21] = 0u;                 /* PCM */
    hdr[22] = 1u; hdr[23] = 0u;                 /* mono */
    tudp_put32(hdr + 24, SAMPLE_RATE_HZ);
    tudp_put32(hdr + 28, SAMPLE_RATE_HZ * 2u);  /* byte rate */
    hdr[32] = 2u; hdr[33] = 0u;                 /* block align */
    hdr[34] = 16u; hdr[35] = 0u;                /* bits */
    memcpy(hdr + 36, "data", 4);
    tudp_put32(hdr + 40, data_bytes);

    FILE *f = fopen(path, "wb");
    if (!f) return false;
    bool ok = fwrite(hdr, 1u, sizeof(hdr), f) == sizeof(hdr);
    int16_t chunk[4096];
    size_t off = 0u;
    while (ok && off < n) {
        size_t m = n - off;
        if (m > 4096u) m = 4096u;
        for (size_t i = 0u; i < m; ++i) {
            float s = pcm[off + i];
            if (!isfinite(s)) s = 0.0f;
            if (s > 1.0f) s = 1.0f;
            if (s < -1.0f) s = -1.0f;
            chunk[i] = (int16_t)lrintf(s * 32767.0f);
        }
        ok = fwrite(chunk, sizeof(int16_t), m, f) == m;
        off += m;
    }
    if (fclose(f) != 0) ok = false;
    return ok;
}

static void queue_push(seg_queue_t *q, const segment_t *seg) {
    pthread_mutex_lock(&q->mu);
    if (q->count == QUEUE_CAP) {
        free(q->items[q->tail].pcm);
        q->items[q->tail].pcm = NULL;
        q->tail = (q->tail + 1u) % QUEUE_CAP;
        q->count--;
        q->dropped++;
    }
    q->items[q->head] = *seg;
    q->head = (q->head + 1u) % QUEUE_CAP;
    q->count++;
    q->enqueued++;
    pthread_cond_signal(&q->cv);
    pthread_mutex_unlock(&q->mu);
}

static bool queue_pop(seg_queue_t *q, segment_t *out) {
    pthread_mutex_lock(&q->mu);
    while (q->count == 0u && !q->stop) {
        pthread_cond_wait(&q->cv, &q->mu);
    }
    if (q->count == 0u) {           /* stop set and queue drained */
        pthread_mutex_unlock(&q->mu);
        return false;
    }
    *out = q->items[q->tail];
    q->items[q->tail].pcm = NULL;
    q->tail = (q->tail + 1u) % QUEUE_CAP;
    q->count--;
    pthread_mutex_unlock(&q->mu);
    return true;
}

static void *worker_main(void *arg) {
    worker_ctx_t *ctx = (worker_ctx_t *)arg;
    segment_t seg;

    while (queue_pop(ctx->q, &seg)) {
        char wav_name[64];
        snprintf(wav_name, sizeof(wav_name), "utt-%05" PRIu64 ".wav", seg.utt_id);
        char line[2048];
        int ln = build_segment_json(&seg, wav_name, line, sizeof(line));

        bool ok = false;
        if (ln < 0) {
            fprintf(stderr, "[CAPTURE_ERR] utt-%05" PRIu64 " json build failed\n", seg.utt_id);
        } else if (ctx->cfg->dry_run) {
            printf("[CAPTURE_DRY] %s\n", line);
            fflush(stdout);
            ok = true;
        } else {
            char wav_path[1024];
            char jsonl_path[1024];
            int wn = snprintf(wav_path, sizeof(wav_path), "%s/%s", ctx->cfg->out_dir, wav_name);
            int jn = snprintf(jsonl_path, sizeof(jsonl_path), "%s/segments.jsonl", ctx->cfg->out_dir);
            if (wn < 0 || (size_t)wn >= sizeof(wav_path) ||
                jn < 0 || (size_t)jn >= sizeof(jsonl_path)) {
                fprintf(stderr, "[CAPTURE_ERR] utt-%05" PRIu64 " path too long\n", seg.utt_id);
            } else if (!write_wav_s16(wav_path, seg.pcm, seg.pcm_len)) {
                fprintf(stderr, "[CAPTURE_ERR] utt-%05" PRIu64 " wav write failed: %s\n",
                        seg.utt_id, strerror(errno));
            } else {
                FILE *jf = fopen(jsonl_path, "a");
                if (!jf || fprintf(jf, "%s\n", line) < 0 || fclose(jf) != 0) {
                    fprintf(stderr, "[CAPTURE_ERR] utt-%05" PRIu64 " jsonl append failed: %s\n",
                            seg.utt_id, strerror(errno));
                } else {
                    printf("[CAPTURE] %s\n", line);
                    fflush(stdout);
                    ok = true;
                }
            }
        }

        pthread_mutex_lock(&ctx->q->mu);
        if (ok && ctx->cfg->dry_run) ctx->q->dry_ok++;
        else if (ok) ctx->q->write_ok++;
        else ctx->q->write_err++;
        pthread_mutex_unlock(&ctx->q->mu);

        free(seg.pcm);
    }
    return NULL;
}

static void seg_begin_empty(segment_t *seg, uint64_t start_pos, uint32_t seq,
                            uint64_t gap_before, uint64_t t_now) {
    memset(seg, 0, sizeof(*seg));
    seg->active = true;
    seg->start_pos = start_pos;
    seg->last_end_pos = start_pos;
    seg->gap_before_samples = gap_before;
    seg->last_rx_ms = t_now;
    seg->seq_start = seq;
    seg->seq_end = seq;
}

static void seg_flush(segment_t *seg, const capture_cfg_t *cfg, seg_queue_t *q,
                      uint64_t *next_utt_id, uint64_t *segs_emitted, uint64_t *segs_short,
                      uint64_t *prev_end_pos, bool *prev_valid) {
    if (!seg->active) return;
    *prev_end_pos = seg->last_end_pos;
    *prev_valid = true;
    size_t speech = seg->pcm_len - seg->preroll_samples;
    if (speech < cfg->min_samples) {
        (*segs_short)++;
        seg_discard(seg);
    } else {
        seg->utt_id = (*next_utt_id)++;
        (*segs_emitted)++;
        queue_push(q, seg);         /* pcm ownership moves to queue */
        memset(seg, 0, sizeof(*seg));
    }
}


static bool mkdir_p(const char *path) {
    char tmp[1024];
    size_t len = strlen(path);
    if (len == 0u || len >= sizeof(tmp)) return false;
    memcpy(tmp, path, len + 1u);
    for (size_t i = 1u; i < len; ++i) {
        if (tmp[i] == '/') {
            tmp[i] = '\0';
            if (mkdir(tmp, 0755) != 0 && errno != EEXIST) return false;
            tmp[i] = '/';
        }
    }
    return mkdir(tmp, 0755) == 0 || errno == EEXIST;
}

static void usage(const char *prog) {
    fprintf(stderr,
            "Usage: %s [options]\n"
            "  --bind IP        UDP bind IPv4 (default: %s)\n"
            "  --port N         UDP bind port (default: %u)\n"
            "  --stream-id ID   Expected TRB1 stream_id hex/dec (default: 0x%08X)\n"
            "  --out-dir DIR    Capture output directory (default: %s)\n"
            "  --gap-ms N       Packet gap that splits segments (default: %u)\n"
            "  --flush-ms N     Idle flush timeout in ms (default: %u)\n"
            "  --min-ms N       Drop speech shorter than ms, pre-roll excluded (default: %u)\n"
            "  --max-ms N       Force flush continuous segment ms (default: %u)\n"
            "  --vad-open F     VAD open RMS threshold (default: 0.012)\n"
            "  --dry-run        Print segment JSON instead of writing WAV/JSONL\n",
            prog, DEFAULT_BIND_IP, DEFAULT_BIND_PORT, DEFAULT_STREAM_ID,
            DEFAULT_OUT_DIR, DEFAULT_GAP_MS, DEFAULT_FLUSH_MS,
            DEFAULT_MIN_MS, DEFAULT_MAX_MS);
}

int main(int argc, char **argv) {
    uint32_t port = DEFAULT_BIND_PORT;
    uint32_t gap_ms = DEFAULT_GAP_MS;
    uint32_t flush_ms = DEFAULT_FLUSH_MS;
    uint32_t min_ms = DEFAULT_MIN_MS;
    uint32_t max_ms = DEFAULT_MAX_MS;

    capture_cfg_t cfg = {
        .bind_ip = DEFAULT_BIND_IP,
        .bind_port = (uint16_t)DEFAULT_BIND_PORT,
        .stream_id = DEFAULT_STREAM_ID,
        .out_dir = DEFAULT_OUT_DIR,
        .vad_open_rms = 0.012f,
        .dry_run = false
    };

    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--help") == 0) {
            usage(argv[0]);
            return 0;
        } else if (strcmp(argv[i], "--bind") == 0 && i + 1 < argc) {
            cfg.bind_ip = argv[++i];
        } else if (strcmp(argv[i], "--port") == 0 && i + 1 < argc) {
            if (!parse_u32_range(argv[++i], 1u, 65535u, &port)) {
                fprintf(stderr, "invalid --port\n"); return 2;
            }
        } else if (strcmp(argv[i], "--stream-id") == 0 && i + 1 < argc) {
            if (!parse_u32_range(argv[++i], 0u, UINT32_MAX, &cfg.stream_id)) {
                fprintf(stderr, "invalid --stream-id\n"); return 2;
            }
        } else if (strcmp(argv[i], "--out-dir") == 0 && i + 1 < argc) {
            cfg.out_dir = argv[++i];
        } else if (strcmp(argv[i], "--gap-ms") == 0 && i + 1 < argc) {
            if (!parse_u32_range(argv[++i], 1u, 60000u, &gap_ms)) {
                fprintf(stderr, "invalid --gap-ms\n"); return 2;
            }
        } else if (strcmp(argv[i], "--flush-ms") == 0 && i + 1 < argc) {
            if (!parse_u32_range(argv[++i], 16u, 60000u, &flush_ms)) {
                fprintf(stderr, "invalid --flush-ms\n"); return 2;
            }
        } else if (strcmp(argv[i], "--min-ms") == 0 && i + 1 < argc) {
            if (!parse_u32_range(argv[++i], 1u, 60000u, &min_ms)) {
                fprintf(stderr, "invalid --min-ms\n"); return 2;
            }
        } else if (strcmp(argv[i], "--max-ms") == 0 && i + 1 < argc) {
            if (!parse_u32_range(argv[++i], 100u, 600000u, &max_ms)) {
                fprintf(stderr, "invalid --max-ms\n"); return 2;
            }
        } else if (strcmp(argv[i], "--vad-open") == 0 && i + 1 < argc) {
            char *end = NULL;
            float v = strtof(argv[++i], &end);
            if (!end || *end != '\0' || !(v > 0.0f) || v >= 1.0f) {
                fprintf(stderr, "invalid --vad-open\n"); return 2;
            }
            cfg.vad_open_rms = v;
        } else if (strcmp(argv[i], "--dry-run") == 0) {
            cfg.dry_run = true;
        } else {
            fprintf(stderr, "unknown or incomplete argument: %s\n", argv[i]);
            return 2;
        }
    }

    if (min_ms > max_ms) {
        fprintf(stderr, "--min-ms cannot exceed --max-ms\n");
        return 2;
    }

    cfg.bind_port = (uint16_t)port;
    cfg.gap_samples = ((uint64_t)gap_ms * SAMPLE_RATE_HZ) / 1000u;
    cfg.flush_ms = (uint64_t)flush_ms;
    cfg.min_samples = ((uint64_t)min_ms * SAMPLE_RATE_HZ) / 1000u;
    cfg.max_samples = ((uint64_t)max_ms * SAMPLE_RATE_HZ) / 1000u;

    struct sockaddr_in bind_addr;
    memset(&bind_addr, 0, sizeof(bind_addr));
    bind_addr.sin_family = AF_INET;
    bind_addr.sin_port = htons(cfg.bind_port);
    if (inet_pton(AF_INET, cfg.bind_ip, &bind_addr.sin_addr) != 1) {
        fprintf(stderr, "invalid --bind IPv4 address: %s\n", cfg.bind_ip);
        return 2;
    }

    if (!cfg.dry_run && !mkdir_p(cfg.out_dir)) {
        perror("mkdir out-dir");
        return 1;
    }

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_sig;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);

    struct sigaction sa_ign;
    memset(&sa_ign, 0, sizeof(sa_ign));
    sa_ign.sa_handler = SIG_IGN;
    sigemptyset(&sa_ign.sa_mask);
    sigaction(SIGPIPE, &sa_ign, NULL);

    int udp_fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (udp_fd < 0) {
        perror("udp socket");
        return 1;
    }
    if (bind(udp_fd, (struct sockaddr *)&bind_addr, sizeof(bind_addr)) < 0) {
        perror("udp bind");
        close(udp_fd);
        return 1;
    }

    seg_queue_t q;
    memset(&q, 0, sizeof(q));
    if (pthread_mutex_init(&q.mu, NULL) != 0) {
        close(udp_fd);
        return 1;
    }
    if (pthread_cond_init(&q.cv, NULL) != 0) {
        pthread_mutex_destroy(&q.mu);
        close(udp_fd);
        return 1;
    }

    worker_ctx_t wctx = { .cfg = &cfg, .q = &q };
    pthread_t worker;
    if (pthread_create(&worker, NULL, worker_main, &wctx) != 0) {
        perror("pthread_create");
        pthread_cond_destroy(&q.cv);
        pthread_mutex_destroy(&q.mu);
        close(udp_fd);
        return 1;
    }

    niyah_vad_t vad;
    niyah_vad_cfg_t vcfg = niyah_vad_default_cfg();
    vcfg.min_open_rms = cfg.vad_open_rms;
    vcfg.min_close_rms = cfg.vad_open_rms * 0.5f;
    niyah_vad_init(&vad, &vcfg);

    tudp_rx_t rx;
    tudp_rx_init(&rx);
    segment_t seg;
    memset(&seg, 0, sizeof(seg));
    preroll_t pre;
    memset(&pre, 0, sizeof(pre));
    uint8_t pkt[UDP_BUF_CAP];
    static float frame[MAX_PKT_SAMPLES];
    uint64_t next_utt_id = 1u;
    uint64_t segs_emitted = 0u;
    uint64_t segs_short = 0u;
    uint64_t bad_align = 0u;
    uint64_t oom = 0u;
    uint64_t prev_end_pos = 0u;
    bool prev_valid = false;
    uint64_t last_end_seen = 0u;
    bool have_last = false;

    fprintf(stderr,
            "[TRB1_CAPTURE] listen=%s:%u stream=0x%08" PRIX32
            " out=%s gap=%ums flush=%ums min=%ums max=%ums vad_open=%.4f dry=%d\n",
            cfg.bind_ip, (unsigned)cfg.bind_port, cfg.stream_id,
            cfg.out_dir, gap_ms, flush_ms, min_ms, max_ms,
            (double)cfg.vad_open_rms, cfg.dry_run ? 1 : 0);

    while (!g_stop) {
        uint64_t t_check = now_ms();
        if (seg.active && t_check >= seg.last_rx_ms && (t_check - seg.last_rx_ms) >= cfg.flush_ms) {
            seg_flush(&seg, &cfg, &q, &next_utt_id, &segs_emitted, &segs_short,
                      &prev_end_pos, &prev_valid);
            niyah_vad_reset(&vad);
            preroll_clear(&pre);
        }

        struct pollfd pfd;
        pfd.fd = udp_fd;
        pfd.events = POLLIN;
        pfd.revents = 0;

        int prc = poll(&pfd, 1, 100);
        if (prc < 0) {
            if (errno == EINTR) continue;
            perror("poll");
            break;
        }
        if (prc == 0 || (pfd.revents & POLLIN) == 0) continue;

        ssize_t r = recvfrom(udp_fd, pkt, sizeof(pkt), 0, NULL, NULL);
        if (r < 0) {
            if (errno == EINTR) continue;
            perror("recvfrom");
            break;
        }

        /* Keep a valid foreign packet from claiming rx.stream_id first. */
        if (!rx.started) {
            if ((size_t)r < TUDP_HDR || tudp_get32(pkt) != TUDP_MAGIC) {
                rx.n_bad++;
                continue;
            }
            uint32_t plen_hdr = tudp_get32(pkt + 12u);
            if (plen_hdr > (size_t)r - TUDP_HDR ||
                tudp_crc32(pkt, 24u, pkt + TUDP_HDR, plen_hdr) != tudp_get32(pkt + 24u)) {
                rx.n_bad++;
                continue;
            }
            if (tudp_get32(pkt + 4u) != cfg.stream_id) {
                rx.n_foreign++;
                continue;
            }
        }

        const uint8_t *payload = NULL;
        size_t plen = 0u;
        uint64_t fill_samples = 0u;
        tudp_verdict_t v = tudp_rx_feed(&rx, pkt, (size_t)r, &payload, &plen, &fill_samples);
        if (v != TUDP_OK) continue;

        if (plen == 0u) continue;
        if ((plen & 3u) != 0u || plen / 4u > MAX_PKT_SAMPLES) {
            bad_align++;
            continue;
        }

        uint32_t seq = tudp_get32(pkt + 8u);
        uint64_t pos = (uint64_t)tudp_get32(pkt + 16u) |
                       ((uint64_t)tudp_get32(pkt + 20u) << 32u);
        size_t n_smp = plen / 4u;
        if (UINT64_MAX - pos < (uint64_t)n_smp) continue;

        for (size_t i = 0u; i < n_smp; ++i) {
            float s = 0.0f;
            memcpy(&s, payload + i * 4u, 4u);
            frame[i] = isfinite(s) ? s : 0.0f;
        }

        uint64_t t_now = now_ms();

        if (have_last && pos < last_end_seen) {   /* sender restarted */
            seg_flush(&seg, &cfg, &q, &next_utt_id, &segs_emitted, &segs_short,
                      &prev_end_pos, &prev_valid);
            preroll_clear(&pre);
            niyah_vad_reset(&vad);
            prev_valid = false;
        }

        if (fill_samples > 0u) {                  /* lost packets */
            if (seg.active) {
                if (fill_samples >= cfg.gap_samples) {
                    seg_flush(&seg, &cfg, &q, &next_utt_id, &segs_emitted, &segs_short,
                              &prev_end_pos, &prev_valid);
                } else if (seg_append_silence(&seg, (size_t)fill_samples)) {
                    seg.last_end_pos += fill_samples;
                } else {
                    oom++;
                    seg_discard(&seg);
                }
            }
            preroll_clear(&pre);
        }

        niyah_vad_result_t vr = niyah_vad_process_frame(&vad, frame, n_smp);

        if (seg.active) {
            if (vr.active && (uint64_t)seg.pcm_len + (uint64_t)n_smp > cfg.max_samples) {
                seg_flush(&seg, &cfg, &q, &next_utt_id, &segs_emitted, &segs_short,
                          &prev_end_pos, &prev_valid);
                seg_begin_empty(&seg, pos, seq, 0u, t_now);
            }
            if (!seg_append(&seg, frame, n_smp)) {
                oom++;
                seg_discard(&seg);
            } else {
                seg_add_stats(&seg, frame, n_smp);
                seg.last_end_pos = pos + (uint64_t)n_smp;
                seg.seq_end = seq;
                seg.pkts++;
                seg.last_rx_ms = t_now;
                if (!vr.active) {
                    seg_flush(&seg, &cfg, &q, &next_utt_id, &segs_emitted, &segs_short,
                              &prev_end_pos, &prev_valid);
                }
            }
        } else if (vr.active) {
            uint64_t start_pos = (pre.len > 0u) ? (pre.end_pos - (uint64_t)pre.len) : pos;
            uint64_t gap_before = (prev_valid && start_pos > prev_end_pos)
                                      ? (start_pos - prev_end_pos) : 0u;
            seg_begin_empty(&seg, start_pos, seq, gap_before, t_now);
            seg.preroll_samples = pre.len;
            if (!preroll_copy_to_seg(&pre, &seg) || !seg_append(&seg, frame, n_smp)) {
                oom++;
                seg_discard(&seg);
            } else {
                seg_add_stats(&seg, frame, n_smp);
                seg.last_end_pos = pos + (uint64_t)n_smp;
                seg.seq_end = seq;
                seg.pkts = 1u;
            }
            preroll_clear(&pre);
        } else {
            preroll_push(&pre, frame, n_smp, pos);
        }

        last_end_seen = pos + (uint64_t)n_smp;
        have_last = true;
    }

    seg_flush(&seg, &cfg, &q, &next_utt_id, &segs_emitted, &segs_short,
              &prev_end_pos, &prev_valid);

    pthread_mutex_lock(&q.mu);
    q.stop = true;
    pthread_cond_broadcast(&q.cv);
    pthread_mutex_unlock(&q.mu);

    pthread_join(worker, NULL);
    pthread_cond_destroy(&q.cv);
    pthread_mutex_destroy(&q.mu);
    close(udp_fd);

    fprintf(stderr,
            "[TRB1_CAPTURE] STOP ok=%" PRIu64 " dup=%" PRIu64 " late=%" PRIu64
            " bad=%" PRIu64 " foreign=%" PRIu64 " bad_align=%" PRIu64 " oom=%" PRIu64
            " segs=%" PRIu64 " short_drop=%" PRIu64 " q_drop=%" PRIu64
            " write_ok=%" PRIu64 " write_err=%" PRIu64 " dry_ok=%" PRIu64 "\n",
            rx.n_ok, rx.n_dup, rx.n_late, rx.n_bad, rx.n_foreign, bad_align, oom,
            segs_emitted, segs_short, q.dropped, q.write_ok, q.write_err, q.dry_ok);
    return 0;
}
