import subprocess, wave, numpy as np, time, os
CHUNK="/tmp/tarab_chunk.wav"
LOG="/home/user/tarab_sensor/live_events.tsv"
if not os.path.exists(LOG):
    open(LOG,"w").write("time_s\tlabel\trms\tcent\tpeak\tsfm\tcrest\n")
t0=time.time()
while True:
    try:
        subprocess.run(["timeout","1","pw-record","--target","57","--rate","48000","--channels","1",CHUNK], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        w=wave.open(CHUNK)
        n=w.getnframes(); sr=w.getframerate()
        d=np.frombuffer(w.readframes(n), dtype=np.int16).astype(float)/32768.0
        w.close()
        if len(d)==0:
            continue
        rms=float(np.sqrt(np.mean(d*d)))
        win=d*np.hanning(len(d))
        spec=np.abs(np.fft.rfft(win))
        freqs=np.fft.rfftfreq(len(d), 1/sr)
        cent=float(np.sum(freqs*spec)/ (np.sum(spec)+1e-9))
        peak=float(freqs[np.argmax(spec)])
        geo=float(np.exp(np.mean(np.log(spec+1e-9))))
        arith=float(np.mean(spec)+1e-9)
        sfm=float(geo/arith)
        crest=float(np.max(np.abs(d))/(rms+1e-9))
        if rms < 0.02:
            label="NOISE"
        elif cent > 4000:
            label="HIGH_BRIGHT"
        else:
            label="MID_MELODY"
        el=time.time()-t0
        line=f"Time: {el:.2f}s [LIVE_SYS] {label} rms={rms:.4f} cent-1:{cent/1000:.2f}k peak={peak/1000:.2f}k sfm={sfm:.2f} crest={crest:.1f} dt=0.00"
        print(line, flush=True)
        open(LOG,"a").write(f"{el:.2f}\t{label}\t{rms:.4f}\t{cent:.1f}\t{peak:.1f}\t{sfm:.2f}\t{crest:.1f}\n")
    except Exception as e:
        print(f"ERR {e}", flush=True)
        time.sleep(1)
