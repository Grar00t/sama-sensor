#ifndef SAMA_SYNC_H
#define SAMA_SYNC_H
#include <stdint.h>
typedef struct { int64_t first_wall_ns; int64_t first_audio_ns; int64_t frames; double err_sum; double err_sq_sum; double max_err_ms; } SamaSync;
void sama_sync_init(SamaSync *s);
double sama_sync_error_ms(SamaSync *s, int64_t audio_ns, int64_t wall_ns, int64_t frame_ns);
#endif
