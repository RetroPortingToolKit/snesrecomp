"""How long the sound driver takes to answer the CPU's command before an SPC upload, on both sides.

    python3 -I spcwait.py OURS BIZHAWK WAIT_PC READY_PC

WAIT_PC / READY_PC (hex, bank included): the game's wait loop (cmp $2140 / bne, waiting for the IPL uploader's $BBAA)
and the first instruction after it. For every such wait, the time from the last CPU write to $2141 before it (the
command that sends the driver back to the uploader) to the first pass through READY_PC (the loop has seen $BBAA), in master clocks, on each side. Our trace has no operand addresses, so the
command write is found by its PC in the bsnes trace.
"""
import re
import sys

LINE, FRAME = 1364, 262 * 1364
BZ = re.compile(r'^([0-9a-f]{6})  (\S+)\s+(\S*)\s+(?:\[([0-9a-f]{6})\])?.* V:([0-9a-f]+) H:([0-9a-f]+)')
OURS = re.compile(r'^([0-9A-F]{2})/([0-9A-F]{4}) .* V:\s*(\d+) H:\s*(\d+)')


def fold(pc):
    return pc if (pc >> 16) in (0x7E, 0x7F) else pc & 0x7FFFFF


def clocked(rows):
    base, last, out = 0, None, []
    for pc, ea, v, h in rows:
        t = v * LINE + h
        if last is not None and t + base < last - FRAME // 2:
            base += FRAME
        last = t + base
        out.append((pc, ea, last))
    return out


def read_bz(path):
    rows = []
    for line in open(path):
        m = BZ.match(line)
        if m:
            rows.append((fold(int(m[1], 16)), int(m[4], 16) & 0xFFFF if m[4] else None, int(m[5], 16), int(m[6], 16) * 4))
    return clocked(rows)


def read_ours(path):
    rows = []
    for line in open(path):
        m = OURS.match(line)
        if m:
            rows.append((fold(int(m[1] + m[2], 16)), None, int(m[3]), int(m[4])))
    return clocked(rows)


def waits(rows, cmd_pcs):
    out, last_cmd, waiting = [], None, None
    for pc, ea, t in rows:
        if pc in cmd_pcs:
            last_cmd = t
        elif pc == WAIT_PC and waiting is None:
            waiting = t
        elif pc == READY_PC and waiting is not None:
            out.append((last_cmd, waiting, t))
            waiting = None
    return out


if len(sys.argv) != 5:
    sys.exit(__doc__)
WAIT_PC, READY_PC = fold(int(sys.argv[3], 16)), fold(int(sys.argv[4], 16))
bz = read_bz(sys.argv[2])
cmd_pcs = {pc for pc, ea, t in bz if ea == 0x2141}
ours = read_ours(sys.argv[1])
wb, wo = waits(bz, cmd_pcs), waits(ours, cmd_pcs)
print('command write PCs', ' '.join('%06x' % p for p in sorted(cmd_pcs)))
for k, (b, o) in enumerate(zip(wb, wo)):
    gb, go = b[2] - b[0], o[2] - o[0]
    print(f'wait {k}: command->ready bsnes {gb:9d}  ours {go:9d}  diff {go - gb:+8d} clocks '
          f'({(go - gb) / 1364:+.1f} lines); loop spin bsnes {b[2] - b[1]:9d} ours {o[2] - o[1]:9d}')
