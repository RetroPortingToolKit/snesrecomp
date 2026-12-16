"""Opt-in instruction timing against interp816's counted-bus model.

Fetch bytes are charged without reading the ROM twice. Architectural data
accesses use the runtime paced helpers; remaining CPU cycles are internal/6.
Unsupported instructions tier to the interpreter before any charge. In
particular, indirect pointers/dispatches are not re-read to estimate timing.
This is instruction-boundary clock parity, not a bus-phase scheduler.
"""
import re

import snes65816 as d

_M = {"LDA", "STA", "ORA", "AND", "EOR", "ADC", "SBC", "CMP", "BIT", "STZ"}
_X = {"LDX", "LDY", "STX", "STY", "CPX", "CPY"}
_RMW = {"ASL", "LSR", "ROL", "ROR", "INC", "DEC", "TSB", "TRB"}
_DIRECT = {d.DP, d.DP_X, d.DP_Y, d.ABS, d.ABS_X, d.ABS_Y, d.LONG, d.LONG_X, d.STK}
_SPECIAL = {"COP", "BRK", "RTI", "MVN", "MVP", "WAI", "STP", "PEI", "XCE"}
_BUS_CALL = re.compile(r"\bcpu_(?:read|write)(8|16)(?:_linear)?\(")


def data_bytes(insn):
    """Known architectural data bytes, or None for conservative fallback."""
    name, mode = insn.mnem, insn.mode
    if name in _SPECIAL or getattr(insn, "dispatch_entries", None):
        return None
    if name in {"JSR", "JMP"} and mode not in {d.ABS, d.LONG}:
        return None
    m = 1 if insn.m_flag else 2
    x = 1 if insn.x_flag else 2
    if name in {"PHA", "PLA"}: return m
    if name in {"PHX", "PLX", "PHY", "PLY"}: return x
    if name in {"PHP", "PLP", "PHB", "PLB", "PHK"}: return 1
    if name in {"PHD", "PLD", "PEA", "PER", "JSR", "RTS"}: return 2
    if name in {"JSL", "RTL"}: return 3
    if mode in {d.IMP, d.ACC, d.IMM, d.REL, d.REL16}:
        return 0
    if name == "JMP" and mode in {d.ABS, d.LONG}:
        return 0
    if mode not in _DIRECT:
        return None
    if name in _M: return m
    if name in _X: return x
    if name in _RMW: return m * 2
    return None


