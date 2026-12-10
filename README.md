# sama-sensor
C11 live system-audio sensor. 48kHz full spectrum, PipeWire monitor.

## Quick Start
```bash
git clone https://github.com/Grar00t/sama-sensor.git
cd sama-sensor
sudo apt install -y libportaudio2 portaudio19-dev
pactl set-default-source alsa_output.pci-0000_00_1f.3.analog-stereo.monitor
make
./live_sync 2>/dev/null
What it prints
0.00s [LIVE_SYS] MUSIC MID_MELODY rms=0.08 cent-1:1.20k peak=0.84k sfm=0.25 crest=2.8 dt=16.0ms sync_err=+0.3ms
    Time white, [LIVE_SYS] + label cyan, values yellow, sync_err green <2ms / red >=2ms
    dt = wall time between 768-sample blocks, target 16.0ms
    sync_err = dt - 16.0ms, target <2ms
    MUSIC: sfm<0.20 and crest<8 | NON_MUSIC: sfm>0.55 or crest>25 | else MIXED | rms<0.02 SILENCE_NOISE

Weights (optional, privacy-first)

Default OFF, no network. To enable after a duration:
WEIGHTS_URL=https://example.com/sama-weights.bin WEIGHTS_SHA256=<pin-from-source> WEIGHTS_AFTER_SEC=86400 ./tools/fetch_weights.sh
./live_sync 2>/dev/null
See docs/WEIGHTS.md. Download only, never upload audio, SHA-256 verified.

Files
src/live_sync.c - C11 live sync, ring 768, FFT 1024, magnitude centroid/sfm/peak 20Hz-16kHz, DC removed
src/sama.c - old listener 48kHz 1024, RMS + Art-Net 6454 + PCM 8765
tools/fetch_weights.sh - weights gate after duration
tools/sync_measure.py - measure jitter from log
Notes
ALSA / jack errors are normal, hide with 2>/dev/null
Stop with Ctrl+C
