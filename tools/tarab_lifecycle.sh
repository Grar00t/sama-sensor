#!/usr/bin/env bash
# tarab_lifecycle.sh - closed-loop life cycle for a self-training model (NIYAH tools). One cycle:
#   new stream bytes -> curate (artifacts, tempo grid, near-dup removal, no-leak split) -> atomic corpus generation
#   -> shards -> eval(current) -> finetune candidate -> eval(candidate) on held-out AND a frozen anchor -> gate -> promote | reject
# Everything the model learns from is data that survived curation; only a candidate that beats the current model on data it never
# trained on is promoted. Model-generated data is NOT fed back (self-training without a gate collapses); "trains itself" here means the
# loop closes by itself: capture -> curate -> train -> judge -> promote, unattended, with rollback.
# usage: tarab_lifecycle.sh cycle | loop | rollback | status | calibrate | selfcheck
set -euo pipefail
umask 077
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
: "${TL_HOME:=${XDG_STATE_HOME:-$HOME/.local/state}/tarab_lifecycle}"
: "${STREAM:=/tmp/tarab_speaker_filtered.stream}"
: "${CURATE:=$HERE/tarab_curate}"
: "${TRAIN_BIN:=/run/media/user/DATA/NATIVE-build-main-20261203/engine/niyah-train}"
: "${SHARD_BIN:=/tmp/tarab_stream_to_shard}"
: "${TOK:=/home/user/Projects/NATIVE/build-cuda/niyah_train_fixture.tok}"
: "${BASE_CKPT:=}"
: "${BATCH:=4}" "${LR:=1.5e-4}" "${EPOCHS:=1}" "${MAX_UPDATES:=200}" "${MIN_NEW_EVENTS:=400}"
: "${MIN_TRAIN_SAMPLES:=64}" "${MIN_HELDOUT_SAMPLES:=16}" "${MARGIN_MIN:=0.005}" "${EVAL_LR:=1e-12}"
: "${SEQ_LEN:=64}" "${GROUP:=16}" "${KEEP_MODELS:=5}" "${INTERVAL:=300}" "${MAX_FAILS:=3}" "${LOOP_MAX:=0}" "${CAL_SEEDS:=5}"

log() { printf '%s %s\n' "$(date -u +%FT%TZ)" "$*" | tee -a "$TL_HOME/history.log" >&2; }
die() { log "ERROR $*"; exit 1; }
sha() { sha256sum "$1" | cut -d' ' -f1; }
fnum() { awk -v v="$1" 'BEGIN{ if (v ~ /^[-+]?[0-9]*\.?[0-9]+([eE][-+]?[0-9]+)?$/) print "ok"; else print "bad" }'; }
flt() { awk -v a="$1" -v b="$2" 'BEGIN{ exit !(a < b) }'; }          # a < b
fle() { awk -v a="$1" -v b="$2" 'BEGIN{ exit !(a <= b) }'; }
fsub() { awk -v a="$1" -v b="$2" 'BEGIN{ printf "%.9f", a - b }'; }
fadd() { awk -v a="$1" -v b="$2" 'BEGIN{ printf "%.9f", a + b }'; }
ceil_div() { echo $(( ($1 + $2 - 1) / $2 )); }

init_home() {
  mkdir -p "$TL_HOME"/{models,gens,receipts,tmp} ; chmod 700 "$TL_HOME"
  [ -O "$TL_HOME" ] || die "TL_HOME $TL_HOME is not owned by you"
}
need_tools() {
  [ -x "$CURATE" ] || die "tarab_curate not found/executable: $CURATE (build: gcc -O2 -o tarab_curate tarab_curate.c -lm)"
  [ -x "$TRAIN_BIN" ] || die "trainer not executable: $TRAIN_BIN"
  [ -x "$SHARD_BIN" ] || die "shard tool not executable: $SHARD_BIN"
  [ -f "$TOK" ] || die "tokenizer file missing: $TOK"
}
take_lock() { exec 9>"$TL_HOME/lock"; flock -n 9 || { echo "busy: another cycle holds the lock" >&2; exit 75; }; }

