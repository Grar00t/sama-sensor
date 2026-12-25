/* emg_recog - teach muscle gestures and turn them into words. Everything stays on this machine.
 * Input: TRB1 packets on 127.0.0.1 (float32, channels interleaved) or a raw float32 file. */
#define _POSIX_C_SOURCE 200809L
#include "sama_emg.h"
#include "tarab_udp.h"

#include <arpa/inet.h>
#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#define STREAM_ID 0x31474D45u /* "EMG1" */
#define WORD_CAP  48u
#define MAX_LABELS 4096u

typedef struct { uint32_t rate, ch; float mains; char word[SEMG_MAX_WORDS][WORD_CAP]; semg_set_t set; } profile_t;
typedef struct { uint64_t a, b; char text[WORD_CAP]; int hits; } label_t;

static volatile sig_atomic_t g_stop;
static void on_sig(int s) { (void)s; g_stop = 1; }

static profile_t P;
static semg_model_t M;
static semg_t S;
static float g_margin = 0.15f;

/* ---- profile file: header, words, samples, crc32 ---- */
static bool word_ok(const char *w) {
    size_t n = strlen(w);
    if (n == 0u || n >= WORD_CAP || w[0] == '.' || w[0] == '-') return false;
    for (size_t i = 0; i < n; i++) if ((unsigned char)w[i] < 0x20u || w[i] == '/' || w[i] == '"' || w[i] == '\\') return false;
    return true;
}
static size_t prof_size(uint32_t n, uint32_t feat) { return 24u + SEMG_MAX_WORDS * WORD_CAP + (size_t)n * (1u + 4u * feat) + 4u; }

static int prof_save(const char *path) {
    size_t len = prof_size(P.set.n, P.set.n_feat), o = 0u;
    uint8_t *b = malloc(len);
    char tmp[1024];
    if (!b || snprintf(tmp, sizeof tmp, "%s.tmp", path) >= (int)sizeof tmp) { free(b); return -1; }
    uint32_t mains; memcpy(&mains, &P.mains, 4);
    uint32_t h[6] = { 0x314D4553u /* "SEM1" */, P.rate, P.ch, mains, P.set.n_words, P.set.n };
    for (int i = 0; i < 6; i++, o += 4u) tudp_put32(b + o, h[i]);
    memcpy(b + o, P.word, sizeof P.word); o += sizeof P.word;
    for (uint32_t i = 0; i < P.set.n; i++) {
        b[o++] = P.set.y[i];
        for (uint32_t j = 0; j < P.set.n_feat; j++, o += 4u) { uint32_t v; memcpy(&v, &P.set.x[i][j], 4); tudp_put32(b + o, v); }
    }
    tudp_put32(b + o, tudp_crc32(b, o, NULL, 0u));
    FILE *f = fopen(tmp, "wb");
    bool ok = f && fwrite(b, 1, len, f) == len;
    if (f && fclose(f) != 0) ok = false;
    free(b);
    if (!ok || rename(tmp, path) != 0) { perror(path); return -1; }
    return 0;
}

/* 1 = loaded, 0 = file does not exist, -1 = damaged or unreadable */
static int prof_load(const char *path) {
    static uint8_t b[24u + SEMG_MAX_WORDS * WORD_CAP + SEMG_MAX_SAMP * (1u + 4u * SEMG_MAX_FEAT) + 8u];
    FILE *f = fopen(path, "rb");
    if (!f) { if (errno == ENOENT) return 0; perror(path); return -1; }
    size_t len = fread(b, 1, sizeof b, f), o = 24u;
    fclose(f);
    uint32_t feat = len >= 24u ? tudp_get32(b + 8) : 0u;
    if (len < 24u || tudp_get32(b) != 0x314D4553u || feat < 1u || feat > SEMG_MAX_CH) goto bad;
    feat *= SEMG_BINS + 1u;
    P.rate = tudp_get32(b + 4); P.ch = tudp_get32(b + 8);
    uint32_t mains = tudp_get32(b + 12); memcpy(&P.mains, &mains, 4);
    P.set.n_words = tudp_get32(b + 16); P.set.n = tudp_get32(b + 20); P.set.n_feat = feat;
    if (P.set.n_words > SEMG_MAX_WORDS || P.set.n > SEMG_MAX_SAMP || len != prof_size(P.set.n, feat)) goto bad;
    if (tudp_crc32(b, len - 4u, NULL, 0u) != tudp_get32(b + len - 4u)) goto bad;
    memcpy(P.word, b + o, sizeof P.word); o += sizeof P.word;
    for (uint32_t k = 0; k < SEMG_MAX_WORDS; k++) P.word[k][WORD_CAP - 1u] = '\0';
    for (uint32_t i = 0; i < P.set.n; i++) {
        P.set.y[i] = b[o++];
        for (uint32_t j = 0; j < feat; j++, o += 4u) { uint32_t v = tudp_get32(b + o); memcpy(&P.set.x[i][j], &v, 4); }
    }
    return 1;
bad:
    fprintf(stderr, "%s: damaged or not a gesture profile\n", path);
    return -1;
}

