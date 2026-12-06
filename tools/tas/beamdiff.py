"""Line up a beam trace of the build (SNESRECOMP_BEAM_TRACE) with a BizHawk bsnes trace (Trace Logger, 65816) and
report where the build's timing drifts from bsnes.

    python3 -I beamdiff.py OURS BIZHAWK [--all | --durations | --events]

Instructions are matched on PC and registers (A X Y S D B); a stretch where the two sides run different instructions
(interrupt entry at a different point, a wait loop spinning a different number of times) is skipped by searching
ahead on both sides for the next common instruction. The drift of a matched instruction is (its clock on our side -
its clock in bsnes) - the same at the first match, in master clocks, with clocks counted from V/H (1364 per line).
BizHawk's H is in dots (4 master clocks; the two long dots are ignored). Refresh and DMA time land a few instructions
apart on the two sides, so drift is sampled only past refresh (H 600-1300 on both sides) and reported when it moves
more than 6 clocks from the last report (as a rolling median of 15 settled samples, so a DMA charged on either side of
the next instruction's trace point does not show), with the instructions just before it: the cycles that differ are in the
instructions since the last report.
"""
import re
import sys

LINE = 1364
FRAME = 262 * LINE
WINDOW = 15     # settled samples in the rolling median

OURS = re.compile(r'^([0-9A-F]{2})/([0-9A-F]{4}) A:([0-9A-F]{4}) X:([0-9A-F]{4}) Y:([0-9A-F]{4}) S:([0-9A-F]{4}) '
                  r'D:([0-9A-F]{4}) B:([0-9A-F]{2}) P:([0-9A-F]{2}) (?:M:\d+ )?V:\s*(\d+) H:\s*(\d+)( I)?')
BZ = re.compile(r'^([0-9a-f]{6})\s+(.*?)\s+A:([0-9a-f]{4}) X:([0-9a-f]{4}) Y:([0-9a-f]{4}) S:([0-9a-f]{4}) '
                r'D:([0-9a-f]{4}) B:([0-9a-f]{2}) (\S{8}) V:([0-9a-f]+) H:([0-9a-f]+)')


def clocks(rows):
    """Running clock from V/H (wraps add a frame)."""
    base, last = 0, None
    for r in rows:
        t = r['v'] * LINE + r['h']
        if last is not None and t + base < last - FRAME // 2:
            base += FRAME
        r['t'] = t + base
        last = r['t']
    return rows


def read_ours(path):
    rows = []
    for line in open(path):
        m = OURS.match(line)
        if m:
            g = m.groups()
            rows.append({'pc': int(g[0] + g[1], 16), 'key': tuple(int(x, 16) for x in g[2:8]),
                         'v': int(g[9]), 'h': int(g[10]), 'txt': line.rstrip()})
        elif line.startswith('frame'):
            rows.append({'frame': line.strip()})
    # a compiled block that hands its first instruction to the interpreter is logged twice (block entry, then the
    # interpreter step): keep the interpreter's line
    out = []
    for r in rows:
        if out and 'pc' in r and 'pc' in out[-1] and r['txt'].endswith(' I') and out[-1]['pc'] == r['pc'] \
                and out[-1]['key'] == r['key'] and not out[-1]['txt'].endswith(' I'):
            out[-1] = r
        else:
            out.append(r)
    return out


def read_bz(path):
    rows = []
    for line in open(path):
        m = BZ.match(line)
        if m:
            g = m.groups()
            rows.append({'pc': int(g[0], 16), 'key': tuple(int(x, 16) for x in g[2:8]),
                         'v': int(g[9], 16), 'h': int(g[10], 16) * 4, 'txt': line.rstrip()})
    return rows


def fold(pc):
    """LoROM: banks $80-$FF are the $00-$7F code (the build names the bank it compiled; bsnes the one it ran in)."""
    return pc if (pc >> 16) in (0x7E, 0x7F, 0xFE, 0xFF) else pc & 0x7FFFFF


def key(r):
    k = r['key']
    # accumulator high byte/index high bytes can differ in 8-bit modes between tracers: compare low bytes of A,
    # full X Y S D B
    return (fold(r['pc']), k[0] & 0xFF, k[1], k[2], k[3], k[4], k[5])


