import re, sys, statistics
path=sys.argv[1] if len(sys.argv)>1 else "/home/user/tarab_sensor/live_sys.log"
dts=[]
for line in open(path, errors="ignore"):
    m=re.search(r"dt=([\d\.]+)ms", line)
    if m: dts.append(float(m.group(1)))
print(f"frames={len(dts)} mean_dt={statistics.mean(dts):.2f}ms stdev={statistics.pstdev(dts):.2f}ms max={max(dts):.2f}ms min={min(dts):.2f}ms")
print(f"sync_error_vs_16ms mean={statistics.mean(dts)-16.0:.2f}ms jitter={statistics.pstdev(dts):.2f}ms")
print("target: mean drift < 2ms, jitter < 5ms, max < 30ms")