static int word_index(const char *w, bool add) {
    for (uint32_t k = 0; k < P.set.n_words; k++) if (strcmp(P.word[k], w) == 0) return (int)k;
    if (!add) return -1;
    if (P.set.n_words == SEMG_MAX_WORDS) { fprintf(stderr, "profile already has %u words\n", SEMG_MAX_WORDS); return -1; }
    snprintf(P.word[P.set.n_words], WORD_CAP, "%s", w);
    return (int)P.set.n_words++;
}
static bool add_sample(int k) {
    uint32_t have = 0u;
    for (uint32_t i = 0; i < P.set.n; i++) have += P.set.y[i] == k;
    if (have >= SEMG_MAX_REPS) return false;
    P.set.y[P.set.n] = (uint8_t)k;
    memcpy(P.set.x[P.set.n++], S.feat, sizeof S.feat);
    return true;
}
static int fit_report(void) {
    if (semg_fit(&M, &P.set) != 0) {
        printf("not ready: needs at least 2 words with %u repetitions each\n", SEMG_MIN_REPS);
        return -1;
    }
    M.min_margin = g_margin;
    printf("model: %u words, %u samples, leave-one-out %u/%u correct\n", P.set.n_words, P.set.n, M.loo_ok, M.loo_n);
    return 0;
}

/* ---- offline: labelled recordings ---- */
static label_t L[MAX_LABELS];
static size_t load_labels(const char *path) {
    FILE *f = fopen(path, "r");
    if (!f) { perror(path); exit(1); }
    char line[256]; size_t n = 0u;
    while (n < MAX_LABELS && fgets(line, sizeof line, f)) {
        unsigned long long a, b; char w[WORD_CAP];
        if (sscanf(line, "%llu\t%llu\t%47[^\t\r\n]", &a, &b, w) != 3 || b <= a || !word_ok(w)) { fprintf(stderr, "%s: bad line %zu\n", path, n + 1u); exit(1); }
        L[n].a = a; L[n].b = b; L[n].hits = 0; snprintf(L[n].text, WORD_CAP, "%s", w); n++;
    }
    fclose(f);
    return n;
}

static int run_file(const char *raw, const char *labels, bool learn) {
    size_t nl = load_labels(labels), cur = 0u;
    FILE *f = fopen(raw, "rb");
    if (!f) { perror(raw); return 1; }
    float buf[1024u * SEMG_MAX_CH]; size_t got;
    unsigned right = 0, wrong = 0, refused = 0, missed = 0, taught = 0, other = 0, other_fired = 0, loose = 0, loose_fired = 0, added = 0;
    while ((got = fread(buf, sizeof(float) * P.ch, 1024u, f)) > 0u) {
        for (size_t i = 0; i < got; i++) {
            if (!semg_push(&S, buf + i * P.ch)) continue;
            while (cur < nl && L[cur].b < S.onset) cur++;
            label_t *l = cur < nl && S.onset >= L[cur].a ? &L[cur] : NULL;
            if (learn) {
                if (!l || l->hits++) continue;
                int k = word_index(l->text, false);
                if (k >= 0 && add_sample(k)) added++;
                continue;
            }
            semg_result_t r = semg_classify(&M, S.feat);
            if (!l) { loose++; loose_fired += r.word >= 0; continue; }
            int k = word_index(l->text, false);
            if (k < 0) { other_fired += r.word >= 0; continue; }
            if (l->hits++) { if (r.word >= 0) wrong += r.word != k; continue; }
            if (r.word < 0) refused++; else if (r.word == k) right++; else wrong++;
        }
    }
    fclose(f);
    if (learn) { printf("%s: %u repetitions added\n", raw, added); return 0; }
    for (size_t i = 0; i < nl; i++) { if (word_index(L[i].text, false) < 0) other++; else { taught++; missed += L[i].hits == 0; } }
    printf("taught=%u right=%u wrong=%u refused=%u not_detected=%u | untaught=%u fired=%u | unlabelled_movements=%u fired=%u\n",
           taught, right, wrong, refused, missed, other, other_fired, loose, loose_fired);
    return 0;
}