# ---- tool wrappers -------------------------------------------------------------------------------------------------
make_shard() {  # in out -> prints samples
  local out; out="$("$SHARD_BIN" --tokenizer "$TOK" --in "$1" --out "$2" --seq-len "$SEQ_LEN" --group "$GROUP" 2>&1)" || die "shard tool failed: $out"
  local s; s="$(sed -n 's/.*samples=\([0-9]*\).*/\1/p' <<<"$out" | tail -1)"; [ -n "$s" ] || die "cannot parse samples= from shard tool output: $out"
  echo "$s"
}
run_eval() {  # ckpt shard samples seed -> prints mean_loss. Forward-only proxy: finetune with a negligible LR, outputs discarded.
  local n="$3" u; u="$(ceil_div "$n" "$BATCH")"; [ "$u" -ge 1 ] || u=1
  local d; d="$(mktemp -d "$TL_HOME/tmp/eval.XXXXXX")"; local out
  out="$("$TRAIN_BIN" finetune --tokenizer "$TOK" --shard "$2" --checkpoint-in "$1" --checkpoint-out "$d/e.ckpt" --cursor-out "$d/e.cursor" \
        --updates "$u" --batch-size "$BATCH" --accumulation-steps 1 --data-seed "$4" --learning-rate "$EVAL_LR" --beta1 0.9 --beta2 0.999 \
        --epsilon 1e-8 --weight-decay 0 --max-grad-norm 1.0 --warmup-steps 0 2>&1)" || { rm -rf "$d"; die "eval run failed: $(tail -3 <<<"$out")"; }
  rm -rf "$d"
  local l; l="$(sed -n 's/^mean_loss=\(.*\)$/\1/p' <<<"$out" | tail -1)"
  [ "$(fnum "${l:-x}")" = ok ] || die "eval produced no usable mean_loss"
  echo "$l"
}
cur_path() { readlink -f "$TL_HOME/current.ckpt"; }
margin() { if [ -f "$TL_HOME/margin.txt" ]; then cat "$TL_HOME/margin.txt"; else echo "$MARGIN_MIN"; fi; }
receipt() {  # name json-body
  local f="$TL_HOME/receipts/$1.json"; printf '%s\n' "$2" > "$f.tmp"; mv -f "$f.tmp" "$f"; log "receipt $f"
}
set_link() { ln -sfn "$2" "$TL_HOME/$1.tmp.$$"; mv -T "$TL_HOME/$1.tmp.$$" "$TL_HOME/$1"; }
prune_models() {
  local keep_a keep_b; keep_a="$(readlink -f "$TL_HOME/current.ckpt" 2>/dev/null || true)"; keep_b="$(readlink -f "$TL_HOME/previous.ckpt" 2>/dev/null || true)"
  local i=0 f
  while IFS= read -r f; do
    i=$((i+1)); [ "$i" -le "$KEEP_MODELS" ] && continue
    [ "$(readlink -f "$f")" = "$keep_a" ] || [ "$(readlink -f "$f")" = "$keep_b" ] && continue
    rm -f "$f" "${f%.ckpt}.cursor"
  done < <(ls -1t "$TL_HOME"/models/*.ckpt 2>/dev/null || true)
  ls -1dt "$TL_HOME"/gens/g* 2>/dev/null | tail -n +4 | while IFS= read -r g; do [ "$(readlink -f "$g")" = "$(readlink -f "$TL_HOME/corpus" 2>/dev/null || true)" ] || rm -rf "$g"; done
}

bootstrap_current() {
  [ -n "$BASE_CKPT" ] && [ -f "$BASE_CKPT" ] || die "no current model yet: set BASE_CKPT to the starting checkpoint"
  local id="base_$(date -u +%Y%m%dT%H%M%SZ)"; cp "$BASE_CKPT" "$TL_HOME/models/$id.ckpt"
  set_link current.ckpt "$TL_HOME/models/$id.ckpt"
  receipt "$id" "{\"decision\":\"BOOTSTRAP\",\"model\":\"$id\",\"sha256\":\"$(sha "$TL_HOME/models/$id.ckpt")\",\"time\":\"$(date -u +%FT%TZ)\"}"
}

# ---- one cycle -------------------------------------------------------------------------------------------------------
cycle() {
  need_tools; take_lock
  [ -L "$TL_HOME/current.ckpt" ] || bootstrap_current
  w="$(mktemp -d "$TL_HOME/tmp/cycle.XXXXXX")"; trap 'rm -rf "$w"' EXIT
  local old=""; [ -L "$TL_HOME/corpus" ] && old="$(readlink -f "$TL_HOME/corpus")"
  local off=0; [ -n "$old" ] && [ -f "$old/offset" ] && off="$(cat "$old/offset")"
  [ -f "$STREAM" ] || { log "SKIP no stream file at $STREAM"; return 0; }
  local size; size="$(stat -c %s "$STREAM")"; [ "$size" -ge "$off" ] || { log "stream shrank (rotated?) -> restart at 0"; off=0; }
  local n=$((size - off))
  tail -c +$((off + 1)) "$STREAM" | head -c "$n" > "$w/chunk.raw"
  if [ -s "$w/chunk.raw" ] && [ "$(tail -c1 "$w/chunk.raw" | od -An -tx1 | tr -d ' \n')" != "0a" ]; then sed -i '$d' "$w/chunk.raw"; fi   # never consume a half-written line
  local consumed; consumed="$(wc -c < "$w/chunk.raw")"
  local nev; nev="$(grep -cE '^(DUM|TAK)'$'\t' "$w/chunk.raw" || true)"
  local g="$old"
  if [ "$nev" -ge "$MIN_NEW_EVENTS" ]; then
    g="$TL_HOME/gens/g$(date +%s)_$$"; mkdir -p "$g"
    for f in train.tsv heldout.tsv; do if [ -n "$old" ] && [ -f "$old/$f" ]; then cp "$old/$f" "$g/$f"; else : > "$g/$f"; fi; done
    [ -n "$old" ] && [ -f "$old/curate.state" ] && cp "$old/curate.state" "$g/curate.state"
    "$CURATE" --mode events --in "$w/chunk.raw" --out-train "$w/nt.tsv" --out-heldout "$w/nh.tsv" --stats "$w/stats.json" --state "$g/curate.state" --group "$GROUP" \
      || die "curate failed"
    cat "$w/nt.tsv" >> "$g/train.tsv"; cat "$w/nh.tsv" >> "$g/heldout.tsv"; printf '%s' "$((off + consumed))" > "$g/offset"; cp "$w/stats.json" "$g/last_stats.json"
    set_link corpus "$g"                                                                # atomic: corpus, dedup state and offset move together
    log "curated $nev events -> $(( $(wc -l < "$w/nt.tsv") / GROUP + $(wc -l < "$w/nh.tsv") / GROUP )) new unique windows; stats: $(cat "$w/stats.json")"
  else
    log "no ingest: only $nev new events (< $MIN_NEW_EVENTS)"; [ -f "$w/stats.json" ] || echo '{}' > "$w/stats.json"
  fi
  [ -n "$g" ] || { log "SKIP no corpus yet"; return 0; }
  local total judged=0; total=$(( ($(wc -l < "$g/train.tsv") + $(wc -l < "$g/heldout.tsv")) / GROUP )); [ -f "$TL_HOME/judged_windows" ] && judged="$(cat "$TL_HOME/judged_windows")"
  [ "$total" -gt "$judged" ] || { log "SKIP nothing new since the last judged cycle ($total windows, judged $judged)"; return 0; }

  local ts tn hn; tn="$(make_shard "$g/train.tsv" "$w/train.shard")"; hn="$(make_shard "$g/heldout.tsv" "$w/heldout.shard")"
  [ "$tn" -ge "$MIN_TRAIN_SAMPLES" ] || { log "BLOCKED train samples $tn < $MIN_TRAIN_SAMPLES (data kept, will accumulate)"; return 0; }
  [ "$hn" -ge "$MIN_HELDOUT_SAMPLES" ] || { log "BLOCKED held-out samples $hn < $MIN_HELDOUT_SAMPLES: cannot judge a candidate (data kept)"; return 0; }
  if [ ! -f "$TL_HOME/anchor.shard" ]; then cp "$w/heldout.shard" "$TL_HOME/anchor.shard"; echo "$hn" > "$TL_HOME/anchor.samples"; log "anchor frozen ($hn samples)"; fi
  local an; an="$(cat "$TL_HOME/anchor.samples")"
  local cur; cur="$(cur_path)"; local cur_sha; cur_sha="$(sha "$cur")"; local seed; seed=$(( $(date +%s) % 100000 ))
  local lc_main lc_anchor; lc_main="$(run_eval "$cur" "$w/heldout.shard" "$hn" 42)"; lc_anchor="$(run_eval "$cur" "$TL_HOME/anchor.shard" "$an" 42)"

  local u=$(( $(ceil_div $(( tn * EPOCHS )) "$BATCH") )); [ "$u" -le "$MAX_UPDATES" ] || u="$MAX_UPDATES"
  local id; id="m$(date -u +%Y%m%dT%H%M%SZ)_$$"
  if ! "$TRAIN_BIN" finetune --tokenizer "$TOK" --shard "$w/train.shard" --checkpoint-in "$cur" --checkpoint-out "$w/$id.ckpt" --cursor-out "$w/$id.cursor" \
        --updates "$u" --batch-size "$BATCH" --accumulation-steps 1 --data-seed "$seed" --learning-rate "$LR" --beta1 0.9 --beta2 0.999 \
        --epsilon 1e-8 --weight-decay 0.01 --max-grad-norm 1.0 --warmup-steps 5 > "$w/train.log" 2>&1; then
    receipt "$id" "{\"decision\":\"TRAIN_FAILED\",\"time\":\"$(date -u +%FT%TZ)\",\"current_sha256\":\"$cur_sha\",\"log_tail_sha256\":\"$(tail -5 "$w/train.log" | sha256sum | cut -d' ' -f1)\"}"
    die "trainer failed; current model untouched ($(tail -1 "$w/train.log"))"
  fi
  [ -s "$w/$id.ckpt" ] || die "trainer reported success but wrote no checkpoint"
  local cd_main cd_anchor; cd_main="$(run_eval "$w/$id.ckpt" "$w/heldout.shard" "$hn" 42)"; cd_anchor="$(run_eval "$w/$id.ckpt" "$TL_HOME/anchor.shard" "$an" 42)"
  [ "$(sha "$cur")" = "$cur_sha" ] || die "current checkpoint changed during the cycle (aborting, nothing promoted)"

  local m; m="$(margin)"; local dmain danchor; dmain="$(fsub "$lc_main" "$cd_main")"; danchor="$(fsub "$cd_anchor" "$lc_anchor")"
  local decision=REJECT reason="no gain on held-out"
  if fle "$m" "$dmain"; then
    if fle "$danchor" "$m"; then decision=PROMOTE; reason="held-out improved by $dmain (margin $m); anchor regression $danchor within margin"
    else reason="held-out improved but anchor regressed by $danchor > margin $m (forgetting)"; fi
  else reason="held-out gain $dmain below margin $m"; fi
  local sh; sh="$(sha "$w/$id.ckpt")"
  local body="{\"decision\":\"$decision\",\"reason\":\"$reason\",\"model\":\"$id\",\"time\":\"$(date -u +%FT%TZ)\",\"margin\":$m,\"loss_current_heldout\":$lc_main,\"loss_candidate_heldout\":$cd_main,\"loss_current_anchor\":$lc_anchor,\"loss_candidate_anchor\":$cd_anchor,\"train_samples\":$tn,\"heldout_samples\":$hn,\"updates\":$u,\"candidate_sha256\":\"$sh\",\"current_sha256\":\"$cur_sha\",\"train_shard_sha256\":\"$(sha "$w/train.shard")\",\"heldout_shard_sha256\":\"$(sha "$w/heldout.shard")\",\"trainer_sha256\":\"$(sha "$TRAIN_BIN")\",\"curate_stats\":$(cat "$w/stats.json")}"
  echo "$total" > "$TL_HOME/judged_windows"
  if [ "$decision" = PROMOTE ]; then
    mv "$w/$id.ckpt" "$TL_HOME/models/$id.ckpt"; [ -f "$w/$id.cursor" ] && mv "$w/$id.cursor" "$TL_HOME/models/$id.cursor"
    set_link previous.ckpt "$cur"; set_link current.ckpt "$TL_HOME/models/$id.ckpt"
    receipt "$id" "$body"; log "PROMOTE $id: $reason"; prune_models
  else
    mkdir -p "$TL_HOME/models/rejected"; mv "$w/$id.ckpt" "$TL_HOME/models/rejected/$id.ckpt"
    ls -1t "$TL_HOME"/models/rejected/*.ckpt 2>/dev/null | tail -n +4 | xargs -r rm -f
    receipt "$id" "$body"; log "REJECT $id: $reason"
  fi
}

rollback() {
  take_lock; [ -L "$TL_HOME/previous.ckpt" ] || die "no previous model to roll back to"
  local cur prev; cur="$(cur_path)"; prev="$(readlink -f "$TL_HOME/previous.ckpt")"; [ -f "$prev" ] || die "previous checkpoint file is gone"
  set_link previous.ckpt "$cur"; set_link current.ckpt "$prev"
  receipt "rollback_$(date -u +%Y%m%dT%H%M%SZ)_$$" "{\"decision\":\"ROLLBACK\",\"to_sha256\":\"$(sha "$prev")\",\"from_sha256\":\"$(sha "$cur")\",\"time\":\"$(date -u +%FT%TZ)\"}"
  log "ROLLBACK current -> $(basename "$prev")"
}

calibrate() {  # eval noise of the CURRENT model across data seeds -> margin = max(MARGIN_MIN, 2*std)
  need_tools; take_lock; [ -L "$TL_HOME/corpus" ] && [ -L "$TL_HOME/current.ckpt" ] || die "run a cycle first (need corpus and a current model)"
  w="$(mktemp -d "$TL_HOME/tmp/cal.XXXXXX")"; trap 'rm -rf "$w"' EXIT
  local hn; hn="$(make_shard "$(readlink -f "$TL_HOME/corpus")/heldout.tsv" "$w/h.shard")"; local vals="" s
  for s in $(seq 1 "$CAL_SEEDS"); do vals="$vals $(run_eval "$(cur_path)" "$w/h.shard" "$hn" "$s")"; done
  local out; out="$(awk -v MIN="$MARGIN_MIN" '{for(i=1;i<=NF;i++){s+=$i;q+=$i*$i;n++}} END{m=s/n; v=(q/n-m*m); if(v<0)v=0; sd=sqrt(v); mg=2*sd; if(mg<MIN)mg=MIN; printf "%.9f %.9f %.9f", m, sd, mg}' <<<"$vals")"
  set -- $out; echo "$3" > "$TL_HOME/margin.txt"; log "CALIBRATE mean=$1 std=$2 margin=$3 over seeds=$CAL_SEEDS held-out samples=$hn"
}

selfcheck() {  # proves the forward-only eval proxy is safe on THIS trainer binary
  need_tools; take_lock; [ -L "$TL_HOME/current.ckpt" ] || bootstrap_current
  w="$(mktemp -d "$TL_HOME/tmp/self.XXXXXX")"; trap 'rm -rf "$w"' EXIT
  local cur s0 s1 a b; cur="$(cur_path)"; s0="$(sha "$cur")"
  awk 'BEGIN{srand(3); for(i=0;i<640;i++){printf "%s\t%d\t0.1\t%.1f\n", (rand()<0.5?"DUM":"TAK"), 1000+i*2000, (i%16==0?0:117.0*(1+int(rand()*4)))}}' > "$w/s.tsv"
  local n; n="$(make_shard "$w/s.tsv" "$w/s.shard")"
  a="$(run_eval "$cur" "$w/s.shard" "$n" 42)"; b="$(run_eval "$cur" "$w/s.shard" "$n" 42)"; s1="$(sha "$cur")"
  local rc=0
  [ "$s0" = "$s1" ] || { echo "SELFCHECK FAIL: eval modified the input checkpoint"; rc=1; }
  [ "$a" = "$b" ] || { echo "SELFCHECK FAIL: same seed gave different loss ($a vs $b): eval is not deterministic"; rc=1; }
  [ "$rc" = 0 ] && echo "SELFCHECK OK: checkpoint untouched, deterministic (loss $a, $n samples)"
  return "$rc"
}

status() {
  echo "home:     $TL_HOME"; echo "current:  $(readlink -f "$TL_HOME/current.ckpt" 2>/dev/null || echo none)"; echo "previous: $(readlink -f "$TL_HOME/previous.ckpt" 2>/dev/null || echo none)"
  echo "margin:   $(margin)"
  if [ -L "$TL_HOME/corpus" ]; then local c; c="$(readlink -f "$TL_HOME/corpus")"; echo "corpus:   train=$(( $(wc -l < "$c/train.tsv") / GROUP )) windows, heldout=$(( $(wc -l < "$c/heldout.tsv") / GROUP )) windows, offset=$(cat "$c/offset") bytes"; fi
  [ -f "$TL_HOME/PAUSED" ] && echo "PAUSED:   $(cat "$TL_HOME/PAUSED")"
  echo "last decisions:"; for f in $(ls -1t "$TL_HOME"/receipts/*.json 2>/dev/null | head -5); do printf '  %s %s\n' "$(sed -n 's/.*"decision":"\([A-Z_]*\)".*/\1/p' "$f")" "$(basename "$f" .json)"; done
}

loop() {
  init_home; local fails=0 it=0 rc
  rm -f "$TL_HOME/PAUSED"
  while :; do
    [ -f "$TL_HOME/STOP" ] && { log "STOP file found, exiting"; return 0; }
    set +e; "$0" cycle; rc=$?; set -e
    if [ "$rc" = 0 ] || [ "$rc" = 75 ]; then fails=0; else fails=$((fails+1)); log "cycle failed rc=$rc ($fails/$MAX_FAILS)"; fi
    if [ "$fails" -ge "$MAX_FAILS" ]; then echo "paused after $fails consecutive failures at $(date -u +%FT%TZ)" > "$TL_HOME/PAUSED"; log "PAUSED: needs a human"; return 1; fi
    it=$((it+1)); [ "$LOOP_MAX" -gt 0 ] && [ "$it" -ge "$LOOP_MAX" ] && return 0
    sleep "$INTERVAL"
  done
}

init_home
case "${1:-}" in
  cycle) cycle ;; loop) loop ;; rollback) rollback ;; status) status ;; calibrate) calibrate ;; selfcheck) selfcheck ;;
  *) echo "usage: $0 cycle|loop|rollback|status|calibrate|selfcheck   (env: TL_HOME STREAM TRAIN_BIN SHARD_BIN TOK BASE_CKPT CURATE ...)" >&2; exit 2 ;;
esac