def durations(ours, bz, pairs):
    """--durations: for every instruction matched together with the one after it on both sides, its length on each
    side; per PC the median difference (build - bsnes), so a mispriced instruction shows although refresh, DMA and the
    dot rounding of bsnes' H add to some samples."""
    from collections import defaultdict
    diff = defaultdict(list)
    text = {}
    for (i, j), (i2, j2) in zip(pairs, pairs[1:]):
        if i2 != i + 1 or j2 != j + 1:
            continue
        d = (ours[i2]['t'] - ours[i]['t']) - (bz[j2]['t'] - bz[j]['t'])
        pc = fold(bz[j]['pc'])
        diff[pc].append(d)
        text[pc] = bz[j]['txt'][:32]
    if '--events' in sys.argv:
        run = 0
        for (i, j), (i2, j2) in zip(pairs, pairs[1:]):
            if i2 != i + 1 or j2 != j + 1:
                continue
            d = (ours[i2]['t'] - ours[i]['t']) - (bz[j2]['t'] - bz[j]['t'])
            run += d
            if abs(d) >= 20:
                ab = ours[i2]['t'] - bz[j2]['t'] - (ours[pairs[0][0]]['t'] - bz[pairs[0][1]]['t'])
                print(f'{d:+6d} abs {ab:+6d}  ours V{ours[i]["v"]:3d} H{ours[i]["h"]:4d}-{ours[i2]["h"]:4d}  '
                      f'bsnes V{bz[j]["v"]:3d} H{bz[j]["h"]:4d}-{bz[j2]["h"]:4d}  {bz[j]["txt"][:30]}{" I" if ours[i]["txt"].endswith(" I") else ""}')
        return
    rows = []
    total = 0
    for pc, ds in diff.items():
        ds.sort()
        med = ds[len(ds) // 2]
        total += sum(ds)
        rows.append((med * len(ds), med, len(ds), pc))
    rows.sort()
    print(f'{"pc":>6} {"n":>5} {"median":>7} {"sum":>7}  instruction (bsnes)')
    for tot, med, n, pc in rows:
        if abs(med) >= 4:
            print(f'{pc:06x} {n:5d} {med:+7d} {tot:+7d}  {text[pc]}')
    print(f'sum of all differences {total:+d} over {sum(len(v) for v in diff.values())} instructions')


def main():
    args = [a for a in sys.argv[1:] if not a.startswith('--')]
    show_all = '--all' in sys.argv
    ours_all = read_ours(args[0])
    ours = clocks([r for r in ours_all if 'pc' in r])
    bz = clocks(read_bz(args[1]))
    bidx = {}
    for j, r in enumerate(bz):
        bidx.setdefault(key(r), []).append(j)
    i = j = 0
    # first common instruction
    while i < len(ours) and not bidx.get(key(ours[i])):
        i += 1
    j = bidx[key(ours[i])][0]
    zero = ours[i]['t'] - bz[j]['t']
    drift, skipped, prev_match, window, pairs = None, 0, False, [], []
    while i < len(ours) and j < len(bz):
        if key(ours[i]) != key(bz[j]):
            # resync: nearest pair ahead
            best = None
            for di in range(0, 400):
                if i + di >= len(ours):
                    break
                for jj in bidx.get(key(ours[i + di]), ()):
                    if jj > j and (best is None or di + (jj - j) < best[0]):
                        best = (di + (jj - j), i + di, jj)
                    if jj > j:
                        break
                if best and best[0] <= di:
                    break
            if not best:
                break
            if show_all or True: print(f'  -- unmatched: {best[1] - i} of ours, {best[2] - j} of bsnes, from ours {ours[i]["txt"][:7]} '
                  f'/ bsnes {bz[j]["txt"][:6]}')
            skipped += 1
            prev_match = False
            i, j = best[1], best[2]
            continue
        d = ours[i]['t'] - bz[j]['t'] - zero
        # settled drift: both sides between refresh (H ~540) and the end of the line, and the instruction before
        # matched too, so refresh or a DMA charged a few instructions apart on the two sides does not show
        settled = 600 <= ours[i]['h'] <= 1300 and 600 <= bz[j]['h'] <= 1300 and prev_match
        prev_match = True
        if settled:
            window.append(d)
            del window[:-WINDOW]
        med = sorted(window)[len(window) // 2] if len(window) == WINDOW else None
        if show_all or med is not None and (drift is None or abs(med - drift) > 6):
            d = d if show_all else med
            print(f'drift {d:+6d}  ours V{ours[i]["v"]:3d} H{ours[i]["h"]:4d}  bsnes V{bz[j]["v"]:3d} H{bz[j]["h"]:4d}  '
                  f'{bz[j]["txt"][:40]}')
            if drift is not None and not show_all:
                for k in (2, 1):
                    print(f'        after  {bz[j - k]["txt"][:40]}' if j >= k else '')
            drift = d
        pairs.append((i, j))
        i += 1
        j += 1
    if '--durations' in sys.argv or '--events' in sys.argv:
        durations(ours, bz, pairs)
        return
    print(f'end: ours {i}/{len(ours)}, bsnes {j}/{len(bz)}, final drift {drift:+d}, resyncs {skipped}')


if __name__ == '__main__':
    main()
