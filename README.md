# sama-sensor

C11 live system-audio sensor.

Listens to system audio from PipeWire monitor, at 48kHz full spectrum.
No mic-only mode. No downsampling to 16kHz.

- `src/sama.c` - C11 listener, 48000Hz, 1024 frames, RMS + Art-Net 6454 + PCM 8765 + Theme 8766
- `live_sys.py` - Python helper for live features: rms / centroid / peak / sfm / crest, labels MID_MELODY / HIGH_BRIGHT / NOISE

Build:
gcc src/sama.c -o sama -lportaudio -lm

Run:
./sama