def plan(insn, lines, cpu_cycles, *, live_operand=False):
    """Return fetch/internal precharge and paced body, or None.

    Checking the emitted byte-access count prevents an optimization or new
    lowering from silently invalidating a previously supported bus recipe.
    The supported bodies have one straight-line data-access sequence; complex
    dispatch/pointer/control helpers deliberately remain authoritative LLE.
    """
    from v2.region_pointers import MODES, plan as pointer_plan
    if getattr(insn, "dispatch_entries", None):
        return None if live_operand else _dispatch_plan(insn, lines, cpu_cycles)
    if insn.mode in MODES and not live_operand:
        return pointer_plan(insn, lines, cpu_cycles)
    count = data_bytes(insn)
    if count is None or live_operand:
        return None
    text = "\n".join(lines)
    actual = sum(int(bits) // 8 for bits in _BUS_CALL.findall(text))
    internal = cpu_cycles - insn.length - count
    if actual != count or internal < 0:
        return None
    # Opcode/operand fetch wraps within the live program bank. Do not call a
    # read accessor: materialized immediate bytes already supplied their value.
    pc = insn.addr & 0xFFFF
    costs = [f"cpu_region_speed(((uint32)cpu->PB << 16) | 0x{(pc + n) & 0xFFFF:04X}u)"
             for n in range(insn.length)]
    if internal:
        costs.append(str(internal * 6))
    paced = re.sub(r"\bcpu_(read|write)(8|16)(?:_linear)?\(", r"cpu_\1\2_paced(", text)
    # Dynamic DP/page/branch additions are native instruction time too. Credit
    # at its origin, never infer elapsed time around nested mixed-tier calls.
    paced = re.sub(r"cpu->master_cycles\s*\+=\s*([^;]+);",
                   r"cpu_add_aot_master_cycles(cpu, \1);", paced).split("\n")
    return " + ".join(costs), paced, []


# JMP (abs,X) and JSR (abs,X) with a resolved target table: the stack bytes
# the emitted body writes (JSR's return address).
_DISPATCH_X = {0x7C: 0, 0xFC: 2}


def _dispatch_plan(insn, lines, cpu_cycles):
    """A resolved (abs,X) jump table. The emitted body switches on X; only its
    fallback lines (an index outside the table, handed to the interpreter at
    the loaded target) read the pointer. The two pointer bytes (program bank,
    at abs+X) are charged here at their region speed, as the interpreter's bus
    charges them, unless the main path reads them itself; the fallback reads
    stay unpaced so they are not charged twice."""
    stack = _DISPATCH_X.get(insn.opcode)
    # A JSR pointer-call pushes its own frame like any JSR; a JMP pointer-call
    # enters the frame a PEA pushed before it: the instruction's own bus work
    # is the same either way.
    if stack is None or getattr(insn, "dispatch_terminal", False):
        return None
    main = [l for l in lines if "interp_tier_" not in l]
    actual = sum(int(bits) // 8 for bits in _BUS_CALL.findall("\n".join(main)))
    pointer = 0 if actual == stack + 2 else 2
    internal = cpu_cycles - insn.length - stack - 2
    if actual != stack + 2 - pointer or internal < 0:
        return None
    pc, table = insn.addr & 0xFFFF, insn.operand & 0xFFFF
    costs = [f"cpu_region_speed(((uint32)cpu->PB << 16) | 0x{(pc + n) & 0xFFFF:04X}u)"
             for n in range(insn.length)]
    costs += [f"cpu_region_speed(((uint32)cpu->PB << 16) | (uint16)(0x{table:04X}u + cpu->X + {n}u))"
              for n in range(pointer)]
    if internal:
        costs.append(str(internal * 6))
    paced = []
    for line in lines:
        if "interp_tier_" not in line:
            line = re.sub(r"\bcpu_(read|write)(8|16)\(", r"cpu_\1\2_paced(", line)
            line = re.sub(r"cpu->master_cycles\s*\+=\s*([^;]+);", r"cpu_add_aot_master_cycles(cpu, \1);", line)
        paced.append(line)
    return " + ".join(costs), paced, []


# Instructions whose data bytes are stack bytes.
_STACK = {"PHA", "PLA", "PHX", "PLX", "PHY", "PLY", "PHP", "PLP", "PHB", "PLB",
          "PHK", "PHD", "PLD", "PEA", "PER", "JSR", "JSL", "RTS", "RTL"}
# The stack window that covers every preincrement/decrement byte.
_STACK_GUARD = "cpu->S >= 0x1FFBu && cpu->S < 0x6005u"


def mmio_guards(insn):
    """(wrap, io): pure address predicates, never a data or pointer read.

    `wrap` holds when a word access's high byte would cross $xx:FFFF. Main's
    one guard sent that to the interpreter, and it still must: the compiled
    accessors (and the I/O bus) form the high byte inside the bank, while
    absolute, indexed and long modes carry into the next bank. `io` holds when
    a data byte may reach the I/O window $2000-$5FFF of a system bank (or, for
    stack operations, when the stack may). Either is None when it cannot hold.
    """
    if getattr(insn, "dispatch_entries", None):
        # JSR (abs,X) through a resolved table pushes its return frame with
        # the paced helpers; JMP (abs,X) touches no stack.
        return (None, _STACK_GUARD) if insn.opcode == 0xFC else (None, None)
    count = data_bytes(insn)
    if not count:
        return None, None
    mode, name, value = insn.mode, insn.mnem, insn.operand
    if name in _STACK:
        return None, _STACK_GUARD
    idx = " + cpu->X" if mode in {d.DP_X, d.ABS_X, d.LONG_X} else " + cpu->Y" if mode in {d.DP_Y, d.ABS_Y} else ""
    if mode in {d.DP, d.DP_X, d.DP_Y}:
        ea = f"(uint16)(cpu->D + 0x{value & 0xFF:02X}u{idx})"
    elif mode == d.STK:
        ea = f"(uint16)(cpu->S + 0x{value & 0xFF:02X}u)"
    elif mode in {d.ABS, d.ABS_X, d.ABS_Y}:
        ea = f"((((uint32)cpu->DB << 16) + 0x{value & 0xFFFF:04X}u{idx}) & 0xFFFFFFu)"
    elif mode in {d.LONG, d.LONG_X}:
        ea = f"((0x{value & 0xFFFFFF:06X}u{idx}) & 0xFFFFFFu)"
    else:
        return None, None
    # RMW count includes both directions, but maximum accessed width is half.
    width = count // 2 if name in _RMW else count
    wrap = f"(({ea}) & 0xFFFFu) == 0xFFFFu" if width > 1 else None
    terms = []
    for n in range(width):
        adr = f"(({ea}) + {n}u)"
        terms.append(f"((({adr} >> 16) & 0x7Fu) < 0x40u && ({adr} & 0xFFFFu) >= 0x2000u && ({adr} & 0xFFFFu) < 0x6000u)")
    return wrap, " || ".join(terms)


def mmio_guard(insn):
    """Both of mmio_guards' predicates as one: where the interpreter must run
    the instruction unless it can stay compiled on the I/O bus (io_fetch)."""
    terms = [t for t in mmio_guards(insn) if t]
    return " || ".join(terms) if terms else None


def io_fetch(insn, body):
    """Fetch clocks for running a guarded instruction compiled on the I/O bus, or None.

    When mmio_guard's predicate holds, the instruction can stay compiled if its
    body is straight-line data access (at most a final fall-through goto): the
    runtime then times it as the interpreter does (interp_bridge_aot_io_begin).
    Stack operations and 16-bit read-modify-writes keep the interpreter: a
    stack in the I/O window is not a game's, and the interpreter writes an RMW
    word high byte first, which the compiled body does not.
    """
    if insn.mnem in _STACK or (insn.mnem in _RMW and not insn.m_flag):
        return None
    lines = [l.strip() for l in body if l.strip()]
    for i, l in enumerate(lines):
        if re.search(r"\b(return|goto)\b", l) and not (i == len(lines) - 1 and l.startswith("goto ")):
            return None
    pc = insn.addr & 0xFFFF
    return " + ".join(f"cpu_region_speed(((uint32)cpu->PB << 16) | 0x{(pc + n) & 0xFFFF:04X}u)"
                      for n in range(insn.length))
