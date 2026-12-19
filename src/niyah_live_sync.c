#define _POSIX_C_SOURCE 200809L
/* niyah_live_sync - TRB1 PCM (127.0.0.1:8765) -> tarab DUM/TAK events
 * -> corpus records (blank-line separated) + TSV log.
 * Corpus is NOT a shard; convert afterwards with: niyah prepare/shard. */
#include "tarab_udp.h"
#include "niyah/niyah_tarab.h"

#include <arpa/inet.h>
#include <errno.h>
#include <math.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#define DEFAULT_PORT       8765u
#define DEFAULT_STREAM_ID  0x4E594831u
#define SAMPLE_RATE_HZ     16000u
#define MAX_PKT_SAMPLES    4096u
#define MAX_RECORD_EVENTS  128u
#define MAX_FILL_SAMPLES   160000u /* 10 s; larger gap resets DSP clock */

static volatile sig_atomic_t g_stop = 0;
static void on_sig(int sig) { (void)sig; g_stop = 1; }

typedef struct {
    char     kind[4];
    uint64_t sample;   /* stream sample position */
    float    strength;
} rec_event_t;

typedef struct {
    FILE       *corpus;
    FILE       *log;
    rec_event_t rec[MAX_RECORD_EVENTS];
    size_t      rec_count;
    size_t      max_events;
    uint64_t    gap_samples;
    uint64_t    base_pos;      /* stream pos corresponding to tarab t=0 */
    int         base_set;
    uint64_t    last_event_sample;
    uint64_t    events, dum, tak, records;
} state_t;

static const char *kind_name(tarab_hit_t k) {
    return k == TARAB_DUM ? "DUM" : (k == TARAB_TAK ? "TAK" : "???");
}

static void flush_record(state_t *st) {
    if (st->rec_count == 0u) return;
    uint64_t start = st->rec[0].sample;
    for (size_t i = 0; i < st->rec_count; ++i) {
        uint64_t ms = ((st->rec[i].sample - start) * 1000u) / SAMPLE_RATE_HZ;
        fprintf(st->corpus, "%s%s@%llu", i ? " " : "", st->rec[i].kind,
                (unsigned long long)ms);
    }
    fputs("\n\n", st->corpus);
    fflush(st->corpus);
    st->records++;
    st->rec_count = 0u;
}

static void handle_event(state_t *st, const tarab_event_t *ev, uint32_t seq) {
    if (ev->kind != TARAB_DUM && ev->kind != TARAB_TAK) return;
    uint64_t sample = st->base_pos + ev->sample;

    if (st->rec_count > 0u &&
        (sample - st->last_event_sample > st->gap_samples ||
         st->rec_count >= st->max_events)) {
        flush_record(st);
    }

    rec_event_t *r = &st->rec[st->rec_count++];
    memcpy(r->kind, kind_name(ev->kind), 4u);
    r->sample = sample;
    r->strength = ev->strength;
    st->last_event_sample = sample;
    st->events++;
    if (ev->kind == TARAB_DUM) st->dum++; else st->tak++;

    uint64_t ms = (sample * 1000u) / SAMPLE_RATE_HZ;
    if (st->log) {
        fprintf(st->log, "%llu\t%llu\t%s\t%.6f\t%u\n",
                (unsigned long long)sample, (unsigned long long)ms,
                r->kind, (double)ev->strength, seq);
        fflush(st->log);
    }

    int bar = (int)(ev->strength * 20.0f);
    if (bar < 1) bar = 1;
    if (bar > 40) bar = 40;
    printf("\033[38;5;%sm%s\033[0m @%llums strength=%.4f ",
           ev->kind == TARAB_DUM ? "208" : "51", r->kind,
           (unsigned long long)ms, (double)ev->strength);
    for (int i = 0; i < bar; ++i) putchar('#');
    putchar('\n');
    fflush(stdout);
}

