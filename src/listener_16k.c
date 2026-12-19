#define _POSIX_C_SOURCE 200809L
#include "niyah_vad.h"
#include "tarab_udp.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <portaudio.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define SAMPLE_RATE         16000u
#define FRAMES_PER_BUFFER   256u
#define RING_BUFFER_SIZE    16384u
#define RING_MASK           (RING_BUFFER_SIZE - 1u)
#define BEAT_THRESHOLD      0.15f
#define VAD_THRESHOLD       0.035f
#define BEAT_COOLDOWN_MS    150u
#define COOLDOWN_SAMPLES    ((SAMPLE_RATE * BEAT_COOLDOWN_MS) / 1000u)

#define ARTNET_TARGET_IP    "127.0.0.1"
#define ARTNET_PORT         6454u
#define ARTNET_UNIVERSE     0u
#define ARTNET_OPCODE_DMX   0x5000u

#define WHISPER_TARGET_IP   "127.0.0.1"
#define WHISPER_PCM_PORT    8765u
#define THEME_CTRL_PORT     8766u

typedef struct __attribute__((packed)) {
    uint8_t  id[8];
    uint16_t opcode;
    uint8_t  prot_ver_hi;
    uint8_t  prot_ver_lo;
    uint8_t  sequence;
    uint8_t  physical;
    uint16_t universe;
    uint16_t length;
    uint8_t  data[512];
} artnet_dmx_packet_t;

typedef struct {
    float buffer[RING_BUFFER_SIZE];
    atomic_size_t write_idx;
    atomic_size_t read_idx;
    atomic_uint_fast64_t dropped_samples;
} spsc_ring_t;

static volatile sig_atomic_t g_stop = 0;
static void on_sig(int sig) { (void)sig; g_stop = 1; }

static spsc_ring_t g_ring;
static niyah_vad_t g_vad;
static int g_udp_sock = -1;
static int g_ctrl_sock = -1;
static int g_use_trb1 = 0;
static uint32_t g_trb1_seq = 0u;
static uint64_t g_sample_pos = 0u;
static struct sockaddr_in g_artnet_addr;
static struct sockaddr_in g_whisper_addr;
static artnet_dmx_packet_t g_dmx;
static uint64_t g_samples_since_beat = COOLDOWN_SAMPLES;
static float g_pulse_env = 0.0f;
static uint8_t g_dmx_seq = 1u;
static atomic_uint_fast32_t g_theme = (30U << 24) | (210U << 16) | (255U << 8) | 0U;
static atomic_uint_fast64_t g_beats = 0u;
static atomic_uint_fast64_t g_artnet_pkts = 0u;
static atomic_uint_fast64_t g_pcm_pkts = 0u;

static size_t ring_push(spsc_ring_t *r, const float *src, size_t n) {
    size_t w = atomic_load_explicit(&r->write_idx, memory_order_relaxed);
    size_t rd = atomic_load_explicit(&r->read_idx, memory_order_acquire);
    size_t avail = RING_BUFFER_SIZE - (w - rd);
    size_t push_n = (n < avail) ? n : avail;
    for (size_t i = 0u; i < push_n; ++i) {
        r->buffer[(w + i) & RING_MASK] = src[i];
    }
    atomic_store_explicit(&r->write_idx, w + push_n, memory_order_release);
    if (n > push_n) {
        atomic_fetch_add_explicit(&r->dropped_samples, (uint64_t)(n - push_n), memory_order_relaxed);
    }
    return push_n;
}

static size_t ring_pop(spsc_ring_t *r, float *dst, size_t max_n) {
    size_t rd = atomic_load_explicit(&r->read_idx, memory_order_relaxed);
    size_t w = atomic_load_explicit(&r->write_idx, memory_order_acquire);
    size_t avail = w - rd;
    size_t pop_n = (max_n < avail) ? max_n : avail;
    for (size_t i = 0u; i < pop_n; ++i) {
        dst[i] = r->buffer[(rd + i) & RING_MASK];
    }
    atomic_store_explicit(&r->read_idx, rd + pop_n, memory_order_release);
    return pop_n;
}

