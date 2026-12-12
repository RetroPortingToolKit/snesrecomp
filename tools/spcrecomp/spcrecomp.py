#!/usr/bin/env python3
"""SPC700 sound-driver recompiler: captured ARAM images -> C.

    python tools/spcrecomp/spcrecomp.py CAPTURE.bin [CAPTURE.bin ...] -o spc_recomp_gen.c

A capture (SNESRECOMP_SPC_CAPTURE=<dir> on a build configured with
-DSNESRECOMP_SPC_RECOMP=ON) holds the 64 KiB ARAM at exit and every address
the interpreter executed an instruction at. Every such address whose opcode is
still the one last executed there becomes one switch case. A case first checks
that the instruction's bytes in ARAM still equal the compiled ones, so the
generated code needs no invalidation: a changed driver, self-modifying code or
an echo write sends the instruction back to the interpreter.

Cycle counts and the cycle of each bus access come from the interpreter's own
tables, parsed out of runner/src/snes/spc.c. See docs/SPC_RECOMP.md and the
differential fuzzer in fuzz/spcfuzz/.
"""
from __future__ import annotations

import argparse
import hashlib
import pathlib
import re
import sys

ROOT = pathlib.Path(__file__).resolve().parents[2]
SPC_C = ROOT / "runner" / "src" / "snes" / "spc.c"

# ----------------------------------------------------------------- tables


def _c_array(src: str, name: str) -> list[int]:
    m = re.search(r"%s\s*(\[[^=]*)=\s*\{(.*?)\};" % re.escape(name), src, re.S)
    if not m:
        raise SystemExit("spcrecomp: cannot find %s in %s" % (name, SPC_C))
    body = re.sub(r"/\*.*?\*/", "", m.group(2), flags=re.S)
    return [int(x, 0) for x in re.findall(r"0x[0-9a-fA-F]+|\d+", body)]


def _load_tables():
    src = SPC_C.read_text()
    cycles = _c_array(src, "cyclesPerOpcode")
    rows_flat = re.search(r"kAccessCycle\[18\]\[8\]\s*=\s*\{(.*?)\};", src, re.S).group(1)
    rows = []
    for r in re.findall(r"\{([^{}]*)\}", rows_flat):
        rows.append([int(x) for x in re.findall(r"\d+", r)])
    access_row = _c_array(src, "kAccessRow")
    assert len(cycles) == 256 and len(access_row) == 256 and len(rows) == 18, "spc.c tables changed shape"
    return cycles, rows, access_row


CYCLES, ACCESS_ROWS, ACCESS_ROW = _load_tables()


def hw_cycle(op: int, idx: int) -> int:
    """spc_hwCycle: the cycle of the idx-th bus access of opcode op."""
    if idx < 8:
        row = ACCESS_ROWS[ACCESS_ROW[op]]
        return row[idx] if idx < len(row) else 0  # out-of-row entries are zero in C
    return idx


# ----------------------------------------------------------------- addresses

class Addr:
    """An access address: `c` is its C expression for execution; `probe` says
    whether it can be a CPU port ($F4-$F7): 'never', a C condition over the
    pre-instruction registers, or 'mem' (depends on memory: probe unknown)."""

    def __init__(self, c, probe="never", const=None):
        self.c, self.probe, self.const = c, probe, const


def a_const(v):
    v &= 0xffff
    return Addr("0x%04x" % v, "always" if 0xf4 <= v <= 0xf7 else "never", v)


def a_dp(b, reg=None, k=0):
    if reg is None:
        b = (b + k) & 0xff
        return Addr("(uint16_t)(0x%02x | (s->p << 8))" % b, "!s->p" if 0xf4 <= b <= 0xf7 else "never")
    e = "(uint8_t)(0x%02x + s->%s%s)" % (b, reg, " + %d" % k if k else "")
    return Addr("(uint16_t)(%s | (s->p << 8))" % e, "!s->p && (uint8_t)(%s - 0xf4) < 4" % e)


def a_ind(reg):
    return Addr("(uint16_t)(s->%s | (s->p << 8))" % reg, "!s->p && (uint8_t)(s->%s - 0xf4) < 4" % reg)


def a_abs(w, reg=None, k=0):
    if reg is None:
        return a_const(w + k)
    e = "(uint16_t)(0x%04x + s->%s%s)" % (w, reg, " + %d" % k if k else "")
    return Addr(e, "(uint16_t)(%s - 0xf4) < 4" % e)


