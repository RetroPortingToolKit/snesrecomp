"""Find compiled routines whose control flow depends on run-time data, and keep them interpreted.

    python3 -I tools/compile_list/stack_idioms.py PROJECT_DIR ROM [--apply]

Reads the generated C of a SNESRecomp project (src/gen/*.c) to learn exactly which code was compiled: every
function, every block start and the M/X width of each block. Decodes those blocks from the ROM and reports
routines whose control flow is decided by run-time data (the stack, or code built in RAM), which the compiled
tier cannot run faithfully:

  B  return-address rewrite: a stack-relative store (STA d,S / STA (d,S),Y) reaching above what the block
     itself pushed. Stack-relative reads and stores to the routine's own pushes are harmless: compiled code
     keeps the real stack in RAM; only stack contents that decide control flow break it.
  C  caller-frame pull used for control flow: at least 2 bytes pulled at the routine's entry before any push,
     and the routine then jumps indirectly or pushes and returns (ExecutePtr-style). A pull alone is not
     enough: generated entries in the middle of a routine pull what the routine pushed earlier.
  D  jump into RAM: a direct JMP/JML/JSR/JSL whose target is work RAM (code the game builds at run time, which
     typically jumps back into the middle of the routine).
  E  stack switch: TCS/TXS followed in the same block by a pull or a return. The frame then pulled (flags, index
     registers, return address) belongs to another routine: M/X after a PLP and the return are decided by data.

Hand-pushed return addresses (the RTL trampoline PHK, PEA ret-1, PEA rtl-1, JML target; PEA/PEI + RTS computed
jumps) run compiled: the generator runs the continuation of a frame a routine pushed itself up to the routine's own
return, so they are not flagged.

Each rule marks a gap in the recompiler, worked around here by keeping the routine interpreted until the recompiler
handles it. For rule E the gap is in the decoder's width tracking (recompiler/v2/decoder.py post_state): a PLP with
no matching PHP in the routine keeps the current M/X, so after a stack switch the generated PLY/PLX/PLA pull the
wrong width. When a rule's gap is fixed in the recompiler, drop the rule.

With --apply, every flagged routine is set to emit = false in recomp/symbols.toml (an entry is added for
routines the generator created on its own). Regenerate afterwards; repeat until nothing new is found.
Every mapping tools/compile_list/rommap.py handles (LoROM, HiROM, ExHiROM, S-DD1, SA-1). On SA-1 only main-CPU code is compiled; the SA-1 CPU's program always runs in the
interpreter.
"""
import os, re, sys

sys.path.append(os.path.dirname(os.path.abspath(__file__)))  # after the stdlib: -I leaves the script directory off sys.path
from opcodes import OPERAND_LEN as _L, width  # noqa: E402
from rommap import RomMap  # noqa: E402

PUSH = {0x08: 1, 0x0B: 2, 0x48: 'm', 0x4B: 1, 0x5A: 'x', 0x8B: 1, 0xDA: 'x', 0x62: 2, 0xD4: 2, 0xF4: 2}
PULL = {0x28: 1, 0x2B: 2, 0x68: 'm', 0x7A: 'x', 0xAB: 1, 0xFA: 'x'}
STACK_STORE = {0x83, 0x93}           # STA d,S / STA (d,S),Y
INDIRECT_JUMP = {0x6C, 0x7C, 0xDC, 0xFC}
END = {0x40, 0x4C, 0x5C, 0x60, 0x6B, 0x6C, 0x7C, 0x80, 0x82, 0xDC, 0x00, 0xDB, 0x10, 0x30, 0x50, 0x70,
       0x90, 0xB0, 0xD0, 0xF0, 0xFC, 0x20, 0x22}


