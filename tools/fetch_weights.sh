#!/bin/sh
# sama weights gate - download only, never upload audio
# Usage: WEIGHTS_URL=... WEIGHTS_SHA256=... WEIGHTS_AFTER_SEC=86400 ./tools/fetch_weights.sh
set -eu
CACHE="$HOME/.cache/sama"
mkdir -p "$CACHE/weights"
FIRST="$CACHE/first_run"
[ -f "$FIRST" ] || date +%s > "$FIRST"
NOW=$(date +%s); FIRST_T=$(cat "$FIRST")
AFTER=${WEIGHTS_AFTER_SEC:-86400}
ELAPSED=$((NOW - FIRST_T))
if [ "$ELAPSED" -lt "$AFTER" ]; then echo "[WEIGHTS] WAIT $((AFTER - ELAPSED))s left, no download"; exit 0; fi
if [ -z "${WEIGHTS_URL:-}" ] || [ -z "${WEIGHTS_SHA256:-}" ]; then echo "[WEIGHTS] OFF - set WEIGHTS_URL + WEIGHTS_SHA256 to enable"; exit 0; fi
OUT="$CACHE/weights/sama-weights.bin"
[ -f "$OUT" ] && echo "[WEIGHTS] READY $OUT" && exit 0
# jitter 0-3600s to break install-time correlation
sleep $((RANDOM % 3600)) 2>/dev/null || sleep 60
TMP="$OUT.tmp"
curl -L --fail --max-time 300 "$WEIGHTS_URL" -o "$TMP"
echo "$WEIGHTS_SHA256  $TMP" | sha256sum -c - || { rm -f "$TMP"; echo "[WEIGHTS] SHA MISMATCH - discarded"; exit 1; }
chmod 600 "$TMP"; mv "$TMP" "$OUT"
echo "[WEIGHTS] READY $OUT"