def a_mem(c):
    return Addr(c, "mem")


def a_stack():
    return Addr("(uint16_t)(0x100 | s->sp)", "never")


# ----------------------------------------------------------------- emitter

class Em:
    def __init__(self, pc, data):
        self.pc, self.op = pc, data[0]
        self.data = data          # ARAM bytes from pc on (at least 3)
        self.idx = 1              # access 0 is the opcode fetch
        self.nfetch = 0
        self.lines = []
        self.ntmp = 0
        self.wrote = False        # a write was emitted: later fetches go through spcr_fetch
        self.probe = []           # (Addr.probe, cycle)
        self.newpc = None         # C expression, None = fall through
        self.taken = None         # C condition adding 2 cycles

    # -- bus
    def _cyc(self):
        c = hw_cycle(self.op, self.idx)
        self.idx += 1
        return c

    def f(self):
        """Operand fetch: a constant (or, after a write, the bus value)."""
        self.nfetch += 1
        v = self.data[self.nfetch]
        cyc = self._cyc()
        if self.wrote:
            t = self.tmp()
            self.lines.append("uint8_t %s = spcr_fetch(s, io, 0x%04x, %d);"
                              % (t, (self.pc + self.nfetch) & 0xffff, cyc))
            return t
        return v

    def fw(self):
        lo = self.f()
        hi = self.f()
        assert isinstance(lo, int) and isinstance(hi, int)
        return lo | hi << 8

    def rd(self, a: Addr):
        cyc = self._cyc()
        self.probe.append((a.probe, cyc))
        t = self.tmp()
        self.lines.append("uint8_t %s = spcr_rd(s, &io, %s, %d); (void)%s;" % (t, a.c, cyc, t))
        return t

    def wr(self, a: Addr, val):
        cyc = self._cyc()
        self.probe.append((a.probe, cyc))
        self.lines.append("spcr_wr(s, &io, %s, (uint8_t)(%s), %d);" % (a.c, val, cyc))
        self.wrote = True

    def tmp(self):
        self.ntmp += 1
        return "t%d" % self.ntmp

    def emit(self, line):
        self.lines.append(line)

    # -- stack
    def push(self, val):
        self.wr(a_stack(), val)
        self.emit("s->sp--;")

    def pull(self):
        self.emit("s->sp++;")
        return self.rd(a_stack())

    def push_word(self, w):
        self.push("(%s) >> 8" % w)
        self.push("(%s) & 0xff" % w)

    def read_word(self, alo: Addr, ahi: Addr):
        lo = self.rd(alo)
        hi = self.rd(ahi)
        return "(uint16_t)(%s | (%s << 8))" % (lo, hi)

    def branch(self, rel, cond):
        nxt = self.next_pc()
        if isinstance(rel, int):
            tgt = "0x%04x" % ((nxt + (rel - 256 if rel & 0x80 else rel)) & 0xffff)
        else:
            tgt = "(uint16_t)(0x%04x + (int8_t)%s)" % (nxt, rel)
        self.taken = cond
        self.newpc = "(%s) ? %s : 0x%04x" % (cond, tgt, nxt)

    def next_pc(self):
        return (self.pc + 1 + self.nfetch) & 0xffff

    # -- addressing modes (spc.c spc_adr*)
    def m_dp(self):
        return a_dp(self.f())

    def m_abs(self):
        return a_abs(self.fw())

    def m_dpx(self):
        return a_dp(self.f(), "x")

    def m_dpy(self):
        return a_dp(self.f(), "y")

    def m_abx(self):
        return a_abs(self.fw(), "x")

    def m_aby(self):
        return a_abs(self.fw(), "y")

    def m_idx(self):
        p = self.f()
        w = self.read_word(a_dp(p, "x"), a_dp(p, "x", 1))
        # pointer reads may hit a port: the probe cannot be static
        self.probe.append(("mem", 0))
        return a_mem(w)

    def m_idy(self):
        p = self.f()
        w = self.read_word(a_dp(p), a_dp(p, None, 1))
        self.probe.append(("mem", 0))
        return a_mem("(uint16_t)(%s + s->y)" % w)

    def value(self, mode):
        """Read the operand of an A/X/Y-register operation."""
        if mode == "imm":
            return "0x%02x" % self.f()
        if mode == "ind":
            return self.rd(a_ind("x"))
        return self.rd(getattr(self, "m_" + mode)())


