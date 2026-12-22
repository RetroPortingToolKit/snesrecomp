"""Case generator for the single-instruction differential fuzzer.

Every case is one 65816 instruction placed at a random PB:PC, followed by
RTS, recompiled to C by the real v2 emitter (emit_function, exactly the path
a port's bank files take). The C harness then runs the case through both the
generated function and interp816 from the same start state.

A case is a pure function of (seed, index): ``make_case(seed, i)`` seeds its
own RNG, so any single case can be regenerated and rerun on its own.

Control transfers get landing code so both sides stay inside the case:
  * conditional branches, BRA, BRL: the taken target holds ``DEX; RTS``,
    so a taken branch is visible in X (and N/Z) as well as in cycles;
  * JMP abs: target ``DEX; RTS``;
  * JSR abs: callee ``DEX; RTS``; JSL long (any ROM bank): callee
    ``DEX; RTL``. The callee is recompiled too and linked under the name the
    caller expects;
  * RTS / RTL / RTI are the instruction under test: they pop a frame of
    random stack bytes and both sides report the popped PC;
  * MVN / MVP run with a small A (0-31) so the move is bounded.
"""
from __future__ import annotations

import os
import random
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.abspath(os.path.join(HERE, '..', '..'))
sys.path.insert(0, HERE)
sys.path.insert(0, os.path.join(ROOT, 'recompiler'))

from opcodes import OPCODES, EXCLUDED, BRANCH8, operand_len  # noqa: E402

INCLUDED = [op for op in range(256) if op not in EXCLUDED]

RTS, RTL, DEX = 0x60, 0x6B, 0xCA

# Banks the recompiler's LoROM model treats as code (snes65816.is_rom_address:
# $00-$3F and $80-$FF at $8000-$FFFF). The emitter yields an empty body for a
# start PC outside them.
ROM_BANKS = [b for b in range(256) if b < 0x40 or b >= 0x80]


def canon_rom_bank(b):
    """Banks $80-$FD mirror $00-$7D in LoROM; $FE/$FF have no low twin
    that is ROM, so they stay distinct (matches harness canon())."""
    return b & 0x7F if (b & 0x7F) < 0x7E else b


def _r16(r):
    """16-bit value, biased toward ALU edge cases a quarter of the time."""
    if r.random() < 0.25:
        return r.choice([0x0000, 0x0001, 0x007F, 0x0080, 0x00FF, 0x0100,
                         0x7FFF, 0x8000, 0x8001, 0xFF7F, 0xFF80, 0xFFFF,
                         0x0099, 0x9999, 0x0909])
    return r.getrandbits(16)


def _operand(r, n):
    if n == 0:
        return []
    v = _r16(r) if n <= 2 else r.getrandbits(24)
    if n <= 2 and r.random() < 0.5:
        v = r.getrandbits(8 * n)
    return [(v >> (8 * k)) & 0xFF for k in range(n)]


def _overlaps(a0, alen, b0, blen):
    return a0 < b0 + blen and b0 < a0 + alen


