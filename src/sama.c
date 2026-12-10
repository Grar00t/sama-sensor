#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include <math.h>
#include <stdatomic.h>
#include <unistd.h>
#include <fcntl.h>
#include <time.h>
#include <arpa/inet.h>
#include <sys/socket.h>
#include <portaudio.h>

 #define SAMPLE_RATE         48000
 #define FRAMES_PER_BUFFER   1024
#define RING_BUFFER_SIZE    16384
#define BEAT_THRESHOLD      0.15f
#define VAD_THRESHOLD       0.035f
#define BEAT_COOLDOWN_MS    150
#define COOLDOWN_SAMPLES    ((SAMPLE_RATE * BEAT_COOLDOWN_MS) / 1000)
#define VAD_HANGOVER_FRAMES 20

#define ARTNET_TARGET_IP    "127.0.0.1"
#define ARTNET_PORT         6454
#define ARTNET_UNIVERSE     0
#define ARTNET_OPCODE_DMX   0x5000

#define WHISPER_TARGET_IP   "127.0.0.1"
#define WHISPER_PCM_PORT    8765
#define THEME_CTRL_PORT     8766        // منفذ استقبال ثيمات الألوان من بايثون

typedef struct __attribute__((packed)) {
    uint8_t  id[8];
    uint16_t opcode;
    uint8_t  prot_ver_hi;
    uint8_t  prot_ver_lo;
    uint8_t  sequence;
    uint8_t  physical;
    uint16_t universe;
    uint16_t length;
    uint8_t  data[512];    // Ch1: Dimmer, Ch2: R, Ch3: G, Ch4: B, Ch5: Strobe
} artnet_dmx_packet_t;

typedef struct {
    float buffer[RING_BUFFER_SIZE];
    atomic_size_t write_idx;
} pcm_ring_buffer_t;

static pcm_ring_buffer_t audio_ring = {0};
static int udp_sock = -1;
static int ctrl_sock = -1;
static struct sockaddr_in artnet_addr;
static struct sockaddr_in whisper_addr;
static artnet_dmx_packet_t dmx_pkt;

static uint64_t samples_since_beat = COOLDOWN_SAMPLES;
static float pulse_envelope = 0.0f;
static uint8_t dmx_seq = 1;
static int vad_hangover = 0;

// الثيم الافتراضي: Cyan-Blue (R=30, G=210, B=255, Strobe=0)
static atomic_uint_fast32_t active_theme = (30U << 24) | (210U << 16) | (255U << 8) | 0U;

static atomic_uint_fast64_t total_beats = 0;
static atomic_uint_fast64_t total_artnet_pkts = 0;
static atomic_uint_fast64_t total_pcm_pkts = 0;

static void init_sockets(void) {
    udp_sock = socket(AF_INET, SOCK_DGRAM, 0);
    if (udp_sock < 0) { perror("udp_sock"); exit(1); }

    int broadcast = 1;
    setsockopt(udp_sock, SOL_SOCKET, SO_BROADCAST, &broadcast, sizeof(broadcast));

    memset(&artnet_addr, 0, sizeof(artnet_addr));
    artnet_addr.sin_family = AF_INET;
    artnet_addr.sin_port = htons(ARTNET_PORT);
    inet_pton(AF_INET, ARTNET_TARGET_IP, &artnet_addr.sin_addr);

    memset(&whisper_addr, 0, sizeof(whisper_addr));
    whisper_addr.sin_family = AF_INET;
    whisper_addr.sin_port = htons(WHISPER_PCM_PORT);
    inet_pton(AF_INET, WHISPER_TARGET_IP, &whisper_addr.sin_addr);

    // مقبس غير معطّل (Non-blocking) لاستقبال أوامر الألوان على المنفذ 8766
    ctrl_sock = socket(AF_INET, SOCK_DGRAM, 0);
    int flags = fcntl(ctrl_sock, F_GETFL, 0);
    fcntl(ctrl_sock, F_SETFL, flags | O_NONBLOCK);

    struct sockaddr_in ctrl_addr = {0};
    ctrl_addr.sin_family = AF_INET;
    ctrl_addr.sin_port = htons(THEME_CTRL_PORT);
    ctrl_addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(ctrl_sock, (struct sockaddr *)&ctrl_addr, sizeof(ctrl_addr)) < 0) {
        perror("bind ctrl_sock");
        exit(1);
    }

    memset(&dmx_pkt, 0, sizeof(dmx_pkt));
    memcpy(dmx_pkt.id, "Art-Net\0", 8);
    dmx_pkt.opcode      = ARTNET_OPCODE_DMX;
    dmx_pkt.prot_ver_hi = 0;
    dmx_pkt.prot_ver_lo = 14;
    dmx_pkt.universe    = ARTNET_UNIVERSE;
    dmx_pkt.length      = htons(512);
}