ALU = {"or": "s->a |= %s; spcr_zn(s, s->a);",
       "and": "s->a &= %s; spcr_zn(s, s->a);",
       "eor": "s->a ^= %s; spcr_zn(s, s->a);",
       "cmp": "spcr_cmp(s, s->a, %s);",
       "adc": "s->a = spcr_adc(s, s->a, %s);",
       "sbc": "s->a = spcr_adc(s, s->a, (uint8_t)(%s ^ 0xff));",
       "mov": "s->a = %s; spcr_zn(s, s->a);"}
ALU_ROWS = ["or", "and", "eor", "cmp", "adc", "sbc"]
MODES_A = {4: "dp", 5: "abs", 6: "ind", 7: "idx", 8: "imm"}
MODES_B = {4: "dpx", 5: "abx", 6: "aby", 7: "idy"}
SHIFT = {0x0: "asl", 0x2: "rol", 0x4: "lsr", 0x6: "ror", 0x8: "dec", 0xa: "inc"}
BRANCH = {0x10: "!s->n", 0x30: "s->n", 0x50: "!s->v", 0x70: "s->v",
          0x90: "!s->c", 0xb0: "s->c", 0xd0: "!s->z", 0xf0: "s->z"}


def shift_op(e, kind, a):
    v = e.rd(a)
    t = e.tmp()
    if kind == "asl":
        e.emit("s->c = %s & 0x80; uint8_t %s = (uint8_t)(%s << 1);" % (v, t, v))
    elif kind == "lsr":
        e.emit("s->c = %s & 1; uint8_t %s = (uint8_t)(%s >> 1);" % (v, t, v))
    elif kind == "rol":
        e.emit("uint8_t %s = (uint8_t)((%s << 1) | s->c); s->c = %s & 0x80;" % (t, v, v))
    elif kind == "ror":
        e.emit("uint8_t %s = (uint8_t)((%s >> 1) | (s->c << 7)); s->c = %s & 1;" % (t, v, v))
    elif kind == "inc":
        e.emit("uint8_t %s = (uint8_t)(%s + 1);" % (t, v))
    else:
        e.emit("uint8_t %s = (uint8_t)(%s - 1);" % (t, v))
    e.wr(a, t)
    e.emit("spcr_zn(s, %s);" % t)


def m_op(e, kind, dst, src):
    """orm/andm/eorm/adcm/sbcm/cmpm: dst (read-modify-write) with src."""
    v = e.rd(dst)
    if kind == "cmp":
        e.emit("spcr_cmp(s, %s, %s);" % (v, src))
        return
    t = e.tmp()
    if kind in ("or", "and", "eor"):
        o = {"or": "|", "and": "&", "eor": "^"}[kind]
        e.emit("uint8_t %s = (uint8_t)(%s %s %s);" % (t, v, o, src))
        e.wr(dst, t)
        e.emit("spcr_zn(s, %s);" % t)
    else:
        sv = src if kind == "adc" else "(uint8_t)(%s ^ 0xff)" % src
        e.emit("uint8_t %s = spcr_adc(s, %s, %s);" % (t, v, sv))
        e.wr(dst, t)


