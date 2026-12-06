#!/usr/bin/env bash
# buildcmp.sh SEGDIR ROM EXE_A EXE_B [JOBS] [OUTDIR]: prove two builds of one game behave the same (e.g. a setup.sh --rebuild
# against a from-scratch setup.sh at the same framework commit): runs segments.sh check on both against the same SEGDIR
# tier (without touching SEGDIR), then compares the pass/fail tables and, per segment, the run.log's
# {"snesrecomp_execution"...}, frame_services, audio_services and idle_ff counter lines. Exit 0 when all are identical and every segment ran to its checkpoint.
set -euo pipefail
HERE=$(cd -- "$(dirname -- "$0")" && pwd)
[ $# -ge 4 ] || { echo "usage: $0 SEGDIR ROM EXE_A EXE_B [JOBS] [OUTDIR]" >&2; exit 2; }
SEG=$1 ROM=$2 A=$3 B=$4 JOBS=${5:-8} OUT=${6:-$(mktemp -d)}
mkdir -p "$OUT"
for x in a b; do
    exe=$A; [ $x = b ] && exe=$B
    bash "$HERE/segments.sh" check "$SEG" "$exe" "$ROM" --jobs "$JOBS" --out "$OUT/$x" > "$OUT/$x.table" 2>&1 || true
    grep -h '^{"snesrecomp_\(execution\|frame_services\|audio_services\|idle_ff\)"' "$OUT/$x"/seg_*/run.log | sort > "$OUT/$x.counters"
    sed -i '/ segments in [0-9]* s$/d' "$OUT/$x.table"
done
tail -1 "$OUT/a.table"; tail -1 "$OUT/b.table"
rc=0
cmp -s "$OUT/a.table" "$OUT/b.table" && echo "tier tables identical" || { echo "tier tables DIFFER"; diff "$OUT/a.table" "$OUT/b.table" | head; rc=1; }
cmp -s "$OUT/a.counters" "$OUT/b.counters" && echo "execution counters identical ($(wc -l < "$OUT/a.counters") lines)" || { echo "counters DIFFER"; diff "$OUT/a.counters" "$OUT/b.counters" | head; rc=1; }
# Two builds failing the same way are "identical": a segment that never ran (its saved state did not load, or no
# checkpoint was reached) is not a result for either build, so it fails the comparison outright.
for x in a b; do
    if grep -q 'FAILED to load\|did not reach the checkpoint' "$OUT/$x.table"; then
        echo "build $x: segments did not run (saved state refused, or checkpoint not reached):"
        grep 'FAILED to load\|did not reach the checkpoint' "$OUT/$x.table" | head -5; rc=1
    fi
done
exit $rc
