"""Seed a project's compile list from the ROM alone, without a run.

    python3 -I static_seed.py PROJECT_DIR ROM [--dry-run] [--no-reset-sim] [--entries FILE]
                              [--dispatch-ptr ADDR] [--dispatch-ptr-long ADDR]
    python3 -I static_seed.py --write-entries ROM OUT [--dispatch-ptr ADDR] [--dispatch-ptr-long ADDR]

Recursive descent over the ROM image (LoROM, HiROM, ExHiROM, S-DD1 or SA-1; rommap.py) from the CPU vectors: decodes
instructions while tracking the M/X widths (REP/SEP, PHP/PLP), follows branches, jumps and calls, and reads
JMP/JSR (abs,X) tables. Every call target (and table target) becomes a [[func]] stat_XXXXXX with emit = true and the
entry widths seen at the call, in PROJECT_DIR/recomp/symbols.toml; addresses already listed are left alone.

The reset code is first run by reset_sim.py as far as it goes without hardware input; a vector that points into work
RAM (a JML trampoline copied from ROM) is followed through the RAM the start-up code left, and what that code calls
becomes a seed. --no-reset-sim skips that.

Optional inputs for a ROM whose code is reached through a dispatcher the descent cannot see through (code reached by
a jump table that sits after the call, or a game that is patched so that its original entry points are no longer
called from the code):
  --dispatch-ptr ADDR       address (hex, bank:offset or 24-bit) of a helper that is called with JSL and jumps to
                            one of the 2-byte pointers stored inline after the JSL (in the caller's bank).
  --dispatch-ptr-long ADDR  the same for a helper whose inline table holds 3-byte pointers.
  --entries FILE            extra descent starts, one per line: "ADDR MxXx" (hex address, then the entry widths as
                            M0X0 / M0X1 / M1X0 / M1X1); blank lines and lines starting with # are skipped. Use it
                            for the entry points of the unpatched base ROM when the ROM being built is a patched one:
                            --write-entries makes such a file from a ROM (addresses and widths only, no ROM contents).

A wrong guess is not a correctness risk: a compiled variant only runs when the CPU arrives with the widths it was
compiled for (the variant dispatcher sends anything else to the interpreter), a "function" that is really data is
never entered, and stack_idioms.py still screens what is generated. What static descent cannot see (pointers in RAM,
dispatchers it was not told about) simply stays interpreted.
"""
import argparse, os, re, sys

sys.path.append(os.path.dirname(os.path.abspath(__file__)))  # after the stdlib; -I leaves the script directory off sys.path
from opcodes import OPERAND_LEN as _L, width  # noqa: E402  opcode operand lengths
from rommap import RomMap  # noqa: E402  cartridge address mapping
import reset_sim  # noqa: E402  start-up code executor

BRANCH = {0x10, 0x30, 0x50, 0x70, 0x90, 0xB0, 0xD0, 0xF0}
STOP = {0x00, 0x02, 0x42, 0xDB, 0xCB}          # BRK, COP, WDM, STP, WAI: data or not worth following
RETURN = {0x40, 0x60, 0x6B}                    # RTI, RTS, RTL
MAX_TABLE = 256


