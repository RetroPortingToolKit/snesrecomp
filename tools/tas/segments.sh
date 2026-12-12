#!/usr/bin/env bash
# Check a build against a TAS in parallel segments instead of one long replay.
#
#   segments.sh setup SEGDIR EXE ROM SCRIPT END STEP [--poweron DIR] [--bizhawk EMUHAWK MOVIE|- BIZHAWK_ROM]
#                     [--env NAME=VALUE]... [--place MODE_ADDR LEVEL_ADDR] [--ppu]
#   segments.sh check SEGDIR EXE ROM [--jobs N] [--out DIR] [--known-ok]
#
# Game frame N = the Nth controller read since power-on (SNESRECOMP_INPUT_CLOCK=joypad; BizHawk: Nth non-lag frame).
# The checkpoints are 0, STEP, 2*STEP, ..., END.
#
# MOVIE "-" means no movie: BizHawk plays SCRIPT itself (a scripted-input test, e.g. a ROM without a TAS).
# setup (once per TAS): plays SCRIPT once with a reference build EXE (one that follows the TAS) and saves a full state
#   and a WRAM dump at every checkpoint (SNESRECOMP_STATE_SAVE / SNESRECOMP_RAM_SAVE). With --bizhawk it also has
#   BizHawk play MOVIE and dump WRAM at the same game frames (tools/tas/bizhawk_dump_game_frames.lua). --poweron DIR
#   starts from DIR/wram_poweron.bin + sram_poweron.bin (tools/tas/bizhawk_dump_poweron.lua). --env sets a runner
#   variable the TAS needs (e.g. SNESRECOMP_SA1_TIMING=fast for a movie recorded with fast coprocessors); it applies to
#   the reference run and is saved, so every later check runs with it too. Writes SEGDIR/segments.conf.
#
# check: runs every segment at once, each from its starting state (the first from power-on) to the next checkpoint,
#   and compares the WRAM there with BizHawk (or, without BizHawk dumps, with the reference build). A segment passes
#   when it reaches its checkpoint in the same level and game mode, with no byte differing from the truth (scratch
#   $0000-$000F and the stack page are ignored). The table's "new" column counts the bytes that differ from the truth
#   but not from the reference run. --known-ok (for a run that intentionally compares against a known-divergent
#   baseline) passes a segment when it has no "new" byte instead. The last line counts the segments that differ
#   from the truth at all. A state is plain guest state, so states saved by the reference build load into any build
#   of the same game.
#
# --ppu (needs a runner with SNESRECOMP_PPU_DUMP) also dumps VRAM, CGRAM, OAM and
# one rendered 256x224 frame at every checkpoint on both sides (SNESRECOMP_PPU_DUMP=1 / BizHawk TAS_PPU=1 TAS_SHOTS=1);
# the table then adds "ppu: vram N cgram N oam N bytes differ, frame N pixels differ". Informational: it does not
# change pass/fail (the saved runner variables keep it on for later checks).
#
# The pass criterion can also compare two "place" bytes (the game's mode and level/room number). --place MODE_ADDR
# LEVEL_ADDR (hex WRAM offsets, or "none" to leave that one out; both default to none) names them and is saved in
# segments.conf (TAS_MODE_ADDR / TAS_LEVEL_ADDR). Without a pair, the byte comparison is the only criterion.
set -euo pipefail
HERE=$(cd -- "$(dirname -- "$0")" && pwd)
KNOWN_OK=0  # check --known-ok

die() { echo "segments.sh: $*" >&2; exit 2; }
abs() { (cd -- "$(dirname -- "$1")" && echo "$PWD/$(basename -- "$1")"); }

