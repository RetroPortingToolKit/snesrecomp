"""Find wait loops in ROM bytes: short cycles that only read memory.

A wait loop is a short cycle of instructions that only reads memory and
branches back to its head: a CPU inside one is waiting, not working. The scan
reads the ROM bytes themselves, not the analyzed program, so loops in functions
the analysis refuses or never reaches are found too. It accepts a cycle when

- every instruction is a load, compare or bit test (LDA/LDX/LDY/CMP/CPX/CPY/
  BIT/AND/ORA/EOR) with an immediate, direct-page, absolute or long operand
  (plain or indexed by X/Y), a register transfer or carry/overflow flag
  instruction, NOP, or a conditional branch, and at least one reads memory;
- it closes with a conditional branch or BRA back to the head; every other
  branch in it is one the loop path falls through (it leaves the loop);
- an indexed read does not follow, within the iteration, an instruction that
  writes its index register, so its address is a function of the registers at
  the head.
"""
from __future__ import annotations

import snes65816 as d

MAX_INSNS = 8
MAX_BYTES = 32
# Offsets are scanned in 32 KiB windows: the unit every SNES ROM mapping keeps
# contiguous in CPU address space, so a loop inside one window has the same
# byte layout wherever the cartridge maps it.
WINDOW = 0x8000

_READ_MNEMS = {'LDA', 'LDX', 'LDY', 'CMP', 'CPX', 'CPY', 'BIT', 'AND', 'ORA',
               'EOR'}
_READ_MODES = {d.IMM, d.DP, d.DP_X, d.DP_Y, d.ABS, d.ABS_X, d.ABS_Y, d.LONG,
               d.LONG_X}
# Transfers and flag instructions, with the register each one writes.
_PLAIN_OPS = {
    0xAA: 'X', 0xA8: 'Y', 0x8A: 'A', 0x98: 'A', 0x9B: 'Y', 0xBB: 'X',
    0xBA: 'X', 0x7B: 'A', 0x3B: 'A',            # TAX TAY TXA TYA TXY TYX TSX TDC TSC
    0x18: None, 0x38: None, 0xB8: None, 0xEA: None,   # CLC SEC CLV NOP
}
_CONDITIONAL = {0x10, 0x30, 0xF0, 0xD0, 0x90, 0xB0, 0x50, 0x70}
_BRA = 0x80
_INDEX_OF_MODE = {d.DP_X: 'X', d.ABS_X: 'X', d.LONG_X: 'X',
                  d.DP_Y: 'Y', d.ABS_Y: 'Y'}
_WRITES = {'LDA': 'A', 'AND': 'A', 'ORA': 'A', 'EOR': 'A', 'LDX': 'X', 'LDY': 'Y'}


def _is_wait_loop(rom: bytes, head: int, close: int, m: int, x: int) -> bool:
    """True when head..close (close = the branch back) is a wait loop."""
    written = set()
    count = 0
    reads = False
    cur = head
    while cur <= close:
        if count >= MAX_INSNS:
            return False
        insn = d.decode_insn(rom, cur, 0x8000 | (cur & 0x7FFF), 0, m, x)
        if insn is None or cur + insn.length > close + 2:
            return False
        op = insn.opcode
        if cur == close:
            if op not in _CONDITIONAL and op != _BRA:
                return False
        elif op in _CONDITIONAL:
            pass                      # an exit: falls through on the loop path
        elif op in _PLAIN_OPS:
            written.add(_PLAIN_OPS[op])
        elif insn.mnem in _READ_MNEMS and insn.mode in _READ_MODES:
            index = _INDEX_OF_MODE.get(insn.mode)
            if index and index in written:
                return False
            reads |= insn.mode != d.IMM
            written.add(_WRITES.get(insn.mnem))
        else:
            return False
        count += 1
        cur += insn.length
    return cur == close + 2 and reads


def scan_wait_loops(rom: bytes) -> list:
    """Every wait loop in `rom` (headerless image), for every M/X width the
    bytes decode as one. Returns sorted (offset, m << 1 | x, length)."""
    out = set()
    for close in range(len(rom) - 1):
        op = rom[close]
        if op not in _CONDITIONAL and op != _BRA:
            continue
        disp = rom[close + 1]
        disp = disp - 256 if disp >= 128 else disp
        head = close + 2 + disp
        if head < 0 or head > close or close + 2 - head > MAX_BYTES:
            continue
        if head // WINDOW != (close + 1) // WINDOW:
            continue
        for m in (0, 1):
            for x in (0, 1):
                if _is_wait_loop(rom, head, close, m, x):
                    out.add((head, (m << 1) | x, close + 2 - head))
    return sorted(out)
