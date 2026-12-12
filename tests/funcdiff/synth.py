"""Synthetic ROM routines for the per-function differential tester's ROM-free
test (docs/FUNC_DIFF.md, tests/test_funcdiff.py).

Writes OUT/synth_gen.c: every routine below recompiled by the real v2 emitter
(emit_function, the path a port's bank files take) for all four M/X variants,
plus the ROM image the compiled side was generated from and the image the
interpreter runs. The two images differ in one byte, inside the routine that
stands for a miscompile.

    python tests/funcdiff/synth.py OUT
"""
from __future__ import annotations

import os
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.abspath(os.path.join(HERE, '..', '..'))
sys.path.insert(0, os.path.join(ROOT, 'recompiler'))

# Bank $00, LoROM. (pc, bytes, what)
ROUTINES = [
    # checksum: A = sum of DP $10-$18, stored to $20, then a JSR to the helper
    (0x8000, [0xE2, 0x30,             # SEP #$30
              0xA2, 0x08,             # LDX #$08
              0xA9, 0x00,             # LDA #$00
              0x18,                   # CLC
              0x75, 0x10,             # loop: ADC $10,X
              0xCA,                   # DEX
              0x10, 0xFB,             # BPL loop
              0x85, 0x20,             # STA $20
              0x20, 0x40, 0x80,       # JSR $8040
              0x60], 'checksum'),     # RTS
    # helper: a hardware write and a DP store
    (0x8040, [0xE2, 0x20,             # SEP #$20
              0xA5, 0x20,             # LDA $20
              0x49, 0x5A,             # EOR #$5A
              0x8D, 0x18, 0x21,       # STA $2118
              0x85, 0x21,             # STA $21
              0x60], 'helper'),       # RTS
    # spins forever when DP $30 & 3 == 0
    (0x8060, [0xE2, 0x30,             # SEP #$30
              0xA5, 0x30,             # LDA $30
              0x29, 0x03,             # AND #$03
              0xF0, 0xFE,             # loop: BEQ loop
              0x85, 0x31,             # STA $31
              0x60], 'spin'),         # RTS
    # 16-bit arithmetic; the interpreter's copy reads ADC $43, not $42
    (0x8080, [0xC2, 0x20,             # REP #$20
              0xA5, 0x40,             # LDA $40
              0x0A,                   # ASL A
              0x65, 0x42,             # ADC $42
              0x85, 0x44,             # STA $44
              0xE2, 0x20,             # SEP #$20
              0x60], 'miscompiled'),  # RTS
]
MISCOMPILE = (0x8080 + 6, 0x43)       # offset of ADC's operand, interpreter byte


def images():
    rom = bytearray(0x8000)
    for pc, code, _ in ROUTINES:
        rom[pc - 0x8000:pc - 0x8000 + len(code)] = bytes(code)
    interp = bytearray(rom)
    interp[MISCOMPILE[0] - 0x8000] = MISCOMPILE[1]
    return bytes(rom), bytes(interp)


def main():
    out = sys.argv[1]
    os.makedirs(out, exist_ok=True)
    from v2.emit_function import emit_function
    from v2.naming import default_func_name
    rom, interp = images()
    parts = ['#include "cpu_state.h"\n#include "cpu_trace.h"\n#include "common_cpu_infra.h"\n']
    parts += ['RecompReturn %s_M%dX%d(CpuState *cpu);' % (default_func_name(0, pc), m, x)
              for pc, _, _ in ROUTINES for m in (0, 1) for x in (0, 1)]
    for pc, _, what in ROUTINES:
        for m in (0, 1):
            for x in (0, 1):
                parts.append(f'/* {what} */')
                parts.append(emit_function(rom, 0, pc, m, x, func_name=default_func_name(0, pc)))
    parts.append('const unsigned char g_synth_rom[0x8000] = {%s};' % ','.join(str(b) for b in rom))
    parts.append('const unsigned char g_synth_interp_rom[0x8000] = {%s};' % ','.join(str(b) for b in interp))
    with open(os.path.join(out, 'synth_gen.c'), 'w', newline='\n') as fh:
        fh.write('\n'.join(parts) + '\n')


if __name__ == '__main__':
    main()
