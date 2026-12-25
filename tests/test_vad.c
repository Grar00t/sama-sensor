#include "niyah_vad.h"
#include <math.h>
#include <stdio.h>

static int fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); fails++; } } while (0)

static float buf[160];
static niyah_vad_result_t frame(niyah_vad_t *v, float amp) {   /* square wave: rms == amp */
    for (int i = 0; i < 160; i++) buf[i] = (i & 1) ? amp : -amp;
    return niyah_vad_process_frame(v, buf, 160);
}

int main(void) {
    niyah_vad_t v;
    niyah_vad_result_t r;
    niyah_vad_init(&v, NULL);

    for (int i = 0; i < 50; i++) { r = frame(&v, 0.001f); CHECK(r.active == 0); }

    r = frame(&v, 0.1f);                      /* needs 2 loud frames to open */
    CHECK(r.active == 0 && r.transition == 0);
    r = frame(&v, 0.1f);
    CHECK(r.active == 1 && r.transition == 1);
    for (int i = 0; i < 5; i++) { r = frame(&v, 0.1f); CHECK(r.active == 1 && r.in_hangover == 0); }

    for (int i = 0; i < 12; i++) { r = frame(&v, 0.001f); CHECK(r.active == 1 && r.in_hangover == 1); }
    r = frame(&v, 0.001f);                    /* hangover of 12 frames, then close */
    CHECK(r.active == 0 && r.transition == -1);

    r = frame(&v, 0.1f);                      /* single spike does not open */
    CHECK(r.active == 0);
    r = frame(&v, 0.001f);
    CHECK(r.active == 0);

    for (int i = 0; i < 160; i++) buf[i] = NAN;
    r = niyah_vad_process_frame(&v, buf, 160);
    CHECK(r.nonfinite_count == 160 && r.rms == 0.0f && r.active == 0);

    niyah_vad_reset(&v);                      /* floor climbs under steady noise */
    for (int i = 0; i < 2000; i++) { r = frame(&v, 0.01f); CHECK(r.active == 0); }
    CHECK(r.noise_floor > 0.009f);
    for (int i = 0; i < 5; i++) { r = frame(&v, 0.02f); CHECK(r.active == 0); }

    printf("test_vad: %s\n", fails ? "FAILED" : "ok");
    return fails ? 1 : 0;
}
