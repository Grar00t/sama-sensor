# sama-sensor

C11 audio sensors for Linux. All processing is local. No network calls except UDP to 127.0.0.1.

## Build

    sudo apt install -y libportaudio2 portaudio19-dev
    make          # live_sync, listener_16k, trb1_capture, live_sys_c
    make test     # UDP framing and start/stop (VAD) tests

## Programs

- `live_sync` - reads the default input device (tries 48 kHz, then 44.1, then 16), 16 ms frames. Prints rms, spectral centroid, peak frequency, spectral flatness (sfm), crest and a label: SILENCE_NOISE / MUSIC / MIXED / NON_MUSIC. The label rule is in docs/MUSIC_VS_OTHER.md. Exits with code 1 if no input device opens.
- `listener_16k` - reads the default input at 16 kHz and runs the start/stop detector (`include/niyah_vad.h`). Sends a light pulse (ArtNet DMX) to 127.0.0.1:6454 and the audio to 127.0.0.1:8765. Listens for theme control on 8766.
  - `--trb1` wraps the audio in TRB1 packets (`include/tarab_udp.h`): numbered and checksummed. Without it the audio goes out as raw float32.
  - `--continuous` needs `--trb1`.
  - `NIYAH_VAD_THRESHOLD=0.02` sets the start threshold (default 0.012).
- `trb1_capture` - receives TRB1 packets on 127.0.0.1:8765, cuts speech into clips and writes WAV files plus `segments.jsonl` into `captures/`. See `./trb1_capture --help`.
- `live_sys_c` - reads 16-bit mono PCM from stdin: `./live_sys_c [sample_rate] [tsv_path] < audio.raw`. Appends one feature row per 4096 samples to the TSV and refuses to append if the file has a different header.

Example: speech clips from the microphone

    ./trb1_capture &
    ./listener_16k --trb1

## Optional: niyah_live_sync

Turns TRB1 audio into DUM/TAK rhythm events for the Niyah engine. Needs the NATIVE repo's engine built, so it is not part of `make`:

    make niyah_live_sync NIYAH_INC=/path/to/NATIVE/engine/include NIYAH_LIB=/path/to/libniyah.a

## Not built

`src/sama.c` and `src/sync.c` are not in the Makefile.