def emit_insn(pc, data):
    """Return an Em with the instruction at pc translated, data = its bytes."""
    e = Em(pc, data)
    op = e.op
    hi, lo = op >> 4, op & 0xf
    row = hi >> 1

    if lo == 0x1:                                          # tcall n
        e.push_word("0x%04x" % e.next_pc())
        adr = 0xffde - 2 * hi
        e.newpc = e.read_word(a_const(adr), a_const(adr + 1))
    elif lo == 0x2:                                        # set1 / clr1 dp.b
        a = e.m_dp()
        v = e.rd(a)
        bit = 1 << (op >> 5)
        e.wr(a, ("%s | 0x%02x" if not hi & 1 else "%s & 0x%02x") % (v, bit if not hi & 1 else (~bit) & 0xff))
    elif lo == 0x3:                                        # bbs / bbc dp.b, rel
        v = e.rd(e.m_dp())
        rel = e.f()
        bit = 1 << (op >> 5)
        e.branch(rel, ("(%s & 0x%02x)" if not hi & 1 else "!(%s & 0x%02x)") % (v, bit))
    elif 0x4 <= lo <= 0x9 and hi < 0xc:                   # A-register ALU rows
        kind = ALU_ROWS[row]
        if lo == 0x9 or (lo == 0x8 and hi & 1):
            if hi & 1 and lo == 0x8:                      # dp, #imm
                src = "0x%02x" % e.f()
                dst = a_dp(e.f())
            elif hi & 1:                                  # (x), (y)
                src = e.rd(a_ind("y"))
                dst = a_ind("x")
            else:                                         # dp, dp
                src = e.rd(a_dp(e.f()))
                dst = a_dp(e.f())
            m_op(e, kind, dst, src)
        else:
            mode = (MODES_B if hi & 1 else MODES_A)[lo]
            e.emit(ALU[kind] % e.value(mode))
    elif op in (0xe4, 0xe5, 0xe6, 0xe7, 0xe8, 0xf4, 0xf5, 0xf6, 0xf7):
        mode = (MODES_B if hi & 1 else MODES_A)[lo]
        e.emit(ALU["mov"] % e.value(mode))
    elif op in (0xc4, 0xc5, 0xc6, 0xc7, 0xd4, 0xd5, 0xd6, 0xd7, 0xc9, 0xd8, 0xd9, 0xcb, 0xcc, 0xdb):
        reg = {0xc9: "x", 0xd8: "x", 0xd9: "x", 0xcb: "y", 0xcc: "y", 0xdb: "y"}.get(op, "a")
        if op in (0xc6,):
            a = a_ind("x")
        else:
            mode = {0xc4: "dp", 0xc5: "abs", 0xc7: "idx", 0xd4: "dpx", 0xd5: "abx", 0xd6: "aby",
                    0xd7: "idy", 0xc9: "abs", 0xd8: "dp", 0xd9: "dpy", 0xcb: "dp", 0xcc: "abs",
                    0xdb: "dpx"}[op]
            a = getattr(e, "m_" + mode)()
        e.rd(a)
        e.wr(a, "s->" + reg)
    elif op in (0xcd, 0xe9, 0xf8, 0xf9, 0x8d, 0xeb, 0xec, 0xfb):   # mov x / mov y
        reg = "x" if op in (0xcd, 0xe9, 0xf8, 0xf9) else "y"
        mode = {0xcd: "imm", 0xe9: "abs", 0xf8: "dp", 0xf9: "dpy",
                0x8d: "imm", 0xeb: "dp", 0xec: "abs", 0xfb: "dpx"}[op]
        e.emit("s->%s = %s; spcr_zn(s, s->%s);" % (reg, e.value(mode), reg))
    elif op in (0x1e, 0x3e, 0xc8, 0x5e, 0x7e, 0xad):   # cmp x / cmp y
        reg = "x" if op in (0x1e, 0x3e, 0xc8) else "y"
        mode = {0x1e: "abs", 0x3e: "dp", 0xc8: "imm", 0x5e: "abs", 0x7e: "dp", 0xad: "imm"}[op]
        e.emit("spcr_cmp(s, s->%s, %s);" % (reg, e.value(mode)))
    elif lo in (0xb, 0xc) and hi in SHIFT or (lo == 0xb and hi - 1 in SHIFT):
        kind = SHIFT[hi if hi in SHIFT else hi - 1]
        if hi in SHIFT:
            a = e.m_dp() if lo == 0xb else e.m_abs()
        else:
            a = e.m_dpx()
        shift_op(e, kind, a)
    elif op in BRANCH:
        e.branch(e.f(), BRANCH[op])
    else:
        emit_misc(e, op)
    return e


