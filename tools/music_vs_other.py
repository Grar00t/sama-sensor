import csv, statistics
rows=list(csv.DictReader(open("/home/user/tarab_sensor/live_events.tsv"), delimiter="\t"))
for r in rows: r["sfm"]=float(r["sfm"]); r["crest"]=float(r["crest"]); r["rms"]=float(r["rms"]); r["cent"]=float(r["cent"])
def label(r):
    if r["rms"] < 0.02: return "SILENCE_NOISE"
    if r["sfm"] < 0.50 and r["crest"] < 20: return "MUSIC"
    return "NON_MUSIC"
from collections import Counter
print(Counter(label(r) for r in rows))
print(f"total={len(rows)} music={sum(1 for r in rows if label(r)=='MUSIC')} non_music={sum(1 for r in rows if label(r)=='NON_MUSIC')} silence_noise={sum(1 for r in rows if label(r)=='SILENCE_NOISE')}")
print(f"music sfm mean={statistics.mean([r['sfm'] for r in rows if label(r)=='MUSIC']) if any(label(r)=='MUSIC' for r in rows) else 0:.2f}")
