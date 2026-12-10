#include "sync.h"
#include <math.h>
void sama_sync_init(SamaSync *s){ s->first_wall_ns=0; s->first_audio_ns=0; s->frames=0; s->err_sum=0; s->err_sq_sum=0; s->max_err_ms=0; }
double sama_sync_error_ms(SamaSync *s, int64_t audio_ns, int64_t wall_ns, int64_t frame_ns){
  if(s->frames==0){ s->first_wall_ns=wall_ns; s->first_audio_ns=audio_ns; }
  int64_t expect_wall = s->first_wall_ns + (audio_ns - s->first_audio_ns);
  double err_ms = (double)(wall_ns - expect_wall) / 1000000.0;
  s->frames++; s->err_sum += err_ms; s->err_sq_sum += err_ms*err_ms;
  double a = err_ms < 0 ? -err_ms : err_ms; if(a > s->max_err_ms) s->max_err_ms = a;
  (void)frame_ns; return err_ms;
}
