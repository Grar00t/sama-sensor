# Music vs non-music rule (live_sync)

Hand-set rule in `src/live_sync.c`, not trained and not measured against labelled clips:

- rms < 0.02 -> SILENCE_NOISE
- sfm < 0.20 and crest < 8 -> MUSIC
- sfm > 0.55 or crest > 25 -> NON_MUSIC
- otherwise -> MIXED

`live_sys_c` has its own classifier. To count labels in an old log: `python3 tools/music_vs_other.py live_events.tsv`