run_build() {  # EXE ROM SCRIPT LOGDIR START END [extra env...]: one run from START (state or power-on) to END
    local exe=$1 rom=$2 script=$3 log=$4 start=$5 end=$6; shift 6
    rm -rf "$log"; mkdir -p "$log/sv" "$log/cap"
    local args=(--no-launcher --rom "$rom" --input-script "$script" --capture-out "$log/cap"
                --capture-every 100000000 ${SNESRECOMP_PPU_DUMP:+--capture-size 256x224 --config "$SEGDIR/ppu-config.ini"} --exit-at-frame $(( (end - start) * 2 + 2000 )))
    local env=(SNESRECOMP_INPUT_CLOCK=joypad SNESRECOMP_SAVE_DIR="$log/sv" SNESRECOMP_EXIT_AFTER_GAME_FRAME="$end"
               SNESRECOMP_GAME_FRAME_START="$start")
    if [ "$start" = 0 ]; then
        [ -n "$POWERON" ] && env+=(SNESRECOMP_RAM_LOAD="1:$POWERON/wram_poweron.bin:$POWERON/sram_poweron.bin")
    else
        args+=(--load-state "$SEGDIR/states/state_$(printf %06d "$start").state")
    fi
    # the exit status is kept: a state the build refuses (--load-state: "load state ... FAILED", exit 3) must not
    # look like a segment that merely produced no dump
    env "${env[@]}" "$@" "$exe" "${args[@]}" > "$log/run.log" 2>&1 && echo 0 > "$log/exit" || echo $? > "$log/exit"
}

