"""Add compile-list seeds from a coverage capture of an interpreter run, for what a static descent cannot reach.

    python3 -I dyn_seed.py PROJECT_DIR ROM CAPTURE.json [CAPTURE.json ...] [--dry-run]

CAPTURE.json is the checkpoint a run writes with SNESRECOMP_TIER2_CAPTURE=1 (SNESRECOMP_TIER2_MANIFEST=FILE selects
it; docs/COVERAGE_FEEDBACK.md in the framework). Its "call_gap" discoveries are calls the interpreter made into code
that had no compiled entry, with the M/X widths the call arrived with. Each ROM target (native mode, not work RAM)
becomes a [[func]] stat_XXXXXX with emit = true like static_seed.py's, unless the address is listed already. Jump
tables in RAM, pointers built at run time and handlers a game installs itself show up here and not in the static
descent. As there, a wrong width or a data address is not a correctness risk: a compiled variant only runs when the
CPU arrives with the widths it was built for.
"""
import json, os, sys

sys.path.append(os.path.dirname(os.path.abspath(__file__)))
from rommap import RomMap  # noqa: E402
from static_seed import listed  # noqa: E402


def targets(captures, rommap):
    """{pc: {(m, x)}} of the ROM call targets in the captures, one pc per routine: the first address seen for it."""
    out, first = {}, {}
    for path in captures:
        for d in json.load(open(path)).get('discoveries', []):
            if d.get('site_kind') != 'call_gap' or d.get('emulation') or not d.get('target_pc24'):
                continue
            pc, mx = int(d['target_pc24'], 16), d['entry_mx']
            if rommap.offset(pc) is None or rommap.is_ram(pc) or rommap.byte(pc) in (None, 0x00, 0x02, 0x42, 0xDB, 0xFF):
                continue
            at = first.setdefault(rommap.canon(pc), rommap.seed_address(pc))
            out.setdefault(at, set()).add((int(mx[1]), int(mx[3])))
    return out


def main():
    args = [a for a in sys.argv[1:] if not a.startswith('--')]
    if len(args) < 3:
        print(__doc__); return 2
    project, rom_path, captures = args[0], args[1], args[2:]
    rom = open(rom_path, 'rb').read()
    rm = RomMap(rom)
    symbols = os.path.join(project, 'recomp', 'symbols.toml')
    have = listed(open(symbols).read(), rm)
    new = [(pc, sorted(mx)) for pc, mx in sorted(targets(captures, rm).items()) if rm.canon(pc) not in have]
    print(f'{len(new)} new call targets from {len(captures)} capture(s)')
    if '--dry-run' in sys.argv:
        return 0
    with open(symbols, 'a') as f:
        for pc, mxs in new:
            m, x = (1, 1) if (1, 1) in mxs else mxs[0]
            f.write(f'\n[[func]]\nname = "stat_{pc:06X}"\naddr = "{pc & 0xFFFF:04x}"\nbank = {pc >> 16}\n'
                    f'entry_m = {m}\nentry_x = {x}\nemit = true\nnote = "dyn_seed.py"\n')
    return 0


if __name__ == '__main__':
    sys.exit(main())