def emit_misc(e, op):
    E = e.emit
    if op in (0x00,):
        pass
    elif op == 0x0a or op in (0x2a, 0x4a, 0x6a, 0x8a, 0xaa, 0xca, 0xea):   # abs.bit ops
        w = e.fw()
        a, bit = a_abs(w & 0x1fff), w >> 13
        v = e.rd(a)
        if op == 0x0a:
            E("s->c = s->c | ((%s >> %d) & 1);" % (v, bit))
        elif op == 0x2a:
            E("s->c = s->c | (~(%s >> %d) & 1);" % (v, bit))
        elif op == 0x4a:
            E("s->c = s->c & ((%s >> %d) & 1);" % (v, bit))
        elif op == 0x6a:
            E("s->c = s->c & (~(%s >> %d) & 1);" % (v, bit))
        elif op == 0x8a:
            E("s->c = s->c ^ ((%s >> %d) & 1);" % (v, bit))
        elif op == 0xaa:
            E("s->c = (%s >> %d) & 1;" % (v, bit))
        elif op == 0xca:
            e.wr(a, "(%s & 0x%02x) | (s->c << %d)" % (v, (~(1 << bit)) & 0xff, bit))
        else:
            e.wr(a, "%s ^ 0x%02x" % (v, 1 << bit))
    elif op in (0x0d, 0x2d, 0x4d, 0x6d):                  # push p/a/x/y
        e.push({0x0d: "spcr_flags(s)", 0x2d: "s->a", 0x4d: "s->x", 0x6d: "s->y"}[op])
    elif op in (0xae, 0xce, 0xee, 0x8e):                  # pop a/x/y/p
        v = e.pull()
        if op == 0x8e:
            E("spcr_setflags(s, %s);" % v)
        else:
            E("s->%s = %s;" % ({0xae: "a", 0xce: "x", 0xee: "y"}[op], v))
    elif op in (0x0e, 0x4e):                               # tset1 / tclr1 abs
        a = e.m_abs()
        v = e.rd(a)
        E("spcr_zn(s, (uint8_t)(s->a + (%s ^ 0xff) + 1));" % v)
        e.wr(a, ("%s | s->a" if op == 0x0e else "%s & ~s->a") % v)
    elif op == 0x0f:                                       # brk
        e.push_word("0x%04x" % e.next_pc())
        e.push("spcr_flags(s)")
        E("s->i = false; s->b = true;")
        e.newpc = e.read_word(a_const(0xffde), a_const(0xffdf))
    elif op in (0x1a, 0x3a):                               # decw / incw
        d = e.f()
        low, high = a_dp(d), a_dp(d, None, 1)
        v = e.rd(low)
        t = e.tmp()
        E("uint16_t %s = (uint16_t)(%s %s 1);" % (t, v, "-" if op == 0x1a else "+"))
        e.wr(low, "%s & 0xff" % t)
        h = e.rd(high)
        E("%s = (uint16_t)(%s + (%s << 8));" % (t, t, h))
        e.wr(high, "%s >> 8" % t)
        E("s->z = %s == 0; s->n = %s & 0x8000;" % (t, t))
    elif op == 0x1c:
        E("s->c = s->a & 0x80; s->a <<= 1; spcr_zn(s, s->a);")
    elif op == 0x3c:
        E("{ bool nc = s->a & 0x80; s->a = (uint8_t)((s->a << 1) | s->c); s->c = nc; } spcr_zn(s, s->a);")
    elif op == 0x5c:
        E("s->c = s->a & 1; s->a >>= 1; spcr_zn(s, s->a);")
    elif op == 0x7c:
        E("{ bool nc = s->a & 1; s->a = (uint8_t)((s->a >> 1) | (s->c << 7)); s->c = nc; } spcr_zn(s, s->a);")
    elif op in (0x1d, 0x3d, 0xdc, 0xfc, 0x9c, 0xbc):       # dec/inc x y a
        r = {0x1d: "x", 0x3d: "x", 0xdc: "y", 0xfc: "y", 0x9c: "a", 0xbc: "a"}[op]
        E("s->%s%s; spcr_zn(s, s->%s);" % (r, "--" if op in (0x1d, 0xdc, 0x9c) else "++", r))
    elif op == 0x1f:                                       # jmp [!abs+x]
        w = e.fw()
        e.newpc = e.read_word(a_abs(w, "x"), a_abs(w, "x", 1))
    elif op in (0x20, 0x40, 0x60, 0x80, 0xa0, 0xc0, 0xe0, 0xed):
        E({0x20: "s->p = false;", 0x40: "s->p = true;", 0x60: "s->c = false;", 0x80: "s->c = true;",
           0xa0: "s->i = true;", 0xc0: "s->i = false;", 0xe0: "s->v = false; s->h = false;",
           0xed: "s->c = !s->c;"}[op])
    elif op in (0x2e, 0xde):                               # cbne dp / dp+x
        v = e.rd(e.m_dp() if op == 0x2e else e.m_dpx())
        rel = e.f()
        e.branch(rel, "(uint8_t)(s->a + (%s ^ 0xff) + 1) != 0" % v)
    elif op == 0x2f:                                       # bra
        rel = e.f()
        e.newpc = "0x%04x" % ((e.next_pc() + (rel - 256 if rel & 0x80 else rel)) & 0xffff)
    elif op == 0x3f:                                       # call abs
        w = e.fw()
        e.push_word("0x%04x" % e.next_pc())
        e.newpc = "0x%04x" % w
    elif op == 0x4f:                                       # pcall
        d = e.f()
        e.push_word("0x%04x" % e.next_pc())
        e.newpc = "0x%04x" % (0xff00 | d)
    elif op in (0x5a, 0x7a, 0x9a, 0xba):                   # cmpw / addw / subw / movw
        d = e.f()
        w = e.read_word(a_dp(d), a_dp(d, None, 1))
        if op == 0xba:
            E("{ uint16_t val = %s; s->a = val & 0xff; s->y = val >> 8; s->z = val == 0; s->n = val & 0x8000; }" % w)
        elif op == 0x5a:
            E("{ uint16_t value = (uint16_t)(%s ^ 0xffff); uint16_t ya = (uint16_t)(s->a | (s->y << 8));"
              " int result = ya + value + 1; s->c = result > 0xffff; s->z = (result & 0xffff) == 0;"
              " s->n = result & 0x8000; }" % w)
        else:
            sub = op == 0x9a
            E("{ uint16_t value = (uint16_t)(%s%s); uint16_t ya = (uint16_t)(s->a | (s->y << 8));"
              " int result = ya + value%s;"
              " s->v = (ya & 0x8000) == (value & 0x8000) && (value & 0x8000) != (result & 0x8000);"
              " s->h = ((ya & 0xfff) + (value & 0xfff)%s) > 0xfff; s->c = result > 0xffff;"
              " s->z = (result & 0xffff) == 0; s->n = result & 0x8000;"
              " s->a = result & 0xff; s->y = (uint8_t)(result >> 8); }"
              % (w, " ^ 0xffff" if sub else "", " + 1" if sub else "", " + 1" if sub else ""))
    elif op in (0x5d, 0x7d, 0x9d, 0xdd, 0xfd):             # register moves with flags
        dst, src = {0x5d: ("x", "a"), 0x7d: ("a", "x"), 0x9d: ("x", "sp"), 0xdd: ("a", "y"),
                    0xfd: ("y", "a")}[op]
        E("s->%s = s->%s; spcr_zn(s, s->%s);" % (dst, src, dst))
    elif op == 0xbd:
        E("s->sp = s->x;")
    elif op == 0x5f:                                       # jmp abs
        e.newpc = "0x%04x" % e.fw()
    elif op == 0x6e:                                       # dbnz dp, rel
        a = e.m_dp()
        v = e.rd(a)
        t = e.tmp()
        E("uint8_t %s = (uint8_t)(%s - 1);" % (t, v))
        e.wr(a, t)
        rel = e.f()
        e.branch(rel, "%s != 0" % t)
    elif op == 0x6f:                                       # ret
        lo_ = e.pull()
        hi_ = e.pull()
        e.newpc = "(uint16_t)(%s | (%s << 8))" % (lo_, hi_)
    elif op == 0x7f:                                       # reti
        p = e.pull()
        E("spcr_setflags(s, %s);" % p)
        lo_ = e.pull()
        hi_ = e.pull()
        e.newpc = "(uint16_t)(%s | (%s << 8))" % (lo_, hi_)
    elif op == 0x8f:                                       # mov dp, #imm
        src = e.f()
        a = a_dp(e.f())
        e.rd(a)
        e.wr(a, "0x%02x" % src)
    elif op == 0xfa:                                       # mov dp, dp
        src = e.rd(a_dp(e.f()))
        e.wr(a_dp(e.f()), src)
    elif op == 0x9e:                                       # div
        E("{ uint32_t work = (uint32_t)(s->a | (s->y << 8)); const uint32_t divisor = (uint32_t)s->x << 9;"
          " for (int step = 0; step < 9; step++) { work = ((work << 1) | (work >> 16)) & 0x1ffff;"
          " if (work >= divisor) work ^= 1; if (work & 1) work = (work - divisor) & 0x1ffff; }"
          " s->h = (s->x & 0xf) <= (s->y & 0xf); s->v = (work >> 8) & 1; s->a = work & 0xff;"
          " s->y = (work >> 9) & 0xff; spcr_zn(s, s->a); }")
    elif op == 0x9f:
        E("s->a = (uint8_t)((s->a >> 4) | (s->a << 4)); spcr_zn(s, s->a);")
    elif op == 0xcf:
        E("{ uint16_t r = (uint16_t)(s->a * s->y); s->a = r & 0xff; s->y = r >> 8; spcr_zn(s, s->y); }")
    elif op == 0xbe:
        E("if (s->a > 0x99 || !s->c) { s->a -= 0x60; s->c = false; }"
          " if ((s->a & 0xf) > 9 || !s->h) s->a -= 6; spcr_zn(s, s->a);")
    elif op == 0xdf:
        E("if (s->a > 0x99 || s->c) { s->a += 0x60; s->c = true; }"
          " if ((s->a & 0xf) > 9 || s->h) s->a += 6; spcr_zn(s, s->a);")
    elif op in (0xaf, 0xbf):                               # mov (x)+,a / mov a,(x)+
        a = a_ind("x")
        t = e.tmp()
        E("const uint16_t %s = %s; s->x++;" % (t, a.c))
        a2 = Addr(t, a.probe)
        if op == 0xaf:
            e.wr(a2, "s->a")
        else:
            E("s->a = %s; spcr_zn(s, s->a);" % e.rd(a2))
    elif op == 0xda:                                       # movw dp, ya
        d = e.f()
        low, high = a_dp(d), a_dp(d, None, 1)
        e.rd(low)
        e.wr(low, "s->a")
        e.wr(high, "s->y")
    elif op == 0xfe:                                       # dbnz y, rel
        E("s->y--;")
        e.branch(e.f(), "s->y != 0")
    elif op in (0xef, 0xff):                               # sleep / stop
        E("s->stopped = true;")
    else:
        raise ValueError("opcode %02x not translated" % op)