compare() {  # TEST_DIR: compare dumps at each checkpoint with BizHawk (or the reference), print a table
    SEGMENTS_KNOWN_OK=$KNOWN_OK python3 -I - "$SEGDIR" "$1" "$CHECKPOINTS" <<'EOF'
import os, sys
seg, test, cps = sys.argv[1], sys.argv[2], [int(n) for n in sys.argv[3].split(',')]
known_ok = os.environ.get('SEGMENTS_KNOWN_OK') == '1'
truth = os.path.join(seg, 'bizhawk') if os.path.isdir(os.path.join(seg, 'bizhawk')) else os.path.join(seg, 'ref')
ref = os.path.join(seg, 'ref')
# memory compared: WRAM (W), cartridge RAM (B: save RAM, or BW-RAM on SA-1) and on SA-1 its I-RAM (I). Low RAM
# ($0000-$1FFF) is in WRAM, or on a game that uses the SA-1 as its main CPU, direct page in I-RAM and $0100-$1FFF in BW-RAM at
# the same offsets. Scratch $0000-$000F and the stack page $0100-$01FF are ignored in either place.
IGN = {'W': lambda k: k < 0x10 or 0x100 <= k <= 0x1FF, 'B': lambda k: 0x100 <= k <= 0x1FF, 'I': lambda k: k < 0x10}
def load(d, n):
    out = {}
    for tag, name in (('W', 'wram'), ('B', 'sram'), ('I', 'iram')):
        p = os.path.join(d, '%s_%06d.bin' % (name, n))
        if os.path.exists(p):
            out[tag] = open(p, 'rb').read()
    return out if 'W' in out else None
def addr(name, default):
    v = os.environ.get(name, default)
    return None if v == 'none' else int(v, 16)
MODE_A, LEVEL_A = addr('TAS_MODE_ADDR', 'none'), addr('TAS_LEVEL_ADDR', 'none')
def place(m):
    """(level, mode) bytes named by --place (none: 0), in BW-RAM when the dump is from an SA-1 cart"""
    r = m['B'] if 'I' in m and 'B' in m else m['W']
    return tuple(r[a] if a is not None else 0 for a in (LEVEL_A, MODE_A))
def diff(a, b):
    return {(t, k) for t in a if t in b for k in range(min(len(a[t]), len(b[t])))
            if a[t][k] != b[t][k] and not IGN[t](k)}
def png(path):
    """(w, h, bytes per pixel, rows) of an 8-bit RGB/RGBA non-interlaced PNG, or None"""
    import struct, zlib
    d = open(path, 'rb').read()
    if d[:8] != b'\x89PNG\r\n\x1a\n': return None
    p, idat = 8, b''
    while p < len(d):
        n, t = struct.unpack('>I4s', d[p:p+8]); body = d[p+8:p+8+n]; p += 12 + n
        if t == b'IHDR': w, h, depth, ctype, _, _, il = struct.unpack('>IIBBBBB', body)
        elif t == b'IDAT': idat += body
    if depth != 8 or il or ctype not in (2, 6): return None
    bpp = 3 if ctype == 2 else 4
    raw = zlib.decompress(idat); stride = w * bpp; rows = []; prev = bytearray(stride); q = 0
    for _ in range(h):
        f = raw[q]; line = bytearray(raw[q+1:q+1+stride]); q += 1 + stride
        for i in range(stride):
            a = line[i-bpp] if i >= bpp else 0; b = prev[i]; c = prev[i-bpp] if i >= bpp else 0
            if f == 1: line[i] = (line[i] + a) & 255
            elif f == 2: line[i] = (line[i] + b) & 255
            elif f == 3: line[i] = (line[i] + (a + b) // 2) & 255
            elif f == 4:
                pa, pb, pc = abs(b - c), abs(a - c), abs(a + b - 2 * c)
                line[i] = (line[i] + (a if pa <= pb and pa <= pc else b if pb <= pc else c)) & 255
        rows.append(bytes(line)); prev = line
    return w, h, bpp, rows
def ppu_line(truth, test, n):
    """VRAM/CGRAM/OAM byte differences and rendered-frame pixel differences between two dump dirs at game frame N"""
    out = []
    for name in ('vram', 'cgram', 'oam'):
        a, b = [os.path.join(x, '%s_%06d.bin' % (name, n)) for x in (test, truth)]
        if os.path.exists(a) and os.path.exists(b):
            x, y = open(a, 'rb').read(), open(b, 'rb').read()
            out.append('%s %d' % (name, sum(1 for k in range(min(len(x), len(y))) if x[k] != y[k]) + abs(len(x) - len(y))))
    s = ''
    if out: s = ' '.join(out) + ' bytes differ'
    a, b = [os.path.join(x, 'frame_%06d.png' % n) for x in (test, truth)]
    if os.path.exists(a) and os.path.exists(b):
        x, y = png(a), png(b)
        if x is None or y is None: s += ', frame: unreadable PNG'
        elif x[:2] != y[:2]: s += ', frame: size %dx%d vs %dx%d' % (x[0], x[1], y[0], y[1])
        else:
            bad = sum(1 for r in range(x[1]) for c in range(x[0])
                      if x[3][r][c*x[2]:c*x[2]+3] != y[3][r][c*y[2]:c*y[2]+3])
            s += ', frame: %d of %d pixels differ' % (bad, x[0] * x[1])
    return ('\n%21sppu: %s' % ('', s.lstrip(', '))) if s else ''
fails = 0
stale = 0
differs = 0
same_as_ref = os.path.realpath(test) == os.path.realpath(ref)
print('truth: %s' % ('BizHawk' if truth.endswith('bizhawk') else 'reference build'))
for i in range(1, len(cps)):
    n = cps[i]
    t, x, r = load(truth, n), load(test, n), load(ref, n)
    if t is None:
        print('%7d..%-7d  no truth dump' % (cps[i-1], n)); fails += 1; continue
    if x is None:
        log = os.path.join(os.path.dirname(os.path.normpath(test)), 'seg_%d' % cps[i-1], 'run.log')
        try: text = open(log, errors='replace').read()
        except OSError: text = ''
        if cps[i-1] and ('load state' in text and 'FAILED to load' in text):
            print('%7d..%-7d  FAIL  state_%06d.state FAILED to load (stale or incompatible state file: the build refused it;'
                  ' regenerate with segments.sh setup)' % (cps[i-1], n, cps[i-1])); stale += 1
        else:
            print('%7d..%-7d  FAIL  did not reach the checkpoint (crash or hang; see its run.log)' % (cps[i-1], n))
        fails += 1; continue
    # bytes that already differ between the reference run and BizHawk are known; checking the reference run itself
    # (setup) reports all of its differences
    known = diff(r, t) if r is not None and truth.endswith('bizhawk') and not same_as_ref else set()
    d = diff(x, t)
    new = sorted(d - known)
    (xl, xm), (tl, tm) = place(x), place(t)
    # strict (default): any byte differing from the truth fails; --known-ok: only bytes new against the reference fail
    ok = (xl, xm) == (tl, tm) and not (new if known_ok else d)
    fails += not ok
    differs += bool(d)
    print('%7d..%-7d  %s  level %02X/%02X mode %02X/%02X  %d bytes differ, %d new%s' % (
        cps[i-1], n, 'ok  ' if ok else 'FAIL', xl, tl, xm, tm, len(d), len(new),
        (': ' + ' '.join('%s%05X(%02X/%02X)' % (tg, k, x[tg][k], t[tg][k]) for tg, k in new[:12])) if new else '')
          + ppu_line(truth, test, n))
print('%d of %d segments failed' % (fails, len(cps) - 1))
if stale: print('%d segment(s) never ran: their saved state did not load (not a checked pass)' % stale)
print('%d of %d segments differ from the %s at all' % (differs, len(cps) - 1,
      'BizHawk' if truth.endswith('bizhawk') else 'reference build'))
sys.exit(1 if fails else 0)
EOF
}

[ $# -ge 1 ] || die "usage: see the header of $0"
cmd=$1; shift
case $cmd in
setup)
    [ $# -ge 6 ] || die "setup SEGDIR EXE ROM SCRIPT END STEP [--poweron DIR] [--bizhawk EMUHAWK MOVIE|- BIZHAWK_ROM] [--env NAME=VALUE]... [--place MODE_ADDR LEVEL_ADDR] [--ppu]"
    SEGDIR=$1; EXE=$(abs "$2"); ROM=$(abs "$3"); SCRIPT=$(abs "$4"); END=$5; STEP=$6; shift 6
    POWERON= BZ= MOVIE= BZROM= RUN_ENV=() PLACE_MODE=none PLACE_LEVEL=none PPU=0
    while [ $# -gt 0 ]; do
        case $1 in
            --poweron) POWERON=$(abs "$2"); shift 2 ;;
            --bizhawk) BZ=$(abs "$2"); MOVIE=$3; [ "$MOVIE" = - ] || MOVIE=$(abs "$3"); BZROM=$(abs "$4"); shift 4 ;;
            --env) [[ ${2-} =~ ^[A-Za-z_][A-Za-z0-9_]*= ]] || die "--env needs NAME=VALUE"; RUN_ENV+=("$2"); shift 2 ;;
            --place) PLACE_MODE=$2 PLACE_LEVEL=$3; shift 3 ;;
            --ppu) PPU=1; shift ;;
            *) die "unknown option $1" ;;
        esac
    done
    [ "$PPU" = 1 ] && RUN_ENV+=(SNESRECOMP_PPU_DUMP=1 TAS_PPU=1 TAS_SHOTS=1)
    RUN_ENV+=("TAS_MODE_ADDR=$PLACE_MODE" "TAS_LEVEL_ADDR=$PLACE_LEVEL")
    for kv in ${RUN_ENV[@]+"${RUN_ENV[@]}"}; do export "${kv%%=*}=${kv#*=}"; done
    mkdir -p "$SEGDIR"; SEGDIR=$(cd "$SEGDIR" && pwd)
    CHECKPOINTS=$(seq -s, 0 "$STEP" "$END"); [ "${CHECKPOINTS##*,}" = "$END" ] || CHECKPOINTS="$CHECKPOINTS,$END"
    INNER=$(tr ',' '\n' <<<"$CHECKPOINTS" | sed '1d;$d' | paste -sd,)
    LATER=$(tr ',' '\n' <<<"$CHECKPOINTS" | sed '1d' | paste -sd,)
    printf 'SCRIPT=%q\nPOWERON=%q\nCHECKPOINTS=%q\n' "$SCRIPT" "$POWERON" "$CHECKPOINTS" > "$SEGDIR/segments.conf"
    for kv in ${RUN_ENV[@]+"${RUN_ENV[@]}"}; do printf 'export %s=%q\n' "${kv%%=*}" "${kv#*=}"; done >> "$SEGDIR/segments.conf"
    # BizHawk's dumps depend only on the movie: without --bizhawk an existing set is kept (a new reference build
    # against the same movie), with it they are made again.
    # --ppu: a config that fills the capture with the 256x224 frame (no pixel-aspect correction), like BizHawk's screenshot, and
    # with HD mode 7 off (its fractional, untruncated sampling is not the hardware's)
    [ "$PPU" = 1 ] && printf '[Graphics]\nIgnoreAspectRatio = 1\nMode7Enabled = 0\n' > "$SEGDIR/ppu-config.ini"
    rm -rf "$SEGDIR/states" "$SEGDIR/ref"; mkdir -p "$SEGDIR/states" "$SEGDIR/ref"
    if [ -n "$BZ" ]; then
        rm -rf "$SEGDIR/bizhawk"; mkdir -p "$SEGDIR/bizhawk"
        # MOVIE "-": no movie; BizHawk plays SCRIPT itself (TAS_SCRIPT, see bizhawk_dump_game_frames.lua)
        bzargs=(); bzenv=()
        if [ "$MOVIE" = - ]; then bzenv=(TAS_SCRIPT="$SCRIPT"); else bzargs=(--movie="$MOVIE"); fi
        (cd "$(dirname "$BZ")" && env TAS_OUT="$SEGDIR/bizhawk" TAS_GAME_FRAMES="$LATER" "${bzenv[@]}" \
            "$BZ" "${bzargs[@]}" --lua="$HERE/bizhawk_dump_game_frames.lua" "$BZROM" > "$SEGDIR/bizhawk.log" 2>&1) &
    fi
    echo "reference run to game frame $END (states at $INNER) ..."
    run_build "$EXE" "$ROM" "$SCRIPT" "$SEGDIR/ref-run" 0 "$END" \
        SNESRECOMP_STATE_SAVE="$SEGDIR/states:$INNER" SNESRECOMP_RAM_SAVE="$SEGDIR/ref:$LATER"
    mv "$SEGDIR"/ref-run/run.log "$SEGDIR/ref.log"; rm -rf "$SEGDIR/ref-run"
    wait
    echo "states: $(ls "$SEGDIR/states" | wc -l), reference dumps: $(ls "$SEGDIR/ref" | grep -c wram), BizHawk dumps: $(ls "$SEGDIR/bizhawk" 2>/dev/null | grep -c wram || true)"
    if [ -d "$SEGDIR/bizhawk" ]; then echo "reference build against BizHawk:"; compare "$SEGDIR/ref" || true; fi
    ;;
