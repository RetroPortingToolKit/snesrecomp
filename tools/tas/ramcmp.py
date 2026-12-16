"""Compare WRAM dumps of two runs taken at the same game frames.

    python3 -I ramcmp.py DIR_A DIR_B [--ignore START-END ...] [--place MODE_ADDR LEVEL_ADDR]

Both directories hold wram_N.bin files where N is the game frame: the Nth controller read since power-on
(BizHawk: tools/tas/bizhawk_dump_game_frames.lua; recompiled build: SNESRECOMP_RAM_SAVE with
SNESRECOMP_INPUT_CLOCK=joypad). Dumps are paired by N only. For each N present on both sides it prints how many
bytes differ, and the addresses that differ for the first time (not at any earlier N). --ignore takes WRAM ranges
(hex) to leave out, e.g. 0100-01FF for the stack page. --place (hex WRAM offsets) adds the game's mode and level/room
bytes to each line.
"""
import glob, os, sys


def dumps(d):
    return {int(os.path.basename(p)[5:-4]): p for p in glob.glob(os.path.join(d, 'wram_*.bin'))}


def main():
    if len(sys.argv) < 3:
        print(__doc__); return 2
    a, b = dumps(sys.argv[1]), dumps(sys.argv[2])
    ignore, place = [], None
    args = sys.argv[3:]
    while args:
        if args[0] == '--ignore':
            lo, hi = (int(v, 16) for v in args[1].split('-')); ignore.append((lo, hi)); args = args[2:]
        elif args[0] == '--place' and len(args) >= 3:
            place = (int(args[1], 16), int(args[2], 16)); args = args[3:]
        else:
            print(__doc__); return 2
    keep = lambda k: not any(lo <= k <= hi for lo, hi in ignore)
    common = sorted(set(a) & set(b))
    print(f'{len(common)} game frames on both sides ({len(a)} / {len(b)} dumps)')
    seen = set()
    for n in common:
        x, y = open(a[n], 'rb').read(), open(b[n], 'rb').read()
        diff = [k for k in range(min(len(x), len(y))) if x[k] != y[k] and keep(k)]
        new = [k for k in diff if k not in seen]
        line = f'game frame {n:7}: '
        if place:
            line += f'mode {x[place[0]]:02X}/{y[place[0]]:02X} level {x[place[1]]:02X}/{y[place[1]]:02X} | '
        line += f'{len(diff)} bytes differ'
        if new:
            line += ', new: ' + ' '.join(f'{k:05X}({x[k]:02X}/{y[k]:02X})' for k in new[:20]) + (' ...' if len(new) > 20 else '')
        print(line)
        seen.update(diff)
    return 0


if __name__ == '__main__':
    sys.exit(main())
