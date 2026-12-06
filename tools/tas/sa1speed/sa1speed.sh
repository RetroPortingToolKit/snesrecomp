#!/usr/bin/env bash
# Run a homebrew SA-1 speed-test ROM in a snesrecomp build and compare every result with real-hardware numbers.
#
#   sa1speed.sh EXE [--mode accurate|fast] [--out DIR] [--threshold PCT] [--rom ROM] [--hw TSV]
#
# EXE        a build of the speed-test ROM (an --interpreted project; see "Rebuilding" below)
# --mode     SA-1 timing model (SNESRECOMP_SA1_TIMING), default accurate
# --out      working directory (run logs, input script, one capture), default ./sa1speed-out
# --threshold  largest |ours - hardware| / hardware in percent that passes, default 0.5 (env SA1SPEED_THRESHOLD)
# --rom      the speed-test ROM (env SA1SPEED_ROM; required)
# --hw       hardware table (env SA1SPEED_HW; required): lines
#            "page<TAB>index<TAB>test<TAB>MHz", '#' comments; index = the result's place in its page's pass
# Exit status 0 when every test is within the threshold, 1 otherwise, 2 on a setup or run error.
#
# The ROM is homebrew without a license and the hardware table is transcribed from photos of it: neither belongs
# in this repo, both are local files named above. Nothing here is committed with them.
#
# How results are read: the ROM keeps no per-test result in RAM (the SA-1 leaves its last count and digits in
# I-RAM $42-$48 and the next test overwrites them; the S-CPU prints each as tiles into VRAM). So the run logs
# every S-CPU write to the PPU/DMA registers (SNESRECOMP_REGWRITE_DIAG; needs the interpreter, which an
# --interpreted build is) and this script takes the exact tile values the ROM sent to VRAM data $2118: a result is
# "dd.ddddd" = two digit tiles ($00-$09; a blank $FF for a leading zero), the dot tile $24, five digit tiles, i.e. the digits the ROM computed
# from the SA-1 loop count (counts * 8.16 fixed-point factor; BCD by repeated subtraction), no screen pixels.
# Pages are told apart by the "PAGE n" header the ROM draws (tiles 4F 40 46 44 29, then n); the ROM repeats each
# page's tests in a loop (redrawing the header each pass), so the mean over a page's complete passes is used (the
# loop count's phase varies by one count, about 0.0009 MHz, between passes; a photo is one such sample). The input
# script presses RIGHT to advance; the whole run takes about 10 s.
#
# Rebuilding the project for a given framework commit: tools/build_rom/build_rom.sh builds any ROM:
#   tools/build_rom/build_rom.sh --rom SPEEDTEST.sfc --name sa1speed --work "$PWD/work-sa1speed-COMMIT" --interpreted \
#       --framework FW
#   EXE=work-sa1speed-COMMIT/projects/Sa1SpeedSNESRecomp/build/Sa1SpeedSNESRecomp
# (FW: a snesrecomp clone checked out at the wanted commit with a clean tree; GIT_CONFIG_COUNT=1
# GIT_CONFIG_KEY_0=protocol.file.allow GIT_CONFIG_VALUE_0=always is needed when FW is a local path.)
set -euo pipefail

die() { echo "sa1speed.sh: $*" >&2; exit 2; }
[ $# -ge 1 ] || die "usage: sa1speed.sh EXE [--mode accurate|fast] [--out DIR] [--threshold PCT] [--rom ROM] [--hw TSV]"
EXE=$1; shift
MODE=accurate OUT=./sa1speed-out THR=${SA1SPEED_THRESHOLD:-0.5}
ROM=${SA1SPEED_ROM:-}
HW=${SA1SPEED_HW:-}
while [ $# -gt 0 ]; do
    case $1 in
        --mode) MODE=${2-}; shift 2 ;;
        --out) OUT=${2-}; shift 2 ;;
        --threshold) THR=${2-}; shift 2 ;;
        --rom) ROM=${2-}; shift 2 ;;
        --hw) HW=${2-}; shift 2 ;;
        *) die "unknown option $1" ;;
    esac
