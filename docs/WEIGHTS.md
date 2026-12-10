# Weights - sama-sensor, privacy-first
Default: OFF. No network, no download, handcrafted features only (rms, cent, sfm, crest).
Opt-in: WEIGHTS_URL + WEIGHTS_SHA256 + WEIGHTS_AFTER_SEC
Example: WEIGHTS_AFTER_SEC=86400 = 24h, 3600 = 1h, 604800 = 7d
Flow: first_run -> wait AFTER + jitter 0-60min -> curl HTTPS once -> sha256sum verify -> chmod 600 -> ~/.cache/sama/weights/sama-weights.bin
Privacy: download only, never upload audio. Inference local. If SHA mismatches, file discarded.
Options:
- Light (recommended, C11 pure): tiny MLP 4->16->3 on 4 features, few KB, no dependency.
- Heavy (optional): YAMNet INT8 ~4MB, 521 AudioSet classes, needs TFLite Micro.
  Source: https://storage.googleapis.com/audioset/yamnet.h5 - pin SHA from official source, do not hardcode unverified SHA.
Manual: download weights on another network, copy to ~/.cache/sama/weights/sama-weights.bin, sensor will print READY.