# ----------------------------------------------------------------- cases

def compilable(pc, n):
    """Instructions whose bytes lie on an I/O register or the IPL ROM window
    run in the interpreter."""
    return all(not (0x00f0 <= ((pc + i) & 0xffff) <= 0x00ff) and (pc + i) < 0xffc0 for i in range(n))


def insn_length(op):
    return emit_insn(0x200, bytes([op, 0, 0])).nfetch + 1


def _match(n, data):
    mask = (1 << (8 * n)) - 1
    val = int.from_bytes(bytes(data[:n]), "little")
    return "(spcr_bytes(s, 0x%04x) & 0x%xu) == 0x%xu" % (0, mask, val), mask, val


def run_body(pc, data):
    """C statements executing the instruction (after the byte check)."""
    e = emit_insn(pc, data)
    n = e.nfetch + 1
    base = CYCLES[e.op]
    last = hw_cycle(e.op, e.idx - 1)
    out = ["bool io = false; (void)io;",
           "s->opPc = 0x%04x; s->op = 0x%02x;" % (pc, e.op)]
    out += e.lines
    newpc = e.newpc if e.newpc else "0x%04x" % e.next_pc()
    out.append("s->pc = %s;" % newpc)
    out.append("s->busIdx = %d; s->accessCycle = %d;" % (e.idx, last))
    if e.taken:
        out.append("s->cyclesUsed = (uint8_t)((%s) ? %d : %d);" % (e.taken, base + 2, base))
    else:
        out.append("s->cyclesUsed = %d;" % base)
    out.append("return s->cyclesUsed;")
    return n, out


