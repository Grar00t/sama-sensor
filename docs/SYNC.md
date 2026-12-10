# Sync accuracy - sama-sensor

Frame = 16.0ms at 48kHz (768 samples).

Metric:
- dt = wall_time(now) - wall_time(prev)
- sync_error = dt - 16.0ms
- jitter = stdev(dt)
- drift = mean(dt) - 16.0ms

Target: drift < 2ms, jitter < 5ms, max < 30ms.
Measure: python3 tools/sync_measure.py ~/tarab_sensor/live_sys.log
C: sama_sync_error_ms() in src/sync.c, call it per callback with audio_ns + wall_ns from clock_gettime(CLOCK_MONOTONIC).
