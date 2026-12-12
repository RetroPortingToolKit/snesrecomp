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

    return out