def probe_body(pc, data):
    """C statements answering spc_probePortCycle, or None if it needs memory."""
    e = emit_insn(pc, data)
    base = CYCLES[e.op]
    terms = sorted(e.probe, key=lambda t: t[1])
    if any(p == "mem" for p, _ in terms):
        return None
    out = ["int last = -1;"]
    for p, cyc in terms:
        if p == "never":
            continue
        assert cyc < base, "port access at cycle %d of opcode %02x (%d cycles)" % (cyc, e.op, base)
        out.append("last = %d;" % cyc if p == "always" else "if (%s) last = %d;" % (p, cyc))
    out.append("return last;")
    return out


def case_check(pc, data, n):
    mask = (1 << (8 * n)) - 1
    val = int.from_bytes(bytes(data[:n]), "little")
    return "(spcr_bytes(s, 0x%04x) & 0x%xu) == 0x%xu" % (pc, mask, val)


def write_c(out, variants, images, prologue=""):
    """variants: {pc: [bytes, ...]}; images: [(name, cases)]."""
    pcs = sorted(variants)
    ncase = sum(len(v) for v in variants.values())
    w = []
    w.append("/* Generated by tools/spcrecomp/spcrecomp.py. Do not edit. */")
    for name, cnt in images:
        w.append("/* image %s: %d instructions */" % (name, cnt))
    w.append("#include \"spc_recomp.h\"")
    w.append(prologue)
    w.append("const char *const spcr_gen_images[] = {")
    for name, cnt in images:
        w.append("  \"%s (%d instructions)\"," % (name, cnt))
    w.append("  0 };")
    w.append("const unsigned spcr_gen_image_count = %d;" % len(images))
    w.append("const unsigned spcr_gen_case_count = %d;" % ncase)
    w.append("")
    w.append("int spcr_gen_run(Spc *s) {")
    w.append("  switch (s->pc) {")
    for pc in pcs:
        w.append("  case 0x%04x:" % pc)
        for data in variants[pc]:
            n, body = run_body(pc, data)
            w.append("    if (%s) {" % case_check(pc, data, n))
            w += ["      " + l for l in body]
            w.append("    }")
        w.append("    break;")
    w.append("  default: break;")
    w.append("  }")
    w.append("  return 0;")
    w.append("}")
    w.append("")
    w.append("int spcr_gen_probe(const Spc *s) {")
    w.append("  switch (s->pc) {")
    for pc in pcs:
        bodies = []
        for data in variants[pc]:
            pb = probe_body(pc, data)
            if pb is not None:
                bodies.append((data, pb))
        if not bodies:
            continue
        w.append("  case 0x%04x:" % pc)
        for data, pb in bodies:
            n = insn_length(data[0])
            w.append("    if (%s) {" % case_check(pc, data, n))
            w += ["      " + l for l in pb]
            w.append("    }")
        w.append("    break;")
    w.append("  default: break;")
    w.append("  }")
    w.append("  return SPCR_PROBE_UNKNOWN;")
    w.append("}")
    pathlib.Path(out).write_text("\n".join(w) + "\n")
    return ncase


