#include "tarab_udp.h"
#include <stdio.h>

static int fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); fails++; } } while (0)

static size_t mk(uint8_t *out, uint32_t sid, uint32_t seq, uint64_t pos, size_t nsamp) {
    uint8_t pl[256];
    for (size_t i = 0; i < nsamp * 4u; i++) pl[i] = (uint8_t)(seq + i);
    return tudp_pack(out, sid, seq, pos, pl, nsamp * 4u);
}

int main(void) {
    uint8_t p[TUDP_HDR + 256];
    const uint8_t *pay = NULL;
    size_t plen = 0, n;
    uint64_t fill = 0;
    tudp_rx_t r;

    tudp_rx_init(&r);
    n = mk(p, 7, 0, 0, 16);
    CHECK(n == TUDP_HDR + 64);
    CHECK(tudp_rx_feed(&r, p, n, &pay, &plen, &fill) == TUDP_OK);
    CHECK(plen == 64 && fill == 0 && pay[0] == 0 && pay[5] == 5);

    n = mk(p, 7, 1, 16, 16);
    CHECK(tudp_rx_feed(&r, p, n, &pay, &plen, &fill) == TUDP_OK && fill == 0);
    CHECK(tudp_rx_feed(&r, p, n, &pay, &plen, &fill) == TUDP_DUP);   /* same packet twice */
    CHECK(r.n_dup == 1);

    n = mk(p, 7, 3, 48, 16);                                          /* seq 2 lost */
    CHECK(tudp_rx_feed(&r, p, n, &pay, &plen, &fill) == TUDP_OK);
    CHECK(fill == 16 && r.gap_pkts == 1 && r.gap_samples == 16);     /* 16 samples of silence */

    n = mk(p, 7, 2, 32, 16);                                          /* seq 2 arrives late */
    CHECK(tudp_rx_feed(&r, p, n, &pay, &plen, &fill) == TUDP_LATE);

    n = mk(p, 9, 4, 64, 16);                                          /* other stream */
    CHECK(tudp_rx_feed(&r, p, n, &pay, &plen, &fill) == TUDP_FOREIGN);

    n = mk(p, 7, 4, 64, 16);
    p[TUDP_HDR + 3] ^= 0xFF;                                          /* corrupt payload */
    CHECK(tudp_rx_feed(&r, p, n, &pay, &plen, &fill) == TUDP_BAD);
    CHECK(tudp_rx_feed(&r, p, 10, &pay, &plen, &fill) == TUDP_BAD);  /* shorter than header */
    n = mk(p, 7, 4, 64, 16);
    CHECK(tudp_rx_feed(&r, p, n - 4, &pay, &plen, &fill) == TUDP_BAD); /* truncated */
    CHECK(tudp_rx_feed(&r, p, n, &pay, &plen, &fill) == TUDP_OK && fill == 0);

    tudp_rx_init(&r);                                                 /* 64-bit sample position */
    n = mk(p, 7, 10, 0x100000010ull, 16);
    CHECK(tudp_rx_feed(&r, p, n, &pay, &plen, &fill) == TUDP_OK);
    n = mk(p, 7, 11, 0x100000020ull, 16);
    CHECK(tudp_rx_feed(&r, p, n, &pay, &plen, &fill) == TUDP_OK && fill == 0);

    printf("test_udp: %s\n", fails ? "FAILED" : "ok");
    return fails ? 1 : 0;
}