class Descent:
    def __init__(self, rom, dispatch_ptr=None, dispatch_ptr_long=None):
        self.rom = rom
        self.dispatch_ptr, self.dispatch_ptr_long = dispatch_ptr, dispatch_ptr_long
        self.map = RomMap(rom)
        self.seen = set()                     # (canonical pc, m, x) decoded
        self.entries = {}                     # canonical pc -> {(m, x)}
        self.reached = {}      # canonical pc -> the address written to symbols.toml
        self.work = []
        self.tables = 0
        self.shadow = {}                      # work RAM address -> byte left by the reset code (reset_sim)

    def ram_key(self, pc):
        """Work RAM address ($7E0000 + n; $7F0000 + n) pc names, else None."""
        bank, addr = (pc >> 16) & 0xFF, pc & 0xFFFF
        if bank in (0x7E, 0x7F):
            return pc & 0xFFFFFF
        if (bank & 0x7F) < 0x40 and addr < 0x2000:
            return 0x7E0000 | addr
        return None

    def ram_code(self, pc):
        """pc is work RAM whose byte the reset code wrote: code the game built at start-up. It is decoded for what it
        calls, never compiled itself."""
        key = self.ram_key(pc)
        return key is not None and key in self.shadow

    def byte(self, pc):
        b = self.map.byte(pc)
        if b is None and self.shadow:
            key = self.ram_key(pc)
            b = self.shadow.get(key) if key is not None else None
        return b

    def canon(self, pc):
        return self.map.canon(pc)

    def is_code_addr(self, pc):
        return self.map.offset(pc) is not None and not self.map.is_ram(pc) or self.ram_code(pc)

    def word(self, pc, n):
        v = 0
        for i in range(n):
            b = self.byte((pc & 0xFF0000) | ((pc + i) & 0xFFFF))
            if b is None:
                return None
            v |= b << (8 * i)
        return v

    def plausible(self, pc):
        """A table entry or call target worth following: ROM code space and not an obvious non-instruction."""
        if not self.is_code_addr(pc):
            return False
        b = self.byte(pc)
        return b is not None and b not in STOP and b != 0xFF

    def entry(self, pc, m, x):
        # the whole first instruction must be ROM: a target on the last byte of the image (JML $FFFFFF, a
        # never-taken trap) would make the generator read past the end
        if self.ram_code(pc):
            self.push(pc, m, x, ())
            return
        if not self.plausible(pc) or self.word((pc & 0xFF0000) | ((pc + 1) & 0xFFFF),
                                               width(_L[self.byte(pc)], m, x)) is None:
            return
        key = self.canon(pc)
        self.entries.setdefault(key, set()).add((m, x))
        self.reached.setdefault(key, self.map.seed_address(pc))
        self.push(pc, m, x, ())

    def push(self, pc, m, x, php):
        if self.is_code_addr(pc) and (self.canon(pc), m, x) not in self.seen:
            self.work.append((pc, m, x, php))

    def table(self, start, size, bank, m, x):
        """Read inline/indexed pointers until one is not plausible code."""
        self.tables += 1
        for i in range(MAX_TABLE):
            p = (start & 0xFF0000) | ((start + i * size) & 0xFFFF)
            v = self.word(p, size)
            if v is None:
                return
            target = v if size == 3 else (bank << 16) | v
            if size == 2 and v < 0x8000 or not self.plausible(target):
                return
            self.entry(target, m, x)

    def run(self, budget=2_000_000):
        steps = 0
        while self.work and steps < budget:
            pc, m, x, php = self.work.pop()
            while steps < budget:
                key = (self.canon(pc), m, x)
                if key in self.seen or not self.is_code_addr(pc):
                    break
                self.seen.add(key)
                steps += 1
                op = self.byte(pc)
                if op is None or op in STOP:
                    break
                n = width(_L[op], m, x)
                arg = self.word((pc & 0xFF0000) | ((pc + 1) & 0xFFFF), n) if n else 0
                if arg is None:
                    break
                bank = pc >> 16
                nxt = (pc & 0xFF0000) | ((pc + 1 + n) & 0xFFFF)
                if op == 0xC2:      # REP
                    m, x = (0 if arg & 0x20 else m), (0 if arg & 0x10 else x)
                elif op == 0xE2:    # SEP
                    m, x = (1 if arg & 0x20 else m), (1 if arg & 0x10 else x)
                elif op == 0x08:    # PHP
                    php = php + ((m, x),)
                elif op == 0x28:    # PLP: restore what the matching PHP saved; unknown otherwise
                    if not php:
                        break
                    (m, x), php = php[-1], php[:-1]
                if op in RETURN:
                    break
                if op in BRANCH:
                    self.push((pc & 0xFF0000) | ((nxt + ((arg ^ 0x80) - 0x80)) & 0xFFFF), m, x, php)
                elif op == 0x80:    # BRA
                    pc = (pc & 0xFF0000) | ((nxt + ((arg ^ 0x80) - 0x80)) & 0xFFFF); continue
                elif op == 0x82:    # BRL
                    pc = (pc & 0xFF0000) | ((nxt + ((arg ^ 0x8000) - 0x8000)) & 0xFFFF); continue
                elif op == 0x4C:    # JMP abs
                    pc = (bank << 16) | arg; continue
                elif op == 0x5C:    # JML long: a tail call, possibly into another bank (hijacks)
                    self.entry(arg, m, x); break
                elif op in (0x7C, 0xFC):   # JMP/JSR (abs,X): table of 2-byte pointers in this bank
                    self.table((bank << 16) | arg, 2, bank, m, x)
                    if op == 0x7C:
                        break
                elif op in (0x6C, 0xDC):   # JMP (abs) / JML [abs]: through RAM, not followable
                    break
                elif op == 0x20:    # JSR abs
                    self.entry((bank << 16) | arg, m, x)
                elif op == 0x22:    # JSL long
                    if self.dispatch_ptr is not None and self.map.identity(arg) == self.map.identity(self.dispatch_ptr):
                        self.table(nxt, 2, bank, 1, 1); break
                    if self.dispatch_ptr_long is not None and \
                            self.map.identity(arg) == self.map.identity(self.dispatch_ptr_long):
                        self.table(nxt, 3, 0, 1, 1); break
                    self.entry(arg, m, x)
                pc = nxt
        return steps


