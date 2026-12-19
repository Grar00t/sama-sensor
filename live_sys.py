import subprocess, wave, numpy as np, time, os

CHUNK = "/tmp/tarab_chunk.wav"
TMP_CHUNK = "/tmp/tarab_chunk_next.wav"
LOG = "/home/user/tarab_sensor/live_events.tsv"

if not os.path.exists(LOG):
    with open(LOG, "w", encoding="utf-8") as f:
        f.write("time_s\tlabel\trms\tcent\tpeak\tsfm\tcrest\n")

t0 = time.time()
prev = time.time()

while True:
    try:
        subprocess.run(
            ["timeout", "1.1", "pw-record", "--target", "57", "--rate", "48000", "--channels", "1", TMP_CHUNK],
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
            check=False,
        )
        if not os.path.exists(TMP_CHUNK) or os.path.getsize(TMP_CHUNK) <= 44:
            time.sleep(0.2)
            continue

        os.replace(TMP_CHUNK, CHUNK)
        with wave.open(CHUNK, "rb") as w:
            n = w.getnframes()
            sr = w.getframerate()
            ch = w.getnchannels()
            sw = w.getsampwidth()
            if n <= 0 or sr <= 0 or sw != 2:
                continue
            raw = w.readframes(n)

        d = np.frombuffer(raw, dtype=np.int16).astype(np.float64) / 32768.0
        if ch > 1:
            d = d.reshape(-1, ch).mean(axis=1)
        if d.size < 64:
            continue

        now = time.time()
        dt_ms = (now - prev) * 1000.0
        prev = now

        rms = float(np.sqrt(np.mean(d * d)))
        win = d * np.hanning(d.size)
        spec = np.abs(np.fft.rfft(win))
        freqs = np.fft.rfftfreq(d.size, 1.0 / sr)
        spec_sum = float(np.sum(spec)) + 1e-9
        cent = float(np.sum(freqs * spec) / spec_sum)
        peak = float(freqs[int(np.argmax(spec))])
        geo = float(np.exp(np.mean(np.log(spec + 1e-9))))
        arith = float(np.mean(spec)) + 1e-9
        sfm = float(geo / arith)
        crest = float(np.max(np.abs(d)) / (rms + 1e-9))

        label = "NOISE" if rms < 0.015 else ("HIGH_BRIGHT" if cent > 3800 else "MID_MELODY")
        el = time.time() - t0
        line = (
            f"Time: {el:.2f}s [LIVE_SYS] {label} rms={rms:.4f} "
            f"cent-1:{cent/1000:.2f}k peak={peak/1000:.2f}k sfm={sfm:.2f} "
            f"crest={crest:.1f} dt={dt_ms:.1f}ms"
        )
        print(line, flush=True)
        with open(LOG, "a", encoding="utf-8") as f:
            f.write(f"{el:.2f}\t{label}\t{rms:.4f}\t{cent:.1f}\t{peak:.1f}\t{sfm:.2f}\t{crest:.1f}\n")
    except wave.Error as e:
        print(f"WAV_SKIP {e}", flush=True)
        time.sleep(0.2)
    except Exception as e:
        print(f"ERR {e}", flush=True)
        time.sleep(0.5)