static void send_artnet_frame(float intensity) {
    float c = intensity < 0.0f ? 0.0f : (intensity > 1.0f ? 1.0f : intensity);
    uint32_t theme = atomic_load_explicit(&g_theme, memory_order_relaxed);
    uint8_t r = (uint8_t)((theme >> 24) & 0xFFu);
    uint8_t g = (uint8_t)((theme >> 16) & 0xFFu);
    uint8_t b = (uint8_t)((theme >> 8)  & 0xFFu);
    uint8_t st = (uint8_t)(theme & 0xFFu);

    g_dmx_seq++;
    if (g_dmx_seq == 0u) g_dmx_seq = 1u;
    g_dmx.sequence = g_dmx_seq;
    g_dmx.data[0] = (uint8_t)(c * 255.0f);
    g_dmx.data[1] = (uint8_t)((float)r * c);
    g_dmx.data[2] = (uint8_t)((float)g * c);
    g_dmx.data[3] = (uint8_t)((float)b * c);
    g_dmx.data[4] = (c > 0.1f) ? st : 0u;

    (void)sendto(g_udp_sock, &g_dmx, sizeof(g_dmx), MSG_DONTWAIT,
                 (const struct sockaddr *)&g_artnet_addr, sizeof(g_artnet_addr));
    atomic_fetch_add_explicit(&g_artnet_pkts, 1u, memory_order_relaxed);
}

static int audio_callback(const void *inputBuffer, void *outputBuffer,
                          unsigned long framesPerBuffer,
                          const PaStreamCallbackTimeInfo *timeInfo,
                          PaStreamCallbackFlags statusFlags,
                          void *userData) {
    (void)outputBuffer; (void)timeInfo; (void)statusFlags; (void)userData;
    const float *in = (const float *)inputBuffer;
    if (!in) return paContinue;

    (void)ring_push(&g_ring, in, (size_t)framesPerBuffer);

    niyah_vad_result_t vr = niyah_vad_process_frame(&g_vad, in, (size_t)framesPerBuffer);
    g_samples_since_beat += (uint64_t)framesPerBuffer;

    if (vr.rms >= BEAT_THRESHOLD && g_samples_since_beat >= COOLDOWN_SAMPLES) {
        g_samples_since_beat = 0u;
        g_pulse_env = 1.0f;
        atomic_fetch_add_explicit(&g_beats, 1u, memory_order_relaxed);
    }

    if (g_pulse_env > 0.01f) {
        send_artnet_frame(g_pulse_env);
        g_pulse_env *= 0.72f;
        if (g_pulse_env <= 0.01f) {
            g_pulse_env = 0.0f;
            send_artnet_frame(0.0f);
        }
    }

    if (vr.active) {
        size_t payload_bytes = (size_t)framesPerBuffer * sizeof(float);
        if (g_use_trb1 && payload_bytes <= 4096u) {
            uint8_t pkt[TUDP_HDR + 4096u];
            size_t pkt_len = tudp_pack(pkt, 0x4E594831u, g_trb1_seq++, g_sample_pos,
                                       (const uint8_t *)in, payload_bytes);
            (void)sendto(g_udp_sock, pkt, pkt_len, MSG_DONTWAIT,
                         (const struct sockaddr *)&g_whisper_addr, sizeof(g_whisper_addr));
        } else {
            (void)sendto(g_udp_sock, in, payload_bytes, MSG_DONTWAIT,
                         (const struct sockaddr *)&g_whisper_addr, sizeof(g_whisper_addr));
        }
        atomic_fetch_add_explicit(&g_pcm_pkts, 1u, memory_order_relaxed);
    }
    g_sample_pos += (uint64_t)framesPerBuffer;
    return paContinue;
}

