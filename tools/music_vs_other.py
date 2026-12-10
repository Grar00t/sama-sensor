import csv, statistics
from collections import Counter
rows=list(csv.DictReader(open("/home/user/tarab_sensor/live_events.tsv"), delimiter="\t"))
for r in rows: r["sfm"]=float(r["sfm"]); r["crest"]=float(r["crest"]); r["rms"]=float(r["rms"]); r["cent"]=float(r["cent"])
def label(r):
    if r["rms"] < 0.02: return "SILENCE_NOISE"
    if r["sfm"] < 0.20 and r["crest"] < 8: return "MUSIC"
    if r["sfm"] > 0.55 or r["crest"] > 25: return "NON_MUSIC"
    return "MIXED"
print(Counter(label(r) for r in rows))
print(f"total={len(rows)} sfm_mean={statistics.mean([r['sfm'] for r in rows]):.2f} crest_mean={statistics.mean([r['crest'] for r in rows]):.1f} crest_max={max(r['crest'] for r in rows):.1f}")
print("v2: MUSIC sfm<0.20 crest<8 | NON_MUSIC sfm>0.55 or crest>25 | else MIXED")
