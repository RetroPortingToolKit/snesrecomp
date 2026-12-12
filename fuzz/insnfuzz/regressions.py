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

    # XCE into emulation must pin S to page 1 (S high = $01). The trailing
    # RTS then pops from $0182/$0183, not $0A82/$0A83.
    add(code=[0xFB], m=0, x=0, s=0x0A81, flags='C')

    return out
