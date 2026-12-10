import re, statistics
path="/home/user/tarab_sensor/live_sys.log"
times=[]
for line in open(path, errors="ignore"):
    m=re.search(r"Time:\s*([\d\.]+)s", line)
    if m: times.append(float(m.group(1)))
diffs=[(times[i]-times[i-1])*1000.0 for i in range(1,len(times)) if 0 < (times[i]-times[i-1])*1000 < 5000]
print(f"frames={len(times)} diffs={len(diffs)}")
if diffs:
    print(f"mean_dt={statistics.mean(diffs):.1f}ms median={statistics.median(diffs):.1f}ms jitter_stdev={statistics.pstdev(diffs):.2f}ms max={max(diffs):.1f}ms min={min(diffs):.1f}ms")
    print(f"expected_frame={statistics.median(diffs):.1f}ms drift_vs_median={statistics.mean(diffs)-statistics.median(diffs):.2f}ms")
    print("target: jitter < 5ms, max < 30ms over median")
else:
    print("no Time diffs found")