static inline void send_artnet_frame(float intensity) {
    float clamped = fminf(fmaxf(intensity, 0.0f), 1.0f);
    uint32_t theme = atomic_load_explicit(&active_theme, memory_order_relaxed);

    uint8_t r      = (uint8_t)((theme >> 24) & 0xFF);
    uint8_t g      = (uint8_t)((theme >> 16) & 0xFF);
    uint8_t b      = (uint8_t)((theme >> 8)  & 0xFF);
    uint8_t strobe = (uint8_t)(theme & 0xFF);

    dmx_pkt.sequence = dmx_seq++;
    if (dmx_seq == 0) dmx_seq = 1;

    // خريطة قنوات DMX512
    dmx_pkt.data[0] = (uint8_t)(clamped * 255.0f);      // Ch 1: Master Dimmer
    dmx_pkt.data[1] = (uint8_t)(r * clamped);           // Ch 2: Red
    dmx_pkt.data[2] = (uint8_t)(g * clamped);           // Ch 3: Green
    dmx_pkt.data[3] = (uint8_t)(b * clamped);           // Ch 4: Blue
    dmx_pkt.data[4] = (clamped > 0.1f) ? strobe : 0;    // Ch 5: Strobe Rate

    sendto(udp_sock, &dmx_pkt, sizeof(dmx_pkt), MSG_DONTWAIT,
           (struct sockaddr *)&artnet_addr, sizeof(artnet_addr));
    atomic_fetch_add_explicit(&total_artnet_pkts, 1, memory_order_relaxed);
}

static int audio_callback(const void *inputBuffer, void *outputBuffer,
                          unsigned long framesPerBuffer,
                          const PaStreamCallbackTimeInfo *timeInfo,
                          PaStreamCallbackFlags statusFlags,
                          void *userData) {
    (void)outputBuffer; (void)timeInfo; (void)statusFlags; (void)userData;
    const float *in = (const float *)inputBuffer;
    if (!in) return paContinue;

    size_t w_idx = atomic_load_explicit(&audio_ring.write_idx, memory_order_relaxed);
    double sum_sq = 0.0;
    for (unsigned long i = 0; i < framesPerBuffer; i++) {
        float s = in[i];
        sum_sq += (double)(s * s);
        audio_ring.buffer[w_idx & (RING_BUFFER_SIZE - 1)] = s;
        w_idx++;
    }
    atomic_store_explicit(&audio_ring.write_idx, w_idx, memory_order_release);

    float rms = (float)sqrt(sum_sq / (double)framesPerBuffer);
    samples_since_beat += framesPerBuffer;

    if (rms >= BEAT_THRESHOLD && samples_since_beat >= COOLDOWN_SAMPLES) {
        samples_since_beat = 0;
        pulse_envelope = 1.0f;
        atomic_fetch_add_explicit(&total_beats, 1, memory_order_relaxed);
    }

    if (pulse_envelope > 0.01f) {
        send_artnet_frame(pulse_envelope);
        pulse_envelope *= 0.72f;
        if (pulse_envelope <= 0.01f) {
            pulse_envelope = 0.0f;
            send_artnet_frame(0.0f);
        }
    }

    if (rms >= VAD_THRESHOLD) {
        vad_hangover = VAD_HANGOVER_FRAMES;
    }

    if (vad_hangover > 0) {
        vad_hangover--;
        sendto(udp_sock, in, framesPerBuffer * sizeof(float), MSG_DONTWAIT,
               (struct sockaddr *)&whisper_addr, sizeof(whisper_addr));
        atomic_fetch_add_explicit(&total_pcm_pkts, 1, memory_order_relaxed);
    }

    return paContinue;
}

int main(void) {
    init_sockets();
    PaError err = Pa_Initialize();
    if (err != paNoError) return 1;

    PaStream *stream = NULL;
    err = Pa_OpenDefaultStream(&stream, 1, 0, paFloat32, SAMPLE_RATE, FRAMES_PER_BUFFER, audio_callback, NULL);
    if (err != paNoError) { Pa_Terminate(); return 1; }

    Pa_StartStream(stream);
    printf("Niyah.engine DMX + Audio Core Active:\n");
    printf("  -> Art-Net Out   : %s:%d (Ch1:Dim, Ch2:R, Ch3:G, Ch4:B, Ch5:Strobe)\n", ARTNET_TARGET_IP, ARTNET_PORT);
    printf("  -> Whisper PCM   : %s:%d\n", WHISPER_TARGET_IP, WHISPER_PCM_PORT);
    printf("  -> Theme Control : 127.0.0.1:%d\n\n", THEME_CTRL_PORT);

    uint64_t last_beats = 0;
    uint8_t cmd_buf[4];

    while (1) {
        nanosleep(&(struct timespec){0, 20000000L}, NULL); // 20ms poll

        // فحص أوامر تغيير الألوان الواردة من Whisper
        ssize_t n = recvfrom(ctrl_sock, cmd_buf, sizeof(cmd_buf), 0, NULL, NULL);
        if (n == 4) {
            uint32_t packed = ((uint32_t)cmd_buf[0] << 24) |
                              ((uint32_t)cmd_buf[1] << 16) |
                              ((uint32_t)cmd_buf[2] << 8)  |
                              ((uint32_t)cmd_buf[3]);
            atomic_store_explicit(&active_theme, packed, memory_order_relaxed);
            printf("[DMX THEME SWITCH] RGB=(%u, %u, %u) | Strobe=%u\n",
                   cmd_buf[0], cmd_buf[1], cmd_buf[2], cmd_buf[3]);
        }

        uint64_t beats    = atomic_load_explicit(&total_beats, memory_order_relaxed);
        uint64_t art_pkts = atomic_load_explicit(&total_artnet_pkts, memory_order_relaxed);
        if (beats != last_beats) {
            printf("[BEAT #%lu] Art-Net Pkts: %lu\n", beats, art_pkts);
            last_beats = beats;
        }
    }
}