def make_case(seed, idx):
    r = random.Random(f"insnfuzz:{seed}:{idx}")
    op = INCLUDED[(idx + seed * 7) % len(INCLUDED)]
    mnem, mode = OPCODES[op]
    e = 1 if r.random() < 0.15 else 0
    m, x = (1, 1) if e else (r.getrandbits(1), r.getrandbits(1))
    flags = {k: r.getrandbits(1) for k in 'CZVNDI'}
    a = _r16(r)
    xr = _r16(r)
    yr = _r16(r)
    if x:
        xr &= 0xFF
        yr &= 0xFF
    roll = r.random()
    d = 0 if roll < 0.2 else (r.getrandbits(8) << 8 if roll < 0.4 else r.getrandbits(16))
    db = r.getrandbits(8)
    pb = r.choice(ROM_BANKS)
    if e:
        s = 0x0100 | r.getrandbits(8)
    elif r.random() < 0.7:
        s = r.randint(0x0100, 0x1FFF)
    else:
        s = r.getrandbits(16)
    pc = r.randint(0x8100, 0xFE00)
    if op in (0x44, 0x54):
        a = r.randint(0, 31)          # MVN/MVP: bounded move (A+1 bytes)

    n = operand_len(op, m, x)
    operand = _operand(r, n)
    blocks = []                        # (bank, addr, bytes) landing code

    def pick_target(bank, avoid_len):
        while True:
            t = r.randint(0x8000, 0xFFFD)
            if canon_rom_bank(bank) != canon_rom_bank(pb) or \
                    not _overlaps(t, 2, pc, avoid_len):
                return t

    if op in BRANCH8:
        while True:
            rel = r.randint(-128, 127)
            if rel not in (-3, -2, -1):
                break
        operand = [rel & 0xFF]
        if rel:
            blocks.append((pb, (pc + 2 + rel) & 0xFFFF, [DEX, RTS]))
    elif op == 0x82:                   # BRL
        if r.random() < 0.1:
            t = (pc + 3) & 0xFFFF
        else:
            t = pick_target(pb, 4)
            blocks.append((pb, t, [DEX, RTS]))
        rel = (t - (pc + 3)) & 0xFFFF
        operand = [rel & 0xFF, rel >> 8]
    elif op in (0x20, 0x4C):           # JSR abs / JMP abs: same bank
        t = pick_target(pb, 4)
        operand = [t & 0xFF, t >> 8]
        blocks.append((pb, t, [DEX, RTS]))
    elif op == 0x22:                   # JSL long: any ROM bank
        tb = pb if r.random() < 0.3 else r.choice(ROM_BANKS)
        t = pick_target(tb, 5)
        operand = [t & 0xFF, t >> 8, tb]
        blocks.append((tb, t, [DEX, RTL]))

    code = [op] + operand + [RTS]
    return dict(id=idx, op=op, mnem=mnem, mode=mode, m=m, x=x, e=e,
                a=a, xr=xr, yr=yr, s=s, d=d, db=db, pb=pb, pc=pc,
                flags=flags, code=code, blocks=blocks,
                call=op in (0x20, 0x22))


def _rom_for(case):
    banks = [case['pb']] + [b for b, _, _ in case['blocks']]
    size = (max(b & 0x7F for b in banks) + 1) * 0x8000
    rom = bytearray(size)

    def put(bank, addr, data):
        off = (bank & 0x7F) * 0x8000 + (addr - 0x8000)
        rom[off:off + len(data)] = bytes(data)
    put(case['pb'], case['pc'], case['code'])
    for b, a, data in case['blocks']:
        put(b, a, data)
    return bytes(rom)


def emit_case(case):
    """Return C source for one case: the recompiled function (plus callee)."""
    from v2.emit_function import emit_function
    from v2.naming import default_func_name, variant_suffix
    rom = _rom_for(case)
    idx, m, x = case['id'], case['m'], case['x']
    out = [f"/* case {idx}: {case['mnem']} {case['mode']} "
           f"${case['pb']:02X}:{case['pc']:04X} "
           f"{' '.join('%02X' % b for b in case['code'])} m={m} x={x} e={case['e']} */"]
    defines = []
    if case['call']:
        tb, t, _ = case['blocks'][0]
        callee = f"c{idx}t"
        out.append(emit_function(rom, tb, t, m, x, func_name=callee))
        base = default_func_name(tb, t)
        for mm in (0, 1):
            for xx in (0, 1):
                name = base + variant_suffix(mm, xx)
                target = (callee + variant_suffix(mm, xx)
                          if (mm, xx) == (m, x) else 'insnfuzz_wrong_variant')
                defines.append(name)
                out.append(f"#define {name} {target}")
    out.append(emit_function(rom, case['pb'], case['pc'], m, x,
                             func_name=f"c{idx}"))
    for name in defines:
        out.append(f"#undef {name}")
    return "\n".join(out) + "\n"