def decode_block(rommap, pc24, m, x, stops=()):
    """Instructions from a block start: [(pc24, opcode, operand_bytes, m, x)], up to the first control transfer (or a
    PLP, or one of `stops`). scan() passes no stops: a generated block boundary is not a control transfer, and with
    instruction_blocks every instruction is its own block, so a push and the jump that uses it are in different
    blocks; the straight-line run is followed through them."""
    out, rom = [], rommap.rom
    for _ in range(1024):
        off = rommap.offset(pc24)
        if off is None:
            break
        op = rom[off]
        n = width(_L[op], m, x)
        out.append((pc24, op, rom[off + 1:off + 1 + n], m, x))
        if op == 0xC2:
            v = rom[off + 1]; m = 0 if v & 0x20 else m; x = 0 if v & 0x10 else x
        elif op == 0xE2:
            v = rom[off + 1]; m = 1 if v & 0x20 else m; x = 1 if v & 0x10 else x
        nxt = (pc24 & 0xFF0000) | ((pc24 + 1 + n) & 0xFFFF)
        if op in END or op == 0x28 or nxt in stops:  # PLP changes widths: the generator starts a new block
            break
        pc24 = nxt
    return out


FUNC_RE = re.compile(r'^RecompReturn ([A-Za-z]\w*?)_M([01])X([01])\(CpuState \*cpu\) \{')   # any seed prefix (cov_, stat_, bank_, ...)
LABEL_RE = re.compile(r'^\s*L_([0-9A-F]{4})_M([01])X([01]):')
BLOCK_RE = re.compile(r'cpu_trace_block\(cpu, 0x([0-9A-Fa-f]{6})\)')
ENTRY_RE = re.compile(r'cpu_trace_func_entry\(cpu, 0x([0-9A-Fa-f]{6})')


def compiled_functions(gen_dir):
    """{(name, entry_pc24, m, x): [(block_pc24, m, x), ...]} from the generated C."""
    funcs, cur, lab = {}, None, None
    for fn in sorted(os.listdir(gen_dir)):
        if not fn.endswith('.c'):
            continue
        for line in open(os.path.join(gen_dir, fn), errors='replace'):
            f = FUNC_RE.match(line)
            if f:
                cur = [f.group(1), None, int(f.group(2)), int(f.group(3)), []]
                continue
            if cur is None:
                continue
            e = ENTRY_RE.search(line)
            if e and cur[1] is None:
                cur[1] = int(e.group(1), 16)
                funcs[(cur[0], cur[1], cur[2], cur[3])] = cur[4]
                continue
            lm = LABEL_RE.match(line)
            if lm:
                lab = (int(lm.group(2)), int(lm.group(3)))
                continue
            b = BLOCK_RE.search(line)
            if b and cur[1] is not None and lab is not None:
                cur[4].append((int(b.group(1), 16), lab[0], lab[1]))
            if line.startswith('}'):
                cur, lab = None, None
    return funcs


def ram_target(rommap, pc, op, arg):
    """Direct transfer target in RAM: work RAM ($7E/$7F, the low-RAM mirror below $2000 in banks $00-$3F/$80-$BF) and,
    on SA-1, I-RAM and BW-RAM."""
    if op in (0x5C, 0x22) and len(arg) == 3:
        bank, addr = arg[2], arg[0] | arg[1] << 8
    elif op in (0x4C, 0x20) and len(arg) == 2:
        bank, addr = pc >> 16, arg[0] | arg[1] << 8
    else:
        return None
    return bank << 16 | addr if rommap.is_ram(bank << 16 | addr) else None


