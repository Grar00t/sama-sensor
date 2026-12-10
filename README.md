# sama-sensor
C11 live system-audio sensor. 48kHz full spectrum, PipeWire monitor. HYBRID - works on any device.

## Quick Start

    git clone https://github.com/Grar00t/sama-sensor.git
    cd sama-sensor
    sudo apt install -y libportaudio2 portaudio19-dev
    make
    ./live_sync 2>/dev/null
    SAMA_MODE=handcrafted ./live_sync 2>/dev/null
    SAMA_MODE=auto ./live_sync 2>/dev/null

## HYBRID - freedom of choice
Core always works handcrafted. Weights optional, never required. See docs/HYBRID.md

## Weights (optional)
    WEIGHTS_URL=https://example.com/sama-weights.bin WEIGHTS_SHA256=<pin> WEIGHTS_AFTER_SEC=86400 ./tools/fetch_weights.sh
Download only, never upload audio, SHA-256 verified.
