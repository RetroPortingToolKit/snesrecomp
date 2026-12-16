#!/usr/bin/env python3
"""nmicheck.py OURS BIZHAWK [MAX_GAME_FRAME [FIRST_DIFF_FILE]]: compare per-NMI entry clock and resume PC against BizHawk's log.
OURS lines: "N g<frame> pc=<hex> m=<master clock>" (SNESRECOMP_NMI_LOG); BIZHAWK lines: "N g<frame> <cycles> pc=<hex>"
(bizhawk_nmi_log.lua). An NMI is keyed by (game frame, ordinal within that frame). The clock origins are compared through
the first NMI both logs have (the offset is printed; 0 when both count from power-on). Exit 0 when every NMI matches."""
import re, sys
def load(path, ours):
    d, seen = {}, {}
    for l in open(path):
        m = re.match(r'N g(\d+) (?:pc=([0-9A-Fa-f]+) m=(\d+)|(\d+) pc=([0-9A-Fa-f]+))$', l.strip())
        if not m: continue
        g = int(m.group(1)); n = seen.get(g, 0); seen[g] = n + 1
        pc, clk = (m.group(2), m.group(3)) if m.group(2) else (m.group(5), m.group(4))
        d[(g, n)] = (int(clk), int(pc, 16))
    return d
ours, bz = load(sys.argv[1], True), load(sys.argv[2], False)
top = int(sys.argv[3]) if len(sys.argv) > 3 else max(k[0] for k in bz)
# only frames both sides ran completely: ours stops after game frame `top` (its last NMI may be the next frame's)
ours = {k: v for k, v in ours.items() if k[0] <= top}; bz = {k: v for k, v in bz.items() if k[0] <= top}
keys = sorted(set(ours) | set(bz))
common = [k for k in keys if k in ours and k in bz]
if not common: print('nmicheck: no NMI in common (is SNESRECOMP_NMI_LOG supported by this build?)'); sys.exit(2)
off = ours[common[0]][0] - bz[common[0]][0]
match, first, bad, clk, pconly, firstclk = 0, None, 0, 0, 0, None
for k in keys:
    o, b = ours.get(k), bz.get(k)
    ok = o is not None and b is not None and o[0] - b[0] == off and o[1] == b[1]
    if ok: match += 1
    else:
        bad += 1
        if first is None: first = k
        if o is None or b is None or o[0] - b[0] != off:
            clk += 1
            if firstclk is None: firstclk = k
        else: pconly += 1
print('nmicheck: %d NMIs to game frame %d, %d match (clock offset %+d), %d differ (%d by entry clock, %d by resume PC only)' % (
    len(keys), top, match, off, bad, clk, pconly))
if firstclk is not None and firstclk != first: print('nmicheck: first entry-clock difference at game frame %d (NMI %d of that frame)' % firstclk)
if first is None:
    print('nmicheck: all NMI entry clocks and resume PCs match BizHawk'); sys.exit(0)
g, n = first; o, b = ours.get(first), bz.get(first)
if len(sys.argv) > 4: open(sys.argv[4], 'w').write('%d\n' % g)
if o and b:
    print('nmicheck: first difference at game frame %d (NMI %d of that frame): clock %s%d vs BizHawk (ours - bizhawk - offset), '
          'resume pc ours $%04X, BizHawk $%04X' % (g, n, '+' if o[0] - b[0] - off >= 0 else '', o[0] - b[0] - off, o[1], b[1]))
else:
    print('nmicheck: first difference at game frame %d (NMI %d of that frame): only %s has it' % (g, n, 'ours' if o else 'BizHawk'))
# the next few, to see whether it is a one-off or a drift
shown = 0
for k in keys:
    if k <= first: continue
    o, b = ours.get(k), bz.get(k)
    if o and b and (o[0] - b[0] != off or o[1] != b[1]):
        print('  also g%d.%d: clock %+d, pc $%04X vs $%04X' % (k[0], k[1], o[0] - b[0] - off, o[1], b[1])); shown += 1
        if shown == 3: break
sys.exit(1)