def scan(funcs, rom):
    found = {}
    for (name, entry, em, ex), blocks in funcs.items():
        why, entry_pull, indirect, push_return = [], 0, False, False
        for bpc, m, x in blocks:
            depth, pushed_any, reloaded = 0, False, 0
            for pc, op, arg, m2, x2 in decode_block(rom, bpc, m, x):
                if op in STACK_STORE and arg and arg[0] > depth:
                    why.append(f'B ${pc:06X} stores to the stack above its own pushes (offset {arg[0]})')
                t = ram_target(rom, pc, op, arg)
                if t is not None:
                    why.append(f'D ${pc:06X} jumps into RAM code at ${t:06X}')
                if op in INDIRECT_JUMP:
                    indirect = True
                if op in (0x1B, 0x9A):   # TCS / TXS
                    reloaded = pc
                elif reloaded and (op in PULL or op in (0x60, 0x6B, 0x40)):
                    why.append(f'E ${pc:06X} pulls from a stack reloaded at ${reloaded:06X} (a task switch: the frame is another routine\'s)')
                    reloaded = 0
                if op in PULL:
                    n = width(PULL[op], m2, x2)
                    if bpc == entry and not pushed_any and op != 0x28:
                        entry_pull += n
                    depth -= n
                elif op in PUSH:
                    n = width(PUSH[op], m2, x2)
                    depth += n; pushed_any = True
                if op in (0x60, 0x6B) and depth > 0:
                    push_return = True
        if entry_pull >= 2 and (indirect or push_return):
            why.append(f'C ${entry:06X} pulls its return frame at entry and uses it for control flow')
        if why:
            found.setdefault((name, entry), (em, ex, sorted(set(why))))
    return found


def apply(symbols_path, found):
    s = open(symbols_path).read()
    changed = []
    for (name, entry), (m, x, why) in sorted(found.items(), key=lambda k: k[0][1]):
        bank, addr = entry >> 16, entry & 0xFFFF
        # an existing entry is matched by exact bank and address, with or without leading zeros. The generator
        # applies emit = false (force_lle) to the bank's $00-$3F/$80-$BF twin as well, but a routine compiled under
        # both banks is found, and flagged, under each; LoROM $40-$7D is never compiled
        pat = re.compile(r'(\[\[func\]\]\nname = "[^"]*"\naddr = "(?i:0*%x)"\nbank = %d\n(?:(?!\[\[func\]\]).)*?)emit = true'
                         % (addr, bank), re.S)
        s2, n = pat.subn(r'\1emit = false', s, count=1)
        if n:
            s = s2; changed.append((name, why))
            continue
        if re.search(r'addr = "(?i:0*%x)"\nbank = %d\n(?:(?!\[\[func\]\]).)*?emit = false' % (addr, bank), s, re.S):
            continue  # already interpreted
        s += ('\n[[func]]\nname = "stack_%06X"\naddr = "%04x"\nbank = %d\nentry_m = %d\nentry_x = %d\nemit = false\n'
              'note = "stack_idioms.py: %s"\n' % (entry, addr, bank, m, x, why[0][:1] + ' ' + why[0].split(' ', 2)[2]))
        changed.append((name, why))
    open(symbols_path, 'w').write(s)
    return changed


def main():
    args = [a for a in sys.argv[1:] if not a.startswith('--')]
    if len(args) != 2:
        sys.exit(__doc__)
    project, rom_path = args
    rom = open(rom_path, 'rb').read()
    if len(rom) % 1024 == 512:
        rom = rom[512:]
    try:
        rommap = RomMap(rom)
    except ValueError as e:
        # a mapping the tools do not handle: nothing was seeded from this ROM, so nothing to screen
        print(f'stack_idioms.py: {e}: not screened')
        print('0 routine(s) set to interpreted in recomp/symbols.toml')
        return
    found = scan(compiled_functions(os.path.join(project, 'src', 'gen')), rommap)
    for (name, entry), (_, _, why) in sorted(found.items(), key=lambda k: k[0][1]):
        print(f'{name} (${entry:06X})'); [print('   ' + w) for w in why]
    print(f'{len(found)} compiled routine(s) have data-dependent control flow')
    if '--apply' in sys.argv:
        changed = apply(os.path.join(project, 'recomp', 'symbols.toml'), found)
        print(f'{len(changed)} routine(s) set to interpreted in recomp/symbols.toml')


if __name__ == '__main__':
    main()