def c_table_row(case):
    f = case['flags']
    p = (f['N'] << 7) | (f['V'] << 6) | (f['D'] << 3) | (f['I'] << 2) | \
        (f['Z'] << 1) | f['C']
    code = case['code'] + [0] * (8 - len(case['code']))
    blk = case['blocks'][0] if case['blocks'] else (0, 0, [])
    bb = list(blk[2]) + [0] * (4 - len(blk[2]))
    fn = f"c{case['id']}_M{case['m']}X{case['x']}"
    pokes = case.get('pokes', [])
    assert len(pokes) <= 6
    poke = ', '.join('{0x%02X, 0x%04X, 0x%02X}' % pk for pk in pokes) or '{0}'
    return ("{%d, 0x%02X, \"%s\", \"%s\", 0x%02X, 0x%04X, {%s}, %d, "
            "0x%02X, 0x%04X, {%s}, %d, %d, %d, %d, "
            "0x%04X, 0x%04X, 0x%04X, 0x%04X, 0x%04X, 0x%02X, 0x%02X, %s, "
            "%d, {%s}}" % (
                case['id'], case['op'], case['mnem'], case['mode'],
                case['pb'], case['pc'], ','.join('0x%02X' % b for b in code),
                len(case['code']), blk[0], blk[1],
                ','.join('0x%02X' % b for b in bb), len(blk[2]),
                case['m'], case['x'], case['e'],
                case['a'], case['xr'], case['yr'], case['s'], case['d'],
                case['db'], p, fn, len(pokes), poke))


def write_chunk(args):
    """Worker: emit one translation unit of cases. Returns (ids, errors)."""
    seed, ids, path = args
    parts = ['#include "insnfuzz.h"\n']
    rows, errors = [], []
    for i in ids:
        case = i if isinstance(i, dict) else make_case(seed, i)
        i = case['id']
        try:
            parts.append(emit_case(case))
            rows.append((i, c_table_row(case), f"c{i}_M{case['m']}X{case['x']}"))
        except Exception as exc:  # an emitter crash is itself a finding
            errors.append((i, case['mnem'], case['mode'],
                           f"{type(exc).__name__}: {exc}"))
    with open(path, 'w', newline='\n') as fh:
        fh.write("\n".join(parts))
    return rows, errors


def write_table(path, seed, rows):
    rows = sorted(rows)
    with open(path, 'w', newline='\n') as fh:
        fh.write('#include "insnfuzz.h"\n')
        for _, _, fn in rows:
            fh.write(f"RecompReturn {fn}(CpuState *cpu);\n")
        fh.write(f"const uint32_t g_fuzz_seed = {seed}u;\n")
        fh.write("const FuzzCase g_cases[] = {\n")
        for _, row, _ in rows:
            fh.write("  " + row + ",\n")
        fh.write("};\n")
        fh.write(f"const int g_ncases = {len(rows)};\n")


def spec(id, code, *, m=1, x=1, e=0, a=0, xr=0, yr=0, s=0x1FF0, d=0, db=0,
         pb=0x80, pc=0x9000, flags='', blocks=(), pokes=()):
    """A fully specified case (regressions.py). flags: letters of P set,
    from 'NVDIZC'. pokes: (bank, addr, byte) memory set before the run."""
    op = code[0]
    mnem, mode = OPCODES[op]
    return dict(id=id, op=op, mnem=mnem, mode=mode, m=m, x=x, e=e, a=a,
                xr=xr, yr=yr, s=s, d=d, db=db, pb=pb, pc=pc,
                flags={k: int(k in flags) for k in 'CZVNDI'},
                code=list(code) + [RTS], blocks=list(blocks),
                pokes=list(pokes), call=op in (0x20, 0x22))