static void process_block(state_t *st, niyah_tarab_ctx_t *ctx,
                          const float *x, size_t n, uint32_t seq) {
    tarab_event_t ev[64];
    size_t out = 0u;
    NiyahStatus s = niyah_tarab_process(ctx, x, n, ev, 64u, &out);
    if (s != NIYAH_OK) {
        fprintf(stderr, "[NIYAH_LIVE_SYNC] tarab_process status=%d\n", (int)s);
        return;
    }
    for (size_t i = 0; i < out; ++i) handle_event(st, &ev[i], seq);
}

static bool parse_u32(const char *s, uint32_t max, uint32_t *out) {
    char *end = NULL;
    errno = 0;
    unsigned long v = strtoul(s, &end, 0);
    if (errno || !end || *end || v > max) return false;
    *out = (uint32_t)v;
    return true;
}

static void usage(const char *prog) {
    fprintf(stderr,
        "Usage: %s [--port N] [--stream-id ID] [--corpus FILE]\n"
        "          [--log FILE] [--record-gap-ms N] [--max-events N]\n", prog);
}

int main(int argc, char **argv) {
    uint32_t port = DEFAULT_PORT;
    uint32_t stream_id = DEFAULT_STREAM_ID;
    uint32_t gap_ms = 2000u;
    uint32_t max_events = 64u;
    const char *corpus_path = "/tmp/tarab_live.corpus.txt";
    const char *log_path = "/tmp/tarab_live.tsv";

    for (int i = 1; i < argc; ++i) {
        if (!strcmp(argv[i], "--help")) { usage(argv[0]); return 0; }
        else if (!strcmp(argv[i], "--port") && i + 1 < argc) {
            if (!parse_u32(argv[++i], 65535u, &port) || port == 0u) return 2;
        } else if (!strcmp(argv[i], "--stream-id") && i + 1 < argc) {
            if (!parse_u32(argv[++i], UINT32_MAX, &stream_id)) return 2;
        } else if (!strcmp(argv[i], "--corpus") && i + 1 < argc) {
            corpus_path = argv[++i];
        } else if (!strcmp(argv[i], "--log") && i + 1 < argc) {
            log_path = argv[++i];
        } else if (!strcmp(argv[i], "--record-gap-ms") && i + 1 < argc) {
            if (!parse_u32(argv[++i], 60000u, &gap_ms)) return 2;
        } else if (!strcmp(argv[i], "--max-events") && i + 1 < argc) {
            if (!parse_u32(argv[++i], MAX_RECORD_EVENTS, &max_events) ||
                max_events == 0u) return 2;
        } else { usage(argv[0]); return 2; }
    }

    state_t st;
    memset(&st, 0, sizeof(st));
    st.max_events = max_events;
    st.gap_samples = ((uint64_t)gap_ms * SAMPLE_RATE_HZ) / 1000u;
    st.corpus = fopen(corpus_path, "a");
    if (!st.corpus) { perror(corpus_path); return 1; }
    st.log = fopen(log_path, "a");
    if (!st.log) { perror(log_path); fclose(st.corpus); return 1; }
    if (fseek(st.log, 0, SEEK_END) == 0 && ftell(st.log) == 0) {
        fputs("sample\tms\tkind\tstrength\tseq\n", st.log);
        fflush(st.log);
    }

    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) { perror("socket"); return 1; }
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons((uint16_t)port);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        perror("bind"); close(fd); return 1;
    }

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_sig;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);

    niyah_tarab_ctx_t ctx;
    if (niyah_tarab_init(&ctx) != NIYAH_OK) return 1;
    tudp_rx_t rx;
    tudp_rx_init(&rx);

    fprintf(stderr, "[NIYAH_LIVE_SYNC] listen=127.0.0.1:%u stream=0x%08X "
                    "corpus=%s log=%s gap_ms=%u max_events=%u\n",
            port, stream_id, corpus_path, log_path, gap_ms, max_events);

    static uint8_t pkt[65535];
    static float frame[MAX_PKT_SAMPLES];
    static const float silence[1024] = {0.0f};
    uint64_t last_end = 0u, bad_align = 0u;

    while (!g_stop) {
        struct pollfd pfd = { .fd = fd, .events = POLLIN, .revents = 0 };
        int prc = poll(&pfd, 1, 100);
        if (prc < 0) { if (errno == EINTR) continue; perror("poll"); break; }
        if (prc == 0 || !(pfd.revents & POLLIN)) continue;

        ssize_t r = recvfrom(fd, pkt, sizeof(pkt), 0, NULL, NULL);
        if (r < 0) { if (errno == EINTR) continue; perror("recvfrom"); break; }

        if ((size_t)r >= TUDP_HDR && tudp_get32(pkt) == TUDP_MAGIC) {
            uint32_t seq0 = tudp_get32(pkt + 8u);
            uint64_t pos0 = (uint64_t)tudp_get32(pkt + 16u) |
                            ((uint64_t)tudp_get32(pkt + 20u) << 32u);
            if (rx.started && seq0 == 0u && pos0 == 0u && last_end > 0u) {
                flush_record(&st);
                tudp_rx_init(&rx);
                (void)niyah_tarab_init(&ctx);
                st.base_set = 0;
                last_end = 0u;
                fprintf(stderr, "[NIYAH_LIVE_SYNC] sender restart\n");
            }
        }

        if (!rx.started) {
            if ((size_t)r < TUDP_HDR || tudp_get32(pkt) != TUDP_MAGIC) {
                rx.n_bad++; continue;
            }
            uint32_t plen_hdr = tudp_get32(pkt + 12u);
            if (plen_hdr > (size_t)r - TUDP_HDR ||
                tudp_crc32(pkt, 24u, pkt + TUDP_HDR, plen_hdr) !=
                    tudp_get32(pkt + 24u)) {
                rx.n_bad++; continue;
            }
            if (tudp_get32(pkt + 4u) != stream_id) { rx.n_foreign++; continue; }
        }

        const uint8_t *payload = NULL;
        size_t plen = 0u;
        uint64_t fill = 0u;
        if (tudp_rx_feed(&rx, pkt, (size_t)r, &payload, &plen, &fill) != TUDP_OK)
            continue;
        if (plen == 0u) continue;
        if ((plen & 3u) != 0u || plen / 4u > MAX_PKT_SAMPLES) {
            bad_align++; continue;
        }

        uint32_t seq = tudp_get32(pkt + 8u);
        uint64_t pos = (uint64_t)tudp_get32(pkt + 16u) |
                       ((uint64_t)tudp_get32(pkt + 20u) << 32u);
        size_t n_smp = plen / 4u;

        if (!st.base_set) { st.base_pos = pos; st.base_set = 1; }

        if (fill > MAX_FILL_SAMPLES) {
            flush_record(&st);
            (void)niyah_tarab_init(&ctx);
            st.base_pos = pos;
            fprintf(stderr, "[NIYAH_LIVE_SYNC] gap %llu samples, DSP reset\n",
                    (unsigned long long)fill);
        } else {
            while (fill > 0u) {
                size_t chunk = fill > 1024u ? 1024u : (size_t)fill;
                process_block(&st, &ctx, silence, chunk, seq);
                fill -= chunk;
            }
        }

        for (size_t i = 0; i < n_smp; ++i) {
            float s = 0.0f;
            memcpy(&s, payload + i * 4u, 4u);
            frame[i] = isfinite(s) ? s : 0.0f;
        }
        process_block(&st, &ctx, frame, n_smp, seq);
        last_end = pos + (uint64_t)n_smp;
    }

    flush_record(&st);
    fclose(st.corpus);
    fclose(st.log);
    close(fd);
    fprintf(stderr,
        "[NIYAH_LIVE_SYNC] STOP ok=%llu dup=%llu late=%llu bad=%llu "
        "foreign=%llu gap_pkts=%llu gap_samples=%llu bad_align=%llu "
        "events=%llu dum=%llu tak=%llu records=%llu\n",
        (unsigned long long)rx.n_ok, (unsigned long long)rx.n_dup,
        (unsigned long long)rx.n_late, (unsigned long long)rx.n_bad,
        (unsigned long long)rx.n_foreign, (unsigned long long)rx.gap_pkts,
        (unsigned long long)rx.gap_samples, (unsigned long long)bad_align,
        (unsigned long long)st.events, (unsigned long long)st.dum,
        (unsigned long long)st.tak, (unsigned long long)st.records);
    return 0;
}