def vectors(rom, descent):
    """Native NMI/IRQ, emulation RESET (header at $00:FFE0-$FFFF in LoROM)."""
    w = lambda a: descent.word(a, 2)
    descent.entry(w(0x00FFFC), 1, 1)                 # RESET (emulation mode: 8-bit)
    for vec in (0x00FFEA, 0x00FFEE):                 # native NMI, IRQ: entered in whatever widths were active
        for m in (0, 1):
            for x in (0, 1):
                descent.entry(w(vec), m, x)


def read_entries(descent, path):
    for line in open(path):
        if line.strip() and not line.startswith('#'):
            pc, mx = line.split()
            descent.entry(int(pc, 16), int(mx[1]), int(mx[3]))


def write_entries(rom_path, out_path, dispatch_ptr, dispatch_ptr_long):
    """The entry points a descent from the vectors of ROM finds, as an --entries file."""
    rom = open(rom_path, 'rb').read()
    rom = rom[512:] if len(rom) % 1024 == 512 else rom
    d = Descent(rom, dispatch_ptr, dispatch_ptr_long)
    vectors(rom, d)
    d.run()
    with open(out_path, 'w') as f:
        f.write('# Entry points found by tools/compile_list/static_seed.py --write-entries:\n'
                '# address and entry widths M?X?. Addresses only, no ROM contents.\n')
        for pc, mxs in sorted((d.reached[key], mxs) for key, mxs in d.entries.items()):
            for m, x in sorted(mxs):
                f.write(f'{pc:06X} M{m}X{x}\n')
    print(f'{len(d.entries)} entry points written to {out_path}')


def listed(text, rommap):
    out = set()
    for block in text.split('[[func]]')[1:]:
        a, b = re.search(r'addr\s*=\s*"([0-9a-fA-F]+)"', block), re.search(r'bank\s*=\s*(\d+)', block)
        if a and b:
            out.add(rommap.canon((int(b[1]) << 16) | int(a[1], 16)))
    return out


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n\n')[0])
    ap.add_argument('project', nargs='?')
    ap.add_argument('rom', nargs='?')
    ap.add_argument('--dry-run', action='store_true')
    ap.add_argument('--no-reset-sim', action='store_true')
    ap.add_argument('--entries')
    ap.add_argument('--dispatch-ptr', type=lambda v: int(v.replace(':', ''), 16))
    ap.add_argument('--dispatch-ptr-long', type=lambda v: int(v.replace(':', ''), 16))
    ap.add_argument('--write-entries', nargs=2, metavar=('ROM', 'OUT'))
    a = ap.parse_args()
    if a.write_entries:
        write_entries(*a.write_entries, a.dispatch_ptr, a.dispatch_ptr_long); return 0
    if not a.project or not a.rom:
        print(__doc__); return 2
    rom = open(a.rom, 'rb').read()
    if len(rom) % 1024 == 512:
        rom = rom[512:]
    try:
        d = Descent(rom, a.dispatch_ptr, a.dispatch_ptr_long)
    except ValueError as e:
        print(f'static_seed.py: {e}: no compile list seeded', file=sys.stderr)
        return 0
    if not a.no_reset_sim:
        # what the start-up code leaves in work RAM (interrupt trampolines, code copied from ROM): see reset_sim.py
        d.shadow = reset_sim.Sim(d.map).run(d.word(0x00FFFC, 2))
    vectors(rom, d)
    if a.entries:
        read_entries(d, a.entries)
    steps = d.run()
    symbols = os.path.join(a.project, 'recomp', 'symbols.toml')
    have = listed(open(symbols).read(), d.map)
    new = sorted((d.reached[key], sorted(mx)) for key, mx in d.entries.items() if key not in have)
    print(f'decoded {steps} instructions, {d.tables} jump tables, {len(d.entries)} entry points '
          f'({len(new)} new)')
    if a.dry_run:
        return 0
    with open(symbols, 'a') as f:
        for pc, mxs in new:
            # one variant per address (the 8-bit widths when seen, the usual calling convention); other widths
            # reaching it run interpreted, which is correct, just not compiled
            m, x = (1, 1) if (1, 1) in mxs else mxs[0]
            f.write(f'\n[[func]]\nname = "stat_{pc:06X}"\naddr = "{pc & 0xFFFF:04x}"\nbank = {pc >> 16}\n'
                    f'entry_m = {m}\nentry_x = {x}\nemit = true\nnote = "static_seed.py"\n')
    print(f'{len(new)} [[func]] entries added to {symbols}')
    return 0


if __name__ == '__main__':
    sys.exit(main())
