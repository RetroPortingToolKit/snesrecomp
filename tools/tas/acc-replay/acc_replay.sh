#!/bin/bash
# acc_replay.sh: short power-on replay of an SA-1 game, our build (default `accurate` SA-1 timing) against BizHawk's
# bsnes core with FastCoprocessors=false. Compares WRAM/BW-RAM/I-RAM at checkpoints and the H/V-counter RNG reads.
#
#   MOVIE=<.bk2 or an extracted .bk2 directory> ROM=<rom.sfc> POWERON=<dir with wram/sram_poweron.bin> \
#   EXE=<build/XSNESRecomp> RNGPC=<24-bit address> [GAMEFRAMES=10,50,100,200,300,500,750,1000] \
#   OUT=<scratch dir> [TRACE=FIRST:LAST  (BizHawk frames; also runs per-instruction traces, needs a Debug-rings EXE_TRACE)] \
#   acc_replay.sh
#
# RNGPC is the 24-bit address of the instruction after the game's read of $213D (H/V latch) whose A register is logged
# (a 24-bit address, e.g. 0x123456); BizHawk's A and clock are compared with ours ([ppur] 213C/213D reads, SNESRECOMP_PPU_READ_LOG).
# Never commit the output: it holds game memory. The movie copy is local, with SyncSettings FastCoprocessors=false.
set -eu
HERE=$(cd -- "$(dirname -- "$0")" && pwd)
TOOLS=${TOOLS:-$(dirname "$HERE")}
: "${BZ:?BZ: path of the EmuHawk launcher script}"
GAMEFRAMES=${GAMEFRAMES:-10,50,100,200,300,500,750,1000}
: "${MOVIE:?}" "${ROM:?}" "${POWERON:?}" "${EXE:?}" "${OUT:?}" "${RNGPC:?}"
mkdir -p "$OUT"; OUT=$(cd "$OUT" && pwd); ROM=$(realpath "$ROM"); EXE=$(realpath "$EXE"); POWERON=$(realpath "$POWERON")
END=${GAMEFRAMES##*,}

# 1. the local movie copy with FastCoprocessors=false (a zip: the input log is kept, SyncSettings.json rewritten)
python3 -I - "$MOVIE" "$OUT/movie.bk2" <<'PY'
import json, os, sys, zipfile
src, dst = sys.argv[1:3]
files = {}
if os.path.isdir(src):
    for n in os.listdir(src): files[n] = open(os.path.join(src, n), 'rb').read()
else:
    with zipfile.ZipFile(src) as z:
        for n in z.namelist(): files[n] = z.read(n)
s = json.loads(files['SyncSettings.json']); s['o']['FastCoprocessors'] = False
files['SyncSettings.json'] = json.dumps(s).encode()
with zipfile.ZipFile(dst, 'w', zipfile.ZIP_DEFLATED) as z:
    for n, d in files.items(): z.writestr(n, d)
print('movie copy: FastCoprocessors=%s' % s['o']['FastCoprocessors'], 'LeftPort/RightPort', s['o'].get('LeftPort'), s['o'].get('RightPort'))
PY
unzip -p "$OUT/movie.bk2" "Input Log.txt" > "$OUT/input_log.txt"; unzip -p "$OUT/movie.bk2" SyncSettings.json > "$OUT/sync.json"

# 2. BizHawk: lag trace, RNG log, memory dumps at the game frames (game frame N = Nth non-lag frame)
# the RNG hook address is read by the Lua from RNGPC
sed "s/0xRNGPC/$RNGPC/" "$HERE/bz_acc.lua" > "$OUT/bz_acc.lua"
(cd "$(dirname "$BZ")" && OUT="$OUT/bz" GAMEFRAMES="$GAMEFRAMES" timeout 1800 "$BZ" --movie="$OUT/movie.bk2" --lua="$OUT/bz_acc.lua" "$ROM" > "$OUT/bz.log" 2>&1) || true
cmp -s "$OUT/bz/wram_poweron.bin" "$POWERON/wram_poweron.bin" && echo "power-on WRAM: same as $POWERON" || echo "WARNING: power-on WRAM differs from $POWERON"

# 3. the input script: our k-th controller read gets BizHawk's k-th non-lag frame input
python3 -I "$TOOLS/tas_to_script.py" "$OUT/input_log.txt" "$OUT/bz/trace.txt" 0 1 "$OUT/script.txt" "$OUT/sync.json"

# 4. ours, headless, power-on RAM, SNESRECOMP_SA1_TIMING unset (accurate)
O=$OUT/ours; rm -rf "$O"; mkdir -p "$O/sv" "$O/cap" "$O/dumps"
env -u SNESRECOMP_SA1_TIMING SNESRECOMP_PPU_READ_LOG=1 SNESRECOMP_INPUT_CLOCK=joypad SNESRECOMP_SAVE_DIR="$O/sv" \
  SNESRECOMP_EXIT_AFTER_GAME_FRAME="$END" SNESRECOMP_GAME_FRAME_START=0 \
  SNESRECOMP_RAM_LOAD="1:$POWERON/wram_poweron.bin:$POWERON/sram_poweron.bin" SNESRECOMP_RAM_SAVE="$O/dumps:$GAMEFRAMES" \
  "$EXE" --no-launcher --rom "$ROM" --input-script "$OUT/script.txt" --capture-out "$O/cap" --capture-every 100000000 \
  --exit-at-frame $((END * 2 + 2000)) > "$O/run.log" 2>&1 || true

# 5. compare
python3 -I "$HERE/cmp.py" "$O/run.log" "$OUT/bz/rng.txt" "$O/dumps" "$OUT/bz" "$GAMEFRAMES"

# 6. optional per-instruction traces: TRACE=FIRST:LAST (BizHawk frames), EXE_TRACE a Debug SNESRECOMP_DEBUG_RINGS=ON build
if [ -n "${TRACE:-}" ]; then
  F=${TRACE%%:*}; T=${TRACE##*:}
  (cd "$(dirname "$BZ")" && FROM=$F TO=$T OUT="$OUT/bz_trace.txt" timeout 1800 "$BZ" --movie="$OUT/movie.bk2" --lua="$HERE/bz_trace.lua" "$ROM" > "$OUT/bz_trace.log" 2>&1) || true
  env -u SNESRECOMP_SA1_TIMING SNESRECOMP_BEAM_TRACE="$OUT/our_trace.txt" SNESRECOMP_BEAM_TRACE_FROM=0 SNESRECOMP_BEAM_TRACE_TO="${TRACE_GAME_TO:-3}" \
    SNESRECOMP_INPUT_CLOCK=joypad SNESRECOMP_SAVE_DIR="$O/sv" SNESRECOMP_EXIT_AFTER_GAME_FRAME="${TRACE_GAME_TO:-3}" SNESRECOMP_GAME_FRAME_START=0 \
    SNESRECOMP_RAM_LOAD="1:$POWERON/wram_poweron.bin:$POWERON/sram_poweron.bin" "${EXE_TRACE:?TRACE needs EXE_TRACE}" --no-launcher \
    --rom "$ROM" --input-script "$OUT/script.txt" --capture-out "$O/cap" --capture-every 100000000 --exit-at-frame 4000 > "$OUT/our_trace.log" 2>&1 || true
  python3 -I "$HERE/tdiff2.py" "$OUT/our_trace.txt" "$OUT/bz_trace.txt" 0 20
fi
