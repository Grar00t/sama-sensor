# Sync accuracy - sama-sensor
Frame from log = median(Time diff). Old log = 1000ms, new 16ms log = 16ms.
Metric: dt = Time[i] - Time[i-1], jitter = stdev(dt), drift = mean(dt) - median(dt).
Target: jitter < 5ms, max < 30ms over median.
Measure: python3 tools/sync_measure.py
live_sys.py now writes real dt in ms, not 0.00.
