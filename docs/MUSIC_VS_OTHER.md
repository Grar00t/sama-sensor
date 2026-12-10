# Music vs non-music - sama-sensor

Rule v1, no training yet, measured from live_events.tsv:
- rms < 0.02 -> SILENCE_NOISE
- sfm < 0.50 and crest < 20 -> MUSIC
- else -> NON_MUSIC (speech, noise, mixed)

Why: music has low spectral flatness (peaks) and stable crest. Speech/noise has higher flatness and spiky crest.
Check: python3 tools/music_vs_other.py
Next: collect labeled 10s clips MUSIC / NON_MUSIC / SILENCE_NOISE, then replace rule with C classifier using same features.