check)
    [ $# -ge 3 ] || die "check SEGDIR EXE ROM [--jobs N] [--out DIR] [--known-ok]"
    SEGDIR=$(cd "$1" && pwd); EXE=$(abs "$2"); ROM=$(abs "$3"); shift 3
    JOBS=$(nproc); OUT=$SEGDIR/check
    while [ $# -gt 0 ]; do
        case $1 in
            --jobs) JOBS=$2; shift 2 ;;
            --out) OUT=$2; shift 2 ;;
            --known-ok) KNOWN_OK=1; shift ;;
            *) die "unknown option $1" ;;
        esac
    done
    # shellcheck disable=SC1091
    . "$SEGDIR/segments.conf"
    rm -rf "$OUT"; mkdir -p "$OUT/dumps"; OUT=$(cd "$OUT" && pwd)
    export -f run_build; export SEGDIR POWERON
    IFS=, read -ra CP <<<"$CHECKPOINTS"
    start=$(date +%s)
    for ((i = 1; i < ${#CP[@]}; i++)); do echo "${CP[i-1]} ${CP[i]}"; done |
        xargs -P "$JOBS" -L1 bash -c 'run_build "$0" "$1" "$2" "$3/seg_$4" "$4" "$5" SNESRECOMP_RAM_SAVE="$3/dumps:$5"' \
            "$EXE" "$ROM" "$SCRIPT" "$OUT"
    echo "$(( ${#CP[@]} - 1 )) segments in $(( $(date +%s) - start )) s"
    compare "$OUT/dumps"
    ;;
*) die "unknown command $cmd" ;;
esac