done
case $MODE in accurate|fast) ;; *) die "--mode must be accurate or fast" ;; esac
[ -x "$EXE" ] || die "not an executable: $EXE"
[ -f "$ROM" ] || die "ROM not found: $ROM (--rom or SA1SPEED_ROM)"
[ -f "$HW" ] || die "hardware table not found: $HW (--hw or SA1SPEED_HW)"
EXE=$(cd "$(dirname "$EXE")" && echo "$PWD/$(basename "$EXE")")
mkdir -p "$OUT"; OUT=$(cd "$OUT" && pwd)
rm -rf "$OUT/cap" "$OUT/sv"; mkdir -p "$OUT/cap" "$OUT/sv"

# a pass of any page is under 60 frames; each page is shown for 110 frames
cat > "$OUT/pages.txt" <<'S'
0 -
110 RIGHT
116 -
220 RIGHT
226 -
330 RIGHT
336 -
S
END=440
echo "running the speed test ($MODE) ..." >&2
SNESRECOMP_SA1_TIMING=$MODE SNESRECOMP_REGWRITE_DIAG=1 SNESRECOMP_SAVE_DIR="$OUT/sv" \
    timeout 300 "$EXE" --no-launcher --rom "$ROM" --input-script "$OUT/pages.txt" --capture-out "$OUT/cap" \
    --capture-every 100000000 --exit-at-frame "$END" 2>&1 |
    grep -aE '^\[regwrite\] -> \$2118 = ' > "$OUT/vram_writes.log" || true
[ -s "$OUT/vram_writes.log" ] || die "no VRAM writes logged (is EXE an --interpreted build of the speed-test ROM?)"

python3 -I - "$HW" "$OUT/vram_writes.log" "$THR" "$MODE" <<'PY'
import re, sys
hw_path, log, thr, mode = sys.argv[1], sys.argv[2], float(sys.argv[3]), sys.argv[4]
hw = {}   # (page, index) -> (name, MHz)
for line in open(hw_path):
    if line.startswith('#') or not line.strip():
        continue
    pg, ix, name, mhz = line.rstrip('\n').split('\t')
    hw[(int(pg), int(ix))] = (name, float(mhz))
tiles = [int(m.group(1), 16) for m in (re.search(r'= (\w\w)', l) for l in open(log)) if m]
HEADER = [0x4F, 0x40, 0x46, 0x44, 0x29]          # "PAGE " in the ROM's tile map
pages, page = {}, 0                               # page -> list of result values in write order
for i, t in enumerate(tiles):
    if tiles[i:i + 5] == HEADER and i + 5 < len(tiles) and 1 <= tiles[i + 5] <= 4:
        page = tiles[i + 5]
    # the ROM prints a leading zero of the DMA speeds as a blank tile ($FF)
    if page and 2 <= i < len(tiles) - 5 and t == 0x24 and (tiles[i - 2] < 10 or tiles[i - 2] == 0xFF) \
            and tiles[i - 1] < 10 and all(x < 10 for x in tiles[i + 1:i + 6]):
        d = [tiles[i - 2] % 0xFF, tiles[i - 1]] + tiles[i + 1:i + 6]
        pages.setdefault(page, []).append(int(''.join(map(str, d))) / 100000.0)
rows, bad = [], 0
for pg in (1, 2, 3, 4):
    n = sum(1 for k in hw if k[0] == pg)
    got = pages.get(pg, [])
    if n == 0:
        continue
    if len(got) < n:
        print('page %d: only %d of %d results seen' % (pg, len(got), n), file=sys.stderr)
        got = []
    else:
        k = len(got) // n                                          # complete passes; the mean of them
        got = [sum(got[j * n + ix] for j in range(k)) / k for ix in range(n)]
    for ix in range(1, n + 1):
        name, h = hw[(pg, ix)]
        rows.append((pg, ix, name, h, got[ix - 1] if got else None))
print('SA-1 speed test, %s timing, threshold %g%%' % (mode, thr))
print('%-4s %-24s %9s %9s %8s' % ('page', 'test', 'hardware', 'ours', 'diff %'))
ok = 0
for pg, ix, name, h, o in rows:
    if o is None:
        print('%-4d %-24s %9.5f %9s %8s  FAIL' % (pg, name, h, '-', '-')); bad += 1; continue
    d = (o - h) / h * 100.0
    f = abs(d) > thr + 1e-9
    bad += f; ok += not f
    print('%-4d %-24s %9.5f %9.5f %+8.2f%s' % (pg, name, h, o, d, '  FAIL' if f else ''))
print('%d of %d within threshold' % (ok, len(rows)))
sys.exit(1 if bad else 0)
PY
