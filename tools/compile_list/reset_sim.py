"""A small 65816 executor for the first moments of a ROM, to learn what its start-up code leaves in work RAM.

Used by static_seed.py: games commonly copy a table of JML/JMP trampolines from ROM into work RAM at reset and
point the interrupt vectors at it, so a descent from the vectors alone never sees the handlers. This runs the reset
code concretely (ROM reads from the image, work RAM tracked byte by byte, hardware registers unknown) until it needs a
value it does not have (a hardware read, an unsupported opcode, a wait for an interrupt) or runs out of steps.
Whatever it wrote to work RAM up to then is returned. It is a heuristic: a wrong guess only adds a compile entry that
the dispatcher never enters unless the CPU arrives with the matching widths.
"""


class Stop(Exception):
    pass


class Sim:
    def __init__(self, rom_map):
        self.map = rom_map
        self.ram = bytearray(0x20000)
        self.known = bytearray(0x20000)       # 1 where the byte was written by the code we ran
        self.a = self.x = self.y = 0
        self.s, self.d, self.db, self.pb, self.pc = 0x01FF, 0, 0, 0, 0
        self.n = self.v = self.z = self.c = 0
        self.m = self.xf = self.e = 1
        self.steps = 0

    # --- memory -------------------------------------------------------------------------------------------------
    def _ram_index(self, addr24):
        bank, addr = addr24 >> 16, addr24 & 0xFFFF
        if bank in (0x7E, 0x7F):
            return (bank - 0x7E) << 16 | addr
        if (bank & 0x7F) < 0x40 and addr < 0x2000:
            return addr
        return None

    def rd(self, addr24):
        addr24 &= 0xFFFFFF
        i = self._ram_index(addr24)
        if i is not None:
            if not self.known[i]:
                if self.ram[i] == 0 and self.cleared:
                    return 0
                raise Stop('unknown RAM')
            return self.ram[i]
        b = self.map.byte(addr24)
        if b is None:
            raise Stop('unmapped read')
        return b

    cleared = False

    def wr(self, addr24, v):
        addr24 &= 0xFFFFFF
        i = self._ram_index(addr24)
        if i is not None:
            self.ram[i] = v & 0xFF
            self.known[i] = 1

    def rd16(self, a):
        return self.rd(a) | self.rd(a + 1) << 8

    def fetch(self, n):
        v = 0
        for i in range(n):
            v |= self.rd(self.pb << 16 | (self.pc + i) & 0xFFFF) << (8 * i)
        self.pc = (self.pc + n) & 0xFFFF
        return v

    # --- state helpers ------------------------------------------------------------------------------------------
    def mw(self):
        return 1 if self.m else 2

    def xw(self):
        return 1 if self.xf else 2

    def setnz(self, v, w):
        self.z = int(v & (0xFF if w == 1 else 0xFFFF) == 0)
        self.n = (v >> (7 if w == 1 else 15)) & 1

    def push(self, v, n):
        for i in range(n - 1, -1, -1):
            self.wr(self.s, v >> (8 * i))
            self.s = (self.s - 1) & 0xFFFF
            if self.e:
                self.s = 0x0100 | self.s & 0xFF

    def pull(self, n):
        v = 0
        for i in range(n):
            self.s = (self.s + 1) & 0xFFFF
            if self.e:
                self.s = 0x0100 | self.s & 0xFF
            v |= self.rd(self.s) << (8 * i)
        return v

    def flags(self):
        return (self.n << 7 | self.v << 6 | self.m << 5 | self.xf << 4 | self.z << 1 | self.c)

    def setflags(self, p):
        self.n, self.v, self.z, self.c = p >> 7 & 1, p >> 6 & 1, p >> 1 & 1, p & 1
        if not self.e:
            self.m, self.xf = p >> 5 & 1, p >> 4 & 1
            if self.xf:
                self.x &= 0xFF; self.y &= 0xFF

    # --- addressing ---------------------------------------------------------------------------------------------
    def ea(self, mode):
        """Effective 24-bit address of a memory operand (fetches the operand)."""
        d = self.d
        if mode == 'dp':
            return (d + self.fetch(1)) & 0xFFFF
        if mode == 'dpx':
            return (d + self.fetch(1) + self.x) & 0xFFFF
        if mode == 'dpy':
            return (d + self.fetch(1) + self.y) & 0xFFFF
        if mode == 'abs':
            return self.db << 16 | self.fetch(2)
        if mode == 'absx':
            return (self.db << 16 | self.fetch(2)) + self.x
        if mode == 'absy':
            return (self.db << 16 | self.fetch(2)) + self.y
        if mode == 'long':
            return self.fetch(3)
        if mode == 'longx':
            return self.fetch(3) + self.x
        if mode == 'ind':      # (dp)
            return self.db << 16 | self.rd16((d + self.fetch(1)) & 0xFFFF)
        if mode == 'indy':     # (dp),Y
            return (self.db << 16 | self.rd16((d + self.fetch(1)) & 0xFFFF)) + self.y
        if mode == 'indx':     # (dp,X)
            return self.db << 16 | self.rd16((d + self.fetch(1) + self.x) & 0xFFFF)
        if mode == 'lind':     # [dp]
            p = (d + self.fetch(1)) & 0xFFFF
            return self.rd16(p) | self.rd(p + 2) << 16
        if mode == 'lindy':    # [dp],Y
            p = (d + self.fetch(1)) & 0xFFFF
            return (self.rd16(p) | self.rd(p + 2) << 16) + self.y
        if mode == 'sr':
            return (self.s + self.fetch(1)) & 0xFFFF
        if mode == 'sry':
            return ((self.db << 16 | self.rd16((self.s + self.fetch(1)) & 0xFFFF)) + self.y)
        raise Stop('mode')

    def load(self, mode, w):
        if mode == 'imm':
            return self.fetch(w)
        a = self.ea(mode)
        return self.rd(a) | (self.rd(a + 1) << 8 if w == 2 else 0)

    def store(self, mode, v, w):
        a = self.ea(mode)
        self.wr(a, v)
        if w == 2:
            self.wr(a + 1, v >> 8)

    # --- execution ----------------------------------------------------------------------------------------------
    G1 = {0x00: 'indx', 0x01: 'dp', 0x02: 'imm', 0x03: 'abs', 0x04: 'indy', 0x05: 'dpx', 0x06: 'absy', 0x07: 'absx'}
    G3 = {0x00: 'sr', 0x01: 'lind', 0x03: 'long', 0x04: 'sry', 0x05: 'lindy', 0x07: 'longx'}

    def alu(self, kind, v, w):
        a, mask = self.a & (0xFF if w == 1 else 0xFFFF), 0xFF if w == 1 else 0xFFFF
        if kind == 0:      # ORA
            r = a | v
        elif kind == 1:    # AND
            r = a & v
        elif kind == 2:    # EOR
            r = a ^ v
        elif kind == 3:    # ADC (binary)
            t = a + v + self.c
            self.c = int(t > mask)
            self.v = int(~(a ^ v) & (a ^ t) & (0x80 if w == 1 else 0x8000) != 0)
            r = t
        elif kind == 7:    # SBC
            t = a + (~v & mask) + self.c
            self.c = int(t > mask)
            self.v = int((a ^ v) & (a ^ t) & (0x80 if w == 1 else 0x8000) != 0)
            r = t
        else:
            raise Stop('alu')
        r &= mask
        self.setnz(r, w)
        self.a = (self.a & ~mask & 0xFFFF) | r

    def cmp(self, reg, v, w):
        mask = 0xFF if w == 1 else 0xFFFF
        t = (reg & mask) - v
        self.c = int(t >= 0)
        self.setnz(t & mask, w)

    def step(self):
        self.steps += 1
        op = self.fetch(1)
        mw, xw = self.mw(), self.xw()
        lo = op & 0x1F
        g = (op >> 2) & 7
        if op & 3 == 1 or op & 3 == 3 and g not in (2, 6) or op in (0x12, 0x32, 0x52, 0x72, 0x92, 0xB2, 0xD2, 0xF2):
            kind = op >> 5
            mode = 'ind' if op & 3 == 2 else (self.G1 if op & 3 == 1 else self.G3)[g]
            if kind == 4:                  # STA
                if mode == 'imm':
                    raise Stop('sta imm')
                self.store(mode, self.a, mw)
            elif kind == 5:                # LDA
                v = self.load(mode, mw)
                self.a = (self.a & 0xFF00 | v) if mw == 1 else v
                self.setnz(v, mw)
            elif kind == 6:                # CMP
                self.cmp(self.a, self.load(mode, mw), mw)
            else:
                self.alu(kind, self.load(mode, mw), mw)
            return
        # loads/stores/compares of X, Y; STZ
        t = {0xA2: ('imm', 'x', 1), 0xA6: ('dp', 'x', 1), 0xAE: ('abs', 'x', 1), 0xB6: ('dpy', 'x', 1), 0xBE: ('absy', 'x', 1),
             0xA0: ('imm', 'y', 1), 0xA4: ('dp', 'y', 1), 0xAC: ('abs', 'y', 1), 0xB4: ('dpx', 'y', 1), 0xBC: ('absx', 'y', 1)}.get(op)
        if t:
            v = self.load(t[0], xw)
            setattr(self, t[1], v)
            self.setnz(v, xw)
            return
        t = {0x86: ('dp', 'x'), 0x8E: ('abs', 'x'), 0x96: ('dpy', 'x'), 0x84: ('dp', 'y'), 0x8C: ('abs', 'y'), 0x94: ('dpx', 'y')}.get(op)
        if t:
            self.store(t[0], getattr(self, t[1]), xw)
            return
        t = {0x64: 'dp', 0x74: 'dpx', 0x9C: 'abs', 0x9E: 'absx'}.get(op)
        if t:
            self.store(t, 0, mw)
            return
        t = {0xE0: ('imm', 'x'), 0xE4: ('dp', 'x'), 0xEC: ('abs', 'x'), 0xC0: ('imm', 'y'), 0xC4: ('dp', 'y'), 0xCC: ('abs', 'y')}.get(op)
        if t:
            self.cmp(getattr(self, t[1]), self.load(t[0], xw), xw)
            return
        if op in (0x10, 0x30, 0x50, 0x70, 0x90, 0xB0, 0xD0, 0xF0, 0x80):
            off = self.fetch(1)
            off -= 256 if off & 0x80 else 0
            cond = {0x10: not self.n, 0x30: self.n, 0x50: not self.v, 0x70: self.v, 0x90: not self.c, 0xB0: self.c,
                    0xD0: not self.z, 0xF0: self.z, 0x80: True}[op]
            if cond:
                self.pc = (self.pc + off) & 0xFFFF
            return
        if op == 0x82:
            off = self.fetch(2)
            self.pc = (self.pc + off - (0x10000 if off & 0x8000 else 0)) & 0xFFFF
            return
        simple = {
            0x18: lambda: setattr(self, 'c', 0), 0x38: lambda: setattr(self, 'c', 1), 0x78: lambda: None, 0x58: lambda: None,
            0xD8: lambda: None, 0xF8: lambda: (_ for _ in ()).throw(Stop('decimal')), 0xB8: lambda: setattr(self, 'v', 0),
            0xEA: lambda: None,
        }
        if op in simple:
            simple[op]()
            return
        if op == 0xFB:        # XCE
            c, self.c = self.c, self.e
            self.e = c
            if self.e:
                self.m = self.xf = 1; self.x &= 0xFF; self.y &= 0xFF; self.s = 0x0100 | self.s & 0xFF
            return
        if op in (0xC2, 0xE2):
            v = self.fetch(1)
            p = self.flags()
            p = p & ~v if op == 0xC2 else p | v
            if self.e:
                p |= 0x30
            self.setflags(p)
            return
        if op in (0xE8, 0xC8, 0xCA, 0x88):
            r = {0xE8: 'x', 0xC8: 'y', 0xCA: 'x', 0x88: 'y'}[op]
            v = (getattr(self, r) + (1 if op in (0xE8, 0xC8) else -1)) & (0xFF if xw == 1 else 0xFFFF)
            setattr(self, r, v); self.setnz(v, xw)
            return
        if op in (0x1A, 0x3A):
            v = (self.a + (1 if op == 0x1A else -1)) & (0xFF if mw == 1 else 0xFFFF)
            self.a = (self.a & 0xFF00 | v) if mw == 1 else v; self.setnz(v, mw)
            return
        if op in (0xE6, 0xC6, 0xEE, 0xCE, 0xF6, 0xD6, 0xFE, 0xDE):
            mode = {0xE6: 'dp', 0xC6: 'dp', 0xEE: 'abs', 0xCE: 'abs', 0xF6: 'dpx', 0xD6: 'dpx', 0xFE: 'absx', 0xDE: 'absx'}[op]
            a = self.ea(mode)
            v = (self.rd(a) | (self.rd(a + 1) << 8 if mw == 2 else 0)) + (1 if op in (0xE6, 0xEE, 0xF6, 0xFE) else -1)
            v &= 0xFF if mw == 1 else 0xFFFF
            self.wr(a, v)
            if mw == 2:
                self.wr(a + 1, v >> 8)
            self.setnz(v, mw)
            return
        if op in (0x0A, 0x4A, 0x2A, 0x6A):
            mask, top = (0xFF, 0x80) if mw == 1 else (0xFFFF, 0x8000)
            a = self.a & mask
            if op == 0x0A:
                self.c, a = int(a & top != 0), a << 1 & mask
            elif op == 0x4A:
                self.c, a = a & 1, a >> 1
            elif op == 0x2A:
                self.c, a = int(a & top != 0), (a << 1 | self.c) & mask
            else:
                self.c, a = a & 1, a >> 1 | (top if self.c else 0)
            self.a = (self.a & ~mask & 0xFFFF) | a; self.setnz(a, mw)
            return
        if op in (0xAA, 0xA8, 0x9B, 0xBB, 0xBA):                     # TAX TAY TXY TYX TSX
            src = {0xAA: self.a, 0xA8: self.a, 0x9B: self.x, 0xBB: self.y, 0xBA: self.s}[op]
            v = src & (0xFF if xw == 1 else 0xFFFF)
            setattr(self, 'y' if op in (0xA8, 0xBB) else 'x', v); self.setnz(v, xw)
            return
        if op in (0x8A, 0x98):                                       # TXA TYA
            v = (self.x if op == 0x8A else self.y) & (0xFF if mw == 1 else 0xFFFF)
            self.a = (self.a & 0xFF00 | v) if mw == 1 else v; self.setnz(v, mw)
            return
        if op == 0x9A:
            self.s = (0x0100 | self.x & 0xFF) if self.e else self.x; return
        if op == 0x1B:
            self.s = (0x0100 | self.a & 0xFF) if self.e else self.a; return
        if op == 0x3B:
            self.a = self.s; self.setnz(self.a, 2); return
        if op == 0x5B:
            self.d = self.a; self.setnz(self.d, 2); return
        if op == 0x7B:
            self.a = self.d; self.setnz(self.a, 2); return
        if op == 0xEB:
            self.a = (self.a << 8 | self.a >> 8) & 0xFFFF
            self.setnz(self.a & 0xFF, 1)
            return
        if op == 0x48: self.push(self.a, mw); return
        if op == 0x68:
            v = self.pull(mw); self.a = (self.a & 0xFF00 | v) if mw == 1 else v; self.setnz(v, mw); return
        if op == 0xDA: self.push(self.x, xw); return
        if op == 0x5A: self.push(self.y, xw); return
        if op in (0xFA, 0x7A):
            v = self.pull(xw); setattr(self, 'x' if op == 0xFA else 'y', v); self.setnz(v, xw); return
        if op == 0x08: self.push(self.flags() | (0x30 if self.e else 0), 1); return
        if op == 0x28: self.setflags(self.pull(1)); return
        if op == 0x8B: self.push(self.db, 1); return
        if op == 0xAB: self.db = self.pull(1); self.setnz(self.db, 1); return
        if op == 0x4B: self.push(self.pb, 1); return
        if op == 0x0B: self.push(self.d, 2); return
        if op == 0x2B: self.d = self.pull(2); self.setnz(self.d, 2); return
        if op == 0x4C: self.pc = self.fetch(2); return
        if op == 0x5C:
            t = self.fetch(3); self.pb, self.pc = t >> 16, t & 0xFFFF; return
        if op == 0x20:
            t = self.fetch(2); self.push((self.pc - 1) & 0xFFFF, 2); self.pc = t; return
        if op == 0x22:
            t = self.fetch(3); self.push(self.pb, 1); self.push((self.pc - 1) & 0xFFFF, 2); self.pb, self.pc = t >> 16, t & 0xFFFF; return
        if op == 0x60:
            self.pc = (self.pull(2) + 1) & 0xFFFF; return
        if op == 0x6B:
            self.pc = (self.pull(2) + 1) & 0xFFFF; self.pb = self.pull(1); return
        if op in (0x54, 0x44):   # MVN / MVP
            dst, src = self.fetch(1), self.fetch(1)
            self.db = dst
            step = 1 if op == 0x54 else -1
            while True:
                self.wr(dst << 16 | self.y, self.rd(src << 16 | self.x))
                self.x = (self.x + step) & (0xFF if xw == 1 else 0xFFFF)
                self.y = (self.y + step) & (0xFF if xw == 1 else 0xFFFF)
                self.a = (self.a - 1) & 0xFFFF
                self.steps += 1
                if self.a == 0xFFFF:
                    return
                if self.steps > self.budget:
                    raise Stop('budget')
        raise Stop(f'opcode {op:02X}')

    def run(self, reset_pc, budget=3_000_000):
        self.budget = budget
        self.pc, self.pb = reset_pc & 0xFFFF, 0
        try:
            while self.steps < budget:
                self.step()
        except (Stop, IndexError):
            pass
        return {0x7E0000 + i: self.ram[i] for i in range(0x20000) if self.known[i]}
