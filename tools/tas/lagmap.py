"""Where a build gains or loses lag frames against BizHawk.

    python3 -I lagmap.py BIZHAWK_TRACE CLOCK_LOG START [--context N]

BIZHAWK_TRACE is trace.txt from tools/tas/bizhawk_dump_loads.lua (one line per BizHawk frame; 5th column 1 = lag frame).
CLOCK_LOG is SNESRECOMP_INPUT_CLOCK_LOG of a run that started at the end of game frame START (a segment state, with
SNESRECOMP_GAME_FRAME_START=START): "<host frame> <game frame being played>" per host frame. Game frame N = the Nth
controller read since power-on on both sides. Every lag frame is counted against the game frame that ends it, the
same way on both sides. Prints each game frame from START on where the build's lag frames differ from BizHawk's,
with the level/mode BizHawk shows there, so the loads or events that run too fast or too slow can be located.
"""
import sys


def bizhawk_lag(path):
    """{game frame: lag frames before it}, and {game frame: (mode, level)}"""
    lag, where, g, pending = {}, {}, 0, 0
    for line in open(path):
        p = line.split()
        if len(p) < 5:
            continue
        if p[4] == '1':
            pending += 1
            continue
        g += 1
        lag[g], where[g], pending = pending, (p[1], p[2]), 0
    return lag, where


def build_lag(path):
    """{game frame: lag frames before it}: host frames logged with the same game frame, less the one that reads"""
    count = {}
    for line in open(path):
        p = line.split()
        if len(p) == 2:
            count[int(p[1])] = count.get(int(p[1]), 0) + 1
    return {g: n - 1 for g, n in count.items()}


def main():
    args = [a for a in sys.argv[1:] if not a.startswith('--')]
    if len(args) != 3:
        sys.exit(__doc__)
    blag, where = bizhawk_lag(args[0])
    olag = build_lag(args[1])
    start = int(args[2])
    total_b = total_o = 0
    last = max(olag)
    for g in sorted(k for k in olag if k > start):
        if g not in blag:
            break
        b, o = blag[g], olag[g]
        if g == last:           # the last logged game frame may be cut short by the exit
            break
        total_b += b; total_o += o
        if b != o:
            mode, lvl = where[g]
            print(f'game frame {g}: BizHawk {b} lag frame(s), build {o}  (mode {mode} level {lvl})  '
                  f'running total {total_o - total_b:+d}')
    print(f'from {start}: BizHawk {total_b} lag frames, build {total_o}, difference {total_o - total_b:+d}')


if __name__ == '__main__':
    main()
