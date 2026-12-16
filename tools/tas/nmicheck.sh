#!/usr/bin/env bash
# Quick NMI-timing check against BizHawk: runs a build to game frame N and prints the first NMI whose entry clock or resume
# PC differs from BizHawk's, with the count of matching NMIs.
#
#   nmicheck.sh EXE ROM TASDIR [--frames N] [--jobs J] [--segdir DIR] [--bizhawk EMUHAWK_SCRIPT] [--refresh-ref] [--warmup W] [--out DIR]
#
# EXE must be built from a framework whose runner writes the NMI log (SNESRECOMP_NMI_LOG=FILE).
# TASDIR = work-captures/tas-<name> (movie.bk2, rom/, tas-game.txt, poweron/ and a segments-full tier from segments.sh setup).
# The BizHawk reference TASDIR/nmi-bizhawk.txt (one "N g<frame> <cycles> pc=<resume pc>" line per NMI) is recorded once, by
# playing TASDIR/movie.bk2 (bizhawk_nmi_log.lua), and reused; --refresh-ref records it again. It stays untracked (game data).
# Ours is run in parallel from the tier's saved states (SEGDIR/states), one segment per checkpoint up to N, so the time is
# about one segment's play. A state does not carry every timing detail, so the first ~10 NMIs after loading one can be a few
# clocks off; each segment therefore plays W (default 60) game frames past its end and its successor's first W frames are
# dropped. --warmup 0 keeps them; --serial plays from power-on in one run (about 1 s per 400 game frames). N defaults to the end of the reference. Game frame numbering and clocks: see the Lua script.
set -euo pipefail
HERE=$(cd -- "$(dirname -- "$0")" && pwd)
die() { echo "nmicheck.sh: $*" >&2; exit 2; }
[ $# -ge 3 ] || die "usage: nmicheck.sh EXE ROM TASDIR [--frames N] [--jobs J] [--segdir DIR] [--bizhawk SCRIPT] [--refresh-ref] [--out DIR]"
EXE=$(realpath "$1") ROM=$(realpath "$2") TAS=$(realpath "$3"); shift 3
FRAMES= JOBS=$(nproc) SEG=$TAS/segments-full BZ=${BZ:-} REFRESH=0 OUT= W=60 SERIAL=0
while [ $# -gt 0 ]; do
    case $1 in
        --frames) FRAMES=$2; shift 2 ;; --jobs) JOBS=$2; shift 2 ;; --segdir) SEG=$(realpath "$2"); shift 2 ;;
        --bizhawk) BZ=$(realpath "$2"); shift 2 ;; --refresh-ref) REFRESH=1; shift ;; --out) OUT=$2; shift 2 ;; --warmup) W=$2; shift 2 ;; --serial) SERIAL=1; shift ;;
        *) die "unknown option $1" ;;
    esac