static int init_sockets(void) {
    g_udp_sock = socket(AF_INET, SOCK_DGRAM, 0);
    if (g_udp_sock < 0) { perror("udp_sock"); return -1; }

    memset(&g_artnet_addr, 0, sizeof(g_artnet_addr));
    g_artnet_addr.sin_family = AF_INET;
    g_artnet_addr.sin_port = htons(ARTNET_PORT);
    (void)inet_pton(AF_INET, ARTNET_TARGET_IP, &g_artnet_addr.sin_addr);

    memset(&g_whisper_addr, 0, sizeof(g_whisper_addr));
    g_whisper_addr.sin_family = AF_INET;
    g_whisper_addr.sin_port = htons(WHISPER_PCM_PORT);
    (void)inet_pton(AF_INET, WHISPER_TARGET_IP, &g_whisper_addr.sin_addr);

    g_ctrl_sock = socket(AF_INET, SOCK_DGRAM, 0);
    if (g_ctrl_sock < 0) { perror("ctrl_sock"); close(g_udp_sock); return -1; }
    int flags = fcntl(g_ctrl_sock, F_GETFL, 0);
    if (flags >= 0) (void)fcntl(g_ctrl_sock, F_SETFL, flags | O_NONBLOCK);

    struct sockaddr_in ctrl_addr;
    memset(&ctrl_addr, 0, sizeof(ctrl_addr));
    ctrl_addr.sin_family = AF_INET;
    ctrl_addr.sin_port = htons(THEME_CTRL_PORT);
    ctrl_addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(g_ctrl_sock, (const struct sockaddr *)&ctrl_addr, sizeof(ctrl_addr)) < 0) {
        perror("bind ctrl_sock");
        close(g_ctrl_sock); close(g_udp_sock);
        return -1;
    }

    memset(&g_dmx, 0, sizeof(g_dmx));
    memcpy(g_dmx.id, "Art-Net\0", 8);
    uint16_t op = ARTNET_OPCODE_DMX;
    uint8_t *op_b = (uint8_t *)&g_dmx.opcode;
    op_b[0] = (uint8_t)(op & 0xFFu);
    op_b[1] = (uint8_t)((op >> 8) & 0xFFu);
    g_dmx.prot_ver_lo = 14u;
    g_dmx.universe = ARTNET_UNIVERSE;
    g_dmx.length = htons(512u);
    return 0;
}

int main(int argc, char **argv) {
    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--trb1") == 0) g_use_trb1 = 1;
    }
    float vad_th = VAD_THRESHOLD;
    const char *env_vad = getenv("NIYAH_VAD_THRESHOLD");
    if (env_vad && *env_vad) {
        float v = strtof(env_vad, NULL);
        if (v > 0.0f && v < 1.0f) vad_th = v;
    }
    niyah_vad_cfg_t vcfg = niyah_vad_default_cfg();
    vcfg.min_open_rms = vad_th;
    vcfg.min_close_rms = vad_th * 0.5f;
    niyah_vad_init(&g_vad, &vcfg);

    if (init_sockets() != 0) return 1;

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_sig;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);

    PaError err = Pa_Initialize();
    if (err != paNoError) { close(g_ctrl_sock); close(g_udp_sock); return 1; }

    PaStream *stream = NULL;
    err = Pa_OpenDefaultStream(&stream, 1, 0, paFloat32, SAMPLE_RATE,
                               FRAMES_PER_BUFFER, audio_callback, NULL);
    if (err != paNoError) { Pa_Terminate(); close(g_ctrl_sock); close(g_udp_sock); return 1; }
    (void)Pa_StartStream(stream);

    uint8_t cmd_buf[4];
    float drain[FRAMES_PER_BUFFER];
    while (!g_stop) {
        struct timespec ts = {0, 20000000L};
        nanosleep(&ts, NULL);
        while (ring_pop(&g_ring, drain, FRAMES_PER_BUFFER) == FRAMES_PER_BUFFER) {}
        ssize_t n = recvfrom(g_ctrl_sock, cmd_buf, sizeof(cmd_buf), 0, NULL, NULL);
        if (n == 4) {
            uint32_t packed = ((uint32_t)cmd_buf[0] << 24) | ((uint32_t)cmd_buf[1] << 16) |
                              ((uint32_t)cmd_buf[2] << 8)  | (uint32_t)cmd_buf[3];
            atomic_store_explicit(&g_theme, packed, memory_order_relaxed);
        }
    }

    (void)Pa_StopStream(stream);
    (void)Pa_CloseStream(stream);
    Pa_Terminate();
    close(g_ctrl_sock);
    close(g_udp_sock);
    printf("listener_v2 stop beats=%llu artnet=%llu pcm=%llu dropped=%llu\n",
           (unsigned long long)atomic_load(&g_beats),
           (unsigned long long)atomic_load(&g_artnet_pkts),
           (unsigned long long)atomic_load(&g_pcm_pkts),
           (unsigned long long)atomic_load(&g_ring.dropped_samples));
    return 0;
}
