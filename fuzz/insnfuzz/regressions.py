"""Pinned cases for bugs the fuzzer found. Run with every fuzz run (and by
tests/test_insnfuzz.py), so a fix that regresses fails even when the random
cases of that seed miss it. Ids start at 1,000,000 to stay clear of random
case indices. Each entry names the bug it pins.
"""
from gen import spec

BASE = 1_000_000


def cases():
    out = []

    def add(**kw):
        out.append(spec(BASE + len(out), **kw))

    # Word access at bank:$FFFF must take its high byte from (bank+1):$0000
    # for every DB/long/pointer-bank mode. Generated code called
    # cpu_read16/cpu_write16, which wrap inside the bank (7E:0000 here).
    data = [(0x7E, 0xFFFF, 0x11), (0x7F, 0x0000, 0x22), (0x7E, 0x0000, 0x33)]
    add(code=[0xAD, 0xFF, 0xFF], m=0, db=0x7E, pokes=data)             # LDA abs
    add(code=[0xAF, 0xFF, 0xFF, 0x7E], m=0, pokes=data)                # LDA long
    add(code=[0x99, 0x00, 0x80], m=0, x=0, db=0x7E, yr=0x7FFF,
        a=0x2211, pokes=data)                                          # STA abs,Y
    add(code=[0xEE, 0xFF, 0xFF], m=0, db=0x7E,
        pokes=[(0x7E, 0xFFFF, 0xFF), (0x7F, 0x0000, 0x00),
               (0x7E, 0x0000, 0x44)])                                  # INC abs
    add(code=[0xB2, 0x10], m=0, db=0x7E,
        pokes=data + [(0x7E, 0x0010, 0xFF), (0x7E, 0x0011, 0xFF)])     # LDA (dp)
    add(code=[0xA1, 0x10], m=0, x=1, xr=0x02, db=0x7E,
        pokes=data + [(0x7E, 0x0012, 0xFF), (0x7E, 0x0013, 0xFF)])     # LDA (dp,X)
    add(code=[0xA7, 0x10], m=0, pokes=data + [(0x7E, 0x0010, 0xFF),
        (0x7E, 0x0011, 0xFF), (0x7E, 0x0012, 0x7E)])                   # LDA [dp]
    add(code=[0x0C, 0xFF, 0xFF], m=0, db=0x7E, a=0x0101, pokes=data)  # TSB abs

    # XCE into emulation must pin S to page 1 (S high = $01). The trailing
    # RTS then pops from $0182/$0183, not $0A82/$0A83.
    add(code=[0xFB], m=0, x=0, s=0x0A81, flags='C')

    # RTI in emulation mode pulls P, PCL, PCH only: no PB, 6 cycles.
    # interp816 always pulled PB and charged the native cycle.
    add(code=[0x40], e=1, s=0x01F0, pokes=[(0x00, 0x01F1, 0x30),
        (0x00, 0x01F2, 0x34), (0x00, 0x01F3, 0x92), (0x00, 0x01F4, 0x55)])
    return out
