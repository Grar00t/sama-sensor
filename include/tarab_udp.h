/* tarab_udp.h - sequenced framing for live PCM / event streams over UDP. Freestanding: only <stdint.h>/<stddef.h>, no malloc.
 * UDP can drop, DUPLICATE and reorder datagrams; a raw float stream cannot tell. This header fixes that:
 *   packet = 28-byte little-endian header + payload (float32 mono @16 kHz, or any bytes)
 *   header = magic "TRB1" | stream_id | seq | payload_bytes | sample_pos (u64) | crc32(header[0..23] + payload)
 * Receiver policy (documented, tested): IN-ORDER ONLY. A datagram is delivered at most once, in order.
 *   duplicate -> dropped (counted)   late/reordered -> dropped (counted; the DSP clock already moved on)
 *   gap       -> receiver is told how many samples of silence to feed so the DSP clock stays exact
 *   bad crc / foreign stream -> dropped (counted); a bad packet is just a loss, never delivered. */
#ifndef TARAB_UDP_H
#define TARAB_UDP_H
#include <stddef.h>
#include <stdint.h>

#define TUDP_HDR 28u
#define TUDP_MAGIC 0x31425254u /* 'T','R','B','1' little-endian */

static inline uint32_t tudp_crc32(const uint8_t *a, size_t na, const uint8_t *b, size_t nb) {
    uint32_t c = 0xFFFFFFFFu;
    for (size_t i = 0; i < na + nb; i++) { c ^= i < na ? a[i] : b[i - na]; for (int k = 0; k < 8; k++) c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1u))); }
    return ~c;
}
static inline void tudp_put32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24); }
static inline uint32_t tudp_get32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }

/* Writes header+payload into out (capacity >= TUDP_HDR+n). Returns total length. */
static inline size_t tudp_pack(uint8_t *out, uint32_t stream_id, uint32_t seq, uint64_t sample_pos, const uint8_t *payload, size_t n) {
    tudp_put32(out, TUDP_MAGIC); tudp_put32(out + 4, stream_id); tudp_put32(out + 8, seq); tudp_put32(out + 12, (uint32_t)n);
    tudp_put32(out + 16, (uint32_t)sample_pos); tudp_put32(out + 20, (uint32_t)(sample_pos >> 32));
    for (size_t i = 0; i < n; i++) out[TUDP_HDR + i] = payload[i];
    tudp_put32(out + 24, tudp_crc32(out, 24, out + TUDP_HDR, n));
    return TUDP_HDR + n;
}

typedef enum { TUDP_OK = 0, TUDP_DUP, TUDP_LATE, TUDP_BAD, TUDP_FOREIGN } tudp_verdict_t;
typedef struct {
    uint32_t stream_id, next_seq; int started; uint64_t next_pos; uint8_t seen[32]; /* 256-seq recent window */
    uint64_t n_ok, n_dup, n_late, n_bad, n_foreign, gap_pkts, gap_samples;
} tudp_rx_t;

static inline void tudp_rx_init(tudp_rx_t *r) { uint8_t *p = (uint8_t *)r; for (size_t i = 0; i < sizeof *r; i++) p[i] = 0; }

/* Feed one datagram. On TUDP_OK: payload and plen point inside pkt; *fill_samples = silence to feed BEFORE the payload (0 if none). */
static inline tudp_verdict_t tudp_rx_feed(tudp_rx_t *r, const uint8_t *pkt, size_t len, const uint8_t **payload, size_t *plen, uint64_t *fill_samples) {
    *fill_samples = 0;
    if (len < TUDP_HDR || tudp_get32(pkt) != TUDP_MAGIC) { r->n_bad++; return TUDP_BAD; }
    uint32_t n = tudp_get32(pkt + 12);
    if (n > len - TUDP_HDR || tudp_crc32(pkt, 24, pkt + TUDP_HDR, n) != tudp_get32(pkt + 24)) { r->n_bad++; return TUDP_BAD; }
    uint32_t sid = tudp_get32(pkt + 4), seq = tudp_get32(pkt + 8);
    uint64_t pos = (uint64_t)tudp_get32(pkt + 16) | (uint64_t)tudp_get32(pkt + 20) << 32;
    if (!r->started) { r->started = 1; r->stream_id = sid; r->next_seq = seq; r->next_pos = pos; }
    else if (sid != r->stream_id) { r->n_foreign++; return TUDP_FOREIGN; }
    int32_t d = (int32_t)(seq - r->next_seq);
    if (d < 0) {
        if (d < -256) { r->n_late++; return TUDP_LATE; }
        if (r->seen[(seq >> 3) & 31] & (1u << (seq & 7))) { r->n_dup++; return TUDP_DUP; }
        r->n_late++; return TUDP_LATE;
    }
    for (int32_t k = 0; k < d && k < 256; k++) { uint32_t s = r->next_seq + (uint32_t)k; r->seen[(s >> 3) & 31] &= (uint8_t)~(1u << (s & 7)); }
    if (d >= 256) for (int i = 0; i < 32; i++) r->seen[i] = 0;
    r->seen[(seq >> 3) & 31] |= (uint8_t)(1u << (seq & 7));
    if (d > 0) { r->gap_pkts += (uint64_t)d; if (pos > r->next_pos) { *fill_samples = pos - r->next_pos; r->gap_samples += *fill_samples; } }
    r->next_seq = seq + 1; r->next_pos = pos + n / 4u; r->n_ok++;
    *payload = pkt + TUDP_HDR; *plen = n; return TUDP_OK;
}
#endif