# ----------------------------------------------------------------- captures

def read_capture(path):
    b = pathlib.Path(path).read_bytes()
    if b[:8] != b"SPCCAP1\n" or len(b) != 8 + 3 * 0x10000:
        raise SystemExit("spcrecomp: %s is not an SPC capture" % path)
    aram = b[8:8 + 0x10000]
    execd = b[8 + 0x10000:8 + 0x20000]
    ops = b[8 + 0x20000:]
    return aram, execd, ops


def capture_instructions(aram, execd, ops):
    """[(pc, bytes)] of the executed instruction starts still in ARAM."""
    out, stale, skipped = [], 0, 0
    padded = aram + b"\0\0\0\0"
    for pc in range(0x10000):
        if not execd[pc]:
            continue
        if aram[pc] != ops[pc]:
            stale += 1
            continue
        n = insn_length(aram[pc])
        if not compilable(pc, n):
            skipped += 1
            continue
        out.append((pc, bytes(padded[pc:pc + n]) + b"\0" * (3 - n)))
    return out, stale, skipped


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("captures", nargs="+")
    ap.add_argument("-o", "--out", required=True)
    a = ap.parse_args(argv)
    variants, images = {}, []
    for c in a.captures:
        aram, execd, ops = read_capture(c)
        insns, stale, skipped = capture_instructions(aram, execd, ops)
        h = hashlib.sha256()
        for pc, data in insns:
            h.update(pc.to_bytes(2, "little") + data[:insn_length(data[0])])
        name = "%s sha256:%s" % (pathlib.Path(c).name, h.hexdigest()[:16])
        images.append((name, len(insns)))
        for pc, data in insns:
            lst = variants.setdefault(pc, [])
            if data not in lst:
                lst.append(data)
        print("spcrecomp: %s: %d instructions (%d stale, %d on I/O or IPL ROM bytes)"
              % (name, len(insns), stale, skipped))
    n = write_c(a.out, variants, images)
    print("spcrecomp: wrote %s: %d cases at %d addresses" % (a.out, n, len(variants)))


if __name__ == "__main__":
    main()
