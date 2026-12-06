#!/usr/bin/env python3
"""Compare the sound driver's answers to the game's commands, from power-on, between BizHawk and a build.

    python3 -I spchandshakes.py WAITS OURS_PORTS READY_PC

WAITS: waits.txt from bizhawk_spc_waits.lua run with TAS_WAIT_PCS = the PCs that write the command to $2141 and the
PC after the "driver ready" wait (the loop that polls $2140 until the sound driver answers $BBAA), e.g.
<command write PCs>,<ready PC>. Lines "<frame> <pc> <master clock>"; BizHawk's emu.totalexecutedcycles() counts
the same master clocks from power-on as the build.
READY_PC: the "driver ready" PC from WAITS, 6 hex digits.
OURS_PORTS: the build's SNESRECOMP_PORT_LOG output (stderr; its "[pl] C<R|W> <value> <master> <spc> <port>" lines,
other lines are skipped), or those lines collapsed to "<master> C<R|W> <port> <value> x<count>".

For every ready event on BizHawk's side, prints the wait (ready - last command) on both sides and the offset of our
ready time from bsnes'. An offset that grows with time is an SPC/CPU clock-ratio difference; a jump of a driver tick
or more is a handshake that lands differently (a load that takes a frame more or less).
"""
import bisect
import sys

READY_PC = sys.argv[3].lower() if len(sys.argv) > 3 else sys.exit(__doc__)


def ours_waits(path):
    out, last, prev, armed = [], None, None, False
    for line in open(path):
        f = line.split()
        if f and f[0] == '[pl]' and len(f) == 6:
            k, v, m, p = f[1], f[2].upper(), f[3], f[5]
        elif len(f) == 5 and f[1] in ('CR', 'CW'):
            m, k, p, v, _ = f
        else:
            continue
        m, p = int(m), int(p)
        if k == 'CW' and p == 1:
            last, armed = m, True
        elif k == 'CR' and armed and prev and prev[:3] == ('CR', 0, 'AA') and p == 1 and v == 'BB':
            out.append((last, prev[3]))
            armed = False
        prev = (k, p, v, m)
    return out


def main():
    bz, last = [], 0
    for line in open(sys.argv[1]):
        if line.startswith("#"):
            continue
        f, pc, m = line.split()
        if pc == READY_PC:
            bz.append((int(f), last, int(m)))
        else:
            last = int(m)
    ours = ours_waits(sys.argv[2])
    ready = [r for _, r in ours]
    for f, cmd, rdy in bz:
        i = bisect.bisect_left(ready, rdy - 2000000)
        near = [o for o in ours[i:i + 8] if abs(o[1] - rdy) < 2000000]
        if not near:
            print('frame %6d  bsnes wait %7d  ours: no handshake within 2M clocks' % (f, rdy - cmd))
            continue
        o = min(near, key=lambda o: abs(o[1] - rdy))
        print('frame %6d  bsnes wait %7d  ours %7d  ready offset %+7d' % (f, rdy - cmd, o[1] - o[0], o[1] - rdy))


if __name__ == '__main__':
    main()
