# HYBRID - sama-sensor
Principle: freedom of choice. No important function tied to one job, one device, one model, one network.
- Core always works: handcrafted rms/cent/sfm/crest, no weights, no network, no GPU.
- Weights only improve: MLP 4->16->3 if file exists and valid, else fallback HAND. YAMNet if built, else fallback HAND.
- Audio hybrid: try 48k, fallback 44.1k, fallback 16k.
- Mode: SAMA_MODE=auto (default) / handcrafted / mlp / yamnet. SAMA_WEIGHTS=path override.
- Low-capability devices: HAND mode is full product, not demo. High-capability: MLP/YAMNet add accuracy.