/* ---- live: UDP ---- */
static int open_udp(uint16_t port) {
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(port), .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
    if (fd < 0 || bind(fd, (struct sockaddr *)&a, sizeof a) != 0) { perror("udp"); exit(1); }
    return fd;
}
static void play(const char *dir, const char *word) {
    char path[1024];
    if (snprintf(path, sizeof path, "%s/%s.wav", dir, word) >= (int)sizeof path) return;
    if (access(path, R_OK) != 0) { fprintf(stderr, "no recording: %s\n", path); return; }
    pid_t pid = fork();
    if (pid == 0) { execlp("aplay", "aplay", "-q", path, (char *)NULL); _exit(127); }
    if (pid < 0) perror("fork");
}

static int run_udp(uint16_t port, uint16_t event_port, const char *dir, int teach, uint32_t reps) {
    int fd = open_udp(port), out = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in ev = { .sin_family = AF_INET, .sin_port = htons(event_port), .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
    tudp_rx_t rx; tudp_rx_init(&rx);
    static uint8_t pkt[65536]; uint32_t done = 0u; uint64_t odd = 0u, words = 0u, refused = 0u; bool ready = false;
    fprintf(stderr, "listening on 127.0.0.1:%u, %u channels at %u Hz. Keep the arm relaxed.\n", port, P.ch, P.rate);
    while (!g_stop && (teach < 0 || done < reps)) {
        struct pollfd pf = { .fd = fd, .events = POLLIN };
        if (poll(&pf, 1, 200) <= 0) continue;
        ssize_t n = recv(fd, pkt, sizeof pkt, 0);
        if (n < (ssize_t)TUDP_HDR || (!rx.started && tudp_get32(pkt + 4) != STREAM_ID)) continue;
        const uint8_t *p; size_t len; uint64_t gap;
        if (tudp_rx_feed(&rx, pkt, (size_t)n, &p, &len, &gap) != TUDP_OK) continue;
        if (len == 0u || len % (4u * P.ch) != 0u) { odd++; continue; }
        if (gap > 0u) semg_break(&S);
        for (size_t i = 0; i < len; i += 4u * P.ch) {
            float x[SEMG_MAX_CH]; memcpy(x, p + i, 4u * P.ch);
            int hit = semg_push(&S, x);
            if (!ready && S.calib_left == 0u) { ready = true; fprintf(stderr, teach >= 0 ? "ready: make the gesture %u times, relax between each\n" : "ready\n", reps); }
            if (!hit) continue;
            if (teach >= 0) {
                if (done >= reps) break;
                if (!add_sample(teach)) { fprintf(stderr, "this word already has %u repetitions\n", SEMG_MAX_REPS); done = reps; break; }
                printf("%s %u/%u\n", P.word[teach], ++done, reps); fflush(stdout);
                continue;
            }
            semg_result_t r = semg_classify(&M, S.feat);
            if (r.word < 0) { refused++; continue; }
            words++;
            char js[256];
            int k = snprintf(js, sizeof js, "{\"word\":\"%s\",\"dist\":%.3f,\"margin\":%.3f,\"at_ms\":%llu}\n", P.word[r.word],
                             (double)r.dist, (double)r.margin, (unsigned long long)(S.onset * 1000u / P.rate));
            fputs(js, stdout); fflush(stdout);
            if (out >= 0) (void)sendto(out, js, (size_t)k, 0, (struct sockaddr *)&ev, sizeof ev);
            if (dir) play(dir, P.word[r.word]);
        }
    }
    fprintf(stderr, "packets ok=%llu bad=%llu dup=%llu late=%llu lost=%llu wrong_size=%llu words=%llu refused=%llu\n",
            (unsigned long long)rx.n_ok, (unsigned long long)rx.n_bad, (unsigned long long)rx.n_dup, (unsigned long long)rx.n_late,
            (unsigned long long)rx.gap_pkts, (unsigned long long)odd, (unsigned long long)words, (unsigned long long)refused);
    close(fd); if (out >= 0) close(out);
    return 0;
}

static int usage(void) {
    fputs("emg_recog teach WORD --profile FILE [--reps 10]        learn a gesture from live UDP\n"
          "emg_recog use --profile FILE [--say DIR]               live: print the word, play DIR/WORD.wav\n"
          "emg_recog show --profile FILE                          words, repetitions, self-check\n"
          "emg_recog fit WORD... --profile FILE --raw F --labels L   learn from a labelled recording\n"
          "emg_recog eval --profile FILE --raw F --labels L          measure on a labelled recording\n"
          "options: --rate 2000 --ch 8 --mains 60 (new profiles only), --port 8767, --event-port 8768\n"
          "         --margin 0.15 (higher = fewer wrong words, more refusals)\n"
          "raw = float32, channels interleaved. labels = start<TAB>end<TAB>word, in samples.\n", stderr);
    return 2;
}
static uint32_t num(const char *s, uint32_t lo, uint32_t hi) {
    char *e; unsigned long v = strtoul(s, &e, 10);
    if (*s == '\0' || *s == '-' || *e != '\0' || v < lo || v > hi) { fprintf(stderr, "bad number: %s (%u to %u)\n", s, lo, hi); exit(2); }
    return (uint32_t)v;
}

int main(int argc, char **argv) {
    const char *prof = NULL, *raw = NULL, *labels = NULL, *say = NULL, *w[SEMG_MAX_WORDS]; uint32_t nw = 0u;
    uint32_t reps = 10u, rate = 2000u, ch = 8u, mains = 60u, port = 8767u, eport = 8768u;
    if (argc < 2) return usage();
    const char *cmd = argv[1];
    for (int i = 2; i < argc; i++) {
        const char *a = argv[i], *v = i + 1 < argc ? argv[i + 1] : NULL;
        if (strncmp(a, "--", 2) != 0) {
            if (nw == SEMG_MAX_WORDS || !word_ok(a)) { fprintf(stderr, "bad word: %s\n", a); return 2; }
            w[nw++] = a; continue;
        }
        if (!v) return usage();
        i++;
        if (!strcmp(a, "--profile")) prof = v; else if (!strcmp(a, "--raw")) raw = v; else if (!strcmp(a, "--labels")) labels = v;
        else if (!strcmp(a, "--say")) say = v; else if (!strcmp(a, "--reps")) reps = num(v, 1u, SEMG_MAX_REPS);
        else if (!strcmp(a, "--rate")) rate = num(v, 500u, 8000u); else if (!strcmp(a, "--ch")) ch = num(v, 1u, SEMG_MAX_CH);
        else if (!strcmp(a, "--mains")) mains = num(v, 0u, 60u); else if (!strcmp(a, "--port")) port = num(v, 1u, 65535u);
        else if (!strcmp(a, "--margin")) { char *e; g_margin = strtof(v, &e); if (!*v || *e || !(g_margin >= 0.0f && g_margin <= 10.0f)) return usage(); }
        else if (!strcmp(a, "--event-port")) eport = num(v, 1u, 65535u); else return usage();
    }
    if (!prof) return usage();
    struct sigaction sa = { .sa_handler = on_sig }, ign = { .sa_handler = SIG_IGN, .sa_flags = SA_NOCLDWAIT };
    sigaction(SIGINT, &sa, NULL); sigaction(SIGTERM, &sa, NULL); sigaction(SIGCHLD, &ign, NULL);

    bool teach = !strcmp(cmd, "teach"), fit = !strcmp(cmd, "fit"), use = !strcmp(cmd, "use"), eval = !strcmp(cmd, "eval"), show = !strcmp(cmd, "show");
    if (!(teach || fit || use || eval || show) || (teach && nw != 1u) || (fit && nw == 0u) || ((fit || eval) && (!raw || !labels))) return usage();
    int have = prof_load(prof);
    if (have < 0) return 1;
    if (!have) {
        if (!teach && !fit) { fprintf(stderr, "%s: no such profile, teach some words first\n", prof); return 1; }
        P.rate = rate; P.ch = ch; P.mains = (float)mains; P.set.n_feat = ch * (SEMG_BINS + 1u);
    }
    if (semg_init(&S, P.rate, P.ch, P.mains) != 0) { fprintf(stderr, "unsupported rate or channel count\n"); return 1; }

    if (teach || fit) {
        int k = 0;
        for (uint32_t i = 0; i < nw; i++) if ((k = word_index(w[i], true)) < 0) return 1;
        int rc = teach ? run_udp((uint16_t)port, (uint16_t)eport, NULL, k, reps) : run_file(raw, labels, true);
        if (rc != 0 || prof_save(prof) != 0) return 1;
        (void)fit_report();
        return 0;
    }
    if (show) for (uint32_t k = 0; k < P.set.n_words; k++) { unsigned c = 0; for (uint32_t i = 0; i < P.set.n; i++) c += P.set.y[i] == k; printf("%s\t%u repetitions\n", P.word[k], c); }
    if (fit_report() != 0) return 1;
    if (show) return 0;
    return eval ? run_file(raw, labels, false) : run_udp((uint16_t)port, (uint16_t)eport, say, -1, 0u);
}