done
[ -f "$SEG/segments.conf" ] || die "no $SEG/segments.conf (segments.sh setup first)"
# shellcheck disable=SC1091
. "$SEG/segments.conf"
IFS=, read -ra CP <<<"$CHECKPOINTS"
REF=$TAS/nmi-bizhawk.txt
if [ "$REFRESH" = 1 ] || ! grep -q '^end$' "$REF" 2>/dev/null; then
    [ -n "$BZ" ] && [ -x "$BZ" ] || die "no BizHawk to record the reference with (--bizhawk EMUHAWK_SCRIPT)"
    BZROM=$(ls "$TAS"/rom/*.sfc "$TAS"/rom/*.smc 2>/dev/null | head -1); [ -n "$BZROM" ] || die "no ROM in $TAS/rom"
    echo "recording the BizHawk reference (to game frame ${CP[${#CP[@]}-1]}, once) ..."
    rm -f "$REF.tmp"; s=$(date +%s)
    (cd "$(dirname "$BZ")" && W_OUT="$REF.tmp" W_TO="${CP[${#CP[@]}-1]}" timeout 3600 "$BZ" --movie="$TAS/movie.bk2" \
        --lua="$HERE/bizhawk_nmi_log.lua" "$BZROM" > "$REF.log" 2>&1) || true
    grep -q '^end$' "$REF.tmp" 2>/dev/null || die "BizHawk did not finish (see $REF.log)"
    mv -f "$REF.tmp" "$REF"; echo "reference recorded in $(( $(date +%s) - s )) s: $(grep -c '^N ' "$REF") NMIs"
fi
LAST=${CP[${#CP[@]}-1]}; N=${FRAMES:-$LAST}
[ "$N" -le "$LAST" ] || die "--frames $N is beyond the reference ($LAST)"
OUT=${OUT:-$(mktemp -d)}; rm -rf "$OUT"; mkdir -p "$OUT"; OUT=$(cd "$OUT" && pwd)
seg() {  # START END
    local start=$1 end=$2 d=$OUT/seg_$1; mkdir -p "$d/sv" "$d/cap"
    local env=(SNESRECOMP_INPUT_CLOCK=joypad SNESRECOMP_SAVE_DIR="$d/sv" SNESRECOMP_EXIT_AFTER_GAME_FRAME="$end"
               SNESRECOMP_GAME_FRAME_START="$start" SNESRECOMP_NMI_LOG="$d/nmi.txt")
    local args=(--no-launcher --rom "$ROM" --input-script "$SCRIPT" --capture-out "$d/cap" --capture-every 100000000
                --exit-at-frame $(( (end - start) * 2 + 2000 )))
    if [ "$start" = 0 ]; then
        [ -n "$POWERON" ] && env+=(SNESRECOMP_RAM_LOAD="1:$POWERON/wram_poweron.bin:$POWERON/sram_poweron.bin")
    else args+=(--load-state "$SEG/states/state_$(printf %06d "$start").state"); fi
    env "${env[@]}" "$EXE" "${args[@]}" > "$d/run.log" 2>&1 || true
}
export -f seg; export OUT EXE ROM SCRIPT POWERON SEG
# play SEGS entries "START END KEEP_FROM KEEP_TO" in parallel, stitch the NMI log of the kept game frames into $1
play() {
    local dest=$1; shift; local e a b lo hi
    printf '%s\n' "$@" | xargs -P "$JOBS" -L1 bash -c 'seg "$0" "$1"'
    : > "$dest"
    for e in "$@"; do
        read -r a b lo hi <<<"$e"
        [ -s "$OUT/seg_$a/nmi.txt" ] || die "segment $a produced no NMI log (build without --nmi-log? see $OUT/seg_$a/run.log)"
        awk -v a="$lo" -v b="$hi" '{ g = substr($2, 2) + 0; if (g > a && g <= b) print }' "$OUT/seg_$a/nmi.txt" >> "$dest"
    done
}
t0=$(date +%s.%N); secs() { echo "$(date +%s.%N) - $t0" | bc | cut -c1-5; }
SEGS=()
if [ "$SERIAL" = 1 ]; then SEGS=("0 $N 0 $N")
else
    # segment i plays from checkpoint i to the next one plus W frames and owns the game frames (cp_i + W, cp_i+1 + W]
    for ((i = 0; i < ${#CP[@]}; i++)); do
        a=${CP[i]}; [ "$a" -lt "$N" ] || break
        lo=$a; [ "$i" = 0 ] || lo=$((a + W))
        b=$N; [ $((i + 1)) -ge ${#CP[@]} ] || b=$(( CP[i+1] + W )); [ "$b" -le "$N" ] || b=$N
        [ "$lo" -lt "$b" ] || continue; SEGS+=("$a $b $lo $b")
    done
fi
play "$OUT/nmi.txt" "${SEGS[@]}"
echo "played in $(secs) s ($([ "$SERIAL" = 1 ] && echo serial || echo "${#SEGS[@]} parallel segments"))"
rc=0; python3 -I "$HERE/nmicheck.py" "$OUT/nmi.txt" "$REF" "$N" "$OUT/first" || rc=$?
# a state does not carry every timing detail: a difference found in a parallel run is confirmed from power-on (up to
# 100 game frames past it; the whole run if that comes out clean)
if [ "$rc" = 1 ] && [ "$SERIAL" = 0 ] && [ -s "$OUT/first" ]; then
    F=$(cat "$OUT/first"); T=$(( F + 100 )); [ "$T" -le "$N" ] || T=$N
    echo "confirming from power-on to game frame $T ..."
    t0=$(date +%s.%N); rm -f "$OUT/first"; play "$OUT/nmi-serial.txt" "0 $T 0 $T"
    rc=0; python3 -I "$HERE/nmicheck.py" "$OUT/nmi-serial.txt" "$REF" "$T" "$OUT/first" || rc=$?
    if [ "$rc" = 0 ] && [ "$T" -lt "$N" ]; then
        echo "that difference was a state-load artifact; playing the whole run from power-on ..."
        play "$OUT/nmi-serial.txt" "0 $N 0 $N"; rc=0; python3 -I "$HERE/nmicheck.py" "$OUT/nmi-serial.txt" "$REF" "$N" || rc=$?
    fi
    echo "(serial part: $(secs) s)"
fi
exit $rc
