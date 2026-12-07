"""snesrecomp.recompiler.v2.decoder

Worklist-driven 65816 decoder keyed by (PC, M, X) entry state.

REPLACES THE V1 DECODE BUG: v1's `decode_func` (recomp.py:52-354) tracks
M/X as linear scalars and stores branch-target mode hints in
`pending_flags: Dict[PC, (m, x)]` with explicit last-writer-wins overwrite
(recomp.py:298-300 comment makes this explicit). When two predecessors
reach the same PC with different (m, x), one is silently dropped and that
PC ends up decoded with the wrong mode — which is invalid for 65816
because variable-length immediate operands (LDA #imm in M=1 vs M=0) are
2 bytes vs 3 bytes, so the dropped mode can corrupt every subsequent
instruction's PC offset.

In v2, every instruction is identified by `DecodeKey(pc, m, x)`. Two
predecessors with different mode states produce two distinct
DecodedInsn records at the same PC — both are preserved. Downstream
(v2 cfg / IR / codegen) treats them as two separate blocks.

The opcode table in `snes65816.py` and the per-instruction
`decode_insn(rom, off, pc, bank, m, x)` helper are reused as-is — they
already correctly compute variable-length immediates *given* an (m, x)
input. The bug was always in the v1 caller, not in `decode_insn`.

Public API:
    decode_function(rom, bank, start, entry_m, entry_x, *, end=None)
        -> FunctionDecodeGraph
"""

from dataclasses import dataclass, field
from collections import defaultdict
from typing import Dict, List, Optional, Set, Tuple

import sys
import pathlib

# Allow `from snesrecomp.recompiler.v2 import ...` and standalone test imports.
_THIS_DIR = pathlib.Path(__file__).resolve().parent
_RECOMPILER_DIR = _THIS_DIR.parent
if str(_RECOMPILER_DIR) not in sys.path:
    sys.path.insert(0, str(_RECOMPILER_DIR))

from snes65816 import (  # noqa: E402
    decode_insn, lorom_offset, rom_bank_mirror, is_materialized_rom_address, Insn,
    get_rom_mapping,
    ABS, INDIR, INDIR_X, LONG, IMM, DP, STK, STK_IY, is_rom_address,
)


def addr24(bank: int, pc: int) -> int:
    """Pack bank + 16-bit PC into a 24-bit address (matches Insn.addr)."""
    return ((bank & 0xFF) << 16) | (pc & 0xFFFF)


def _dispatch_target_is_padding(rom: bytes, bank: int, pc16: int,
                                window: int = 16) -> bool:
    """Return True iff the dispatch-table entry's target bytes look like
    unmapped ROM padding (all $FF) or cleared region (all $00).

    Used by the auto-detected dispatch-table reader to terminate a
    table when an entry points into bytes that can't be the start of
    any real handler. SMW's PLA/PLY-indirect-JMP dispatchers
    occasionally have shorter true tables than the auto-detector reads
    (the table's actual count is implicit in the asm code that loads
    the index), and the trailing entries fall on data/padding bytes
    that we then mistakenly auto-promote into phantom functions.

    A target whose first 16 bytes are all $FF is in unmapped ROM
    padding (between real ROM regions, post-end-of-bank, etc.). A
    target whose first 16 bytes are all $00 is similarly suspect.
    Real 65816 code at the target's entry point produces non-uniform
    byte sequences (mix of opcodes + operands).

    NOT a heuristic for code/data classification in general — only
    used to STOP a dispatch table when an obviously-invalid entry is
    encountered. Real code at the target falls through to the
    standard accept path.
    """
    try:
        off = lorom_offset(bank, pc16)
    except AssertionError:
        return True
    if off + window > len(rom):
        return True
    blob = rom[off:off + window]
    if all(b == 0xFF for b in blob):
        return True
    if all(b == 0x00 for b in blob):
        return True
    return False


def _is_abs_indirect_long_jmp(insn) -> bool:
    """True for opcode DC, the 3-byte `JMP [abs]` long-indirect form."""
    return (getattr(insn, 'mnem', '') == 'JMP'
            and getattr(insn, 'opcode', None) == 0xDC)


def _dispatch_kind(insn, table_bases=()) -> str:
    """Return target width for authorized indirect dispatch codegen."""
    return ('long' if (_is_abs_indirect_long_jmp(insn)
                      or getattr(insn, 'length', 3) == 4
                      or len(table_bases or ()) == 3)
            else 'short')


def _autorecover_indirect_xtable(rom: bytes, bank: int, insn,
                                 data_regions=None,
                                 max_entries: int = 256,
                                 func_start: Optional[int] = None
                                 ) -> Optional[Tuple[List[int], int]]:
    """Walk the dispatch table for a `JMP (abs,X)` / `JML (abs,X)` /
    `JSR (abs,X)` at `insn`. Returns `(targets, index_bias)` — a list of
    24-bit target PCs plus the byte distance from the instruction's
    operand to entry 0 (0 for the ordinary layout) — or None if the very
    first entry already looks invalid (no table at this site).

    Termination rules (in order):
      1. table address would cross the bank boundary ($FFFF)
      2. table would reach the dispatch site's own function start —
         the table-precedes-dispatcher layout's hard code boundary
      3. ROM-offset goes off the image
      4. raw target value is null ($0000) AND the next entry is also
         null — pad detected. Single $0000 is preserved as a null-entry
         (some jump tables intentionally have a no-op slot)
      5. raw target value is < $8000 (not LoROM code space)
      6. target points into a cfg `data_region` for the resolved bank
      7. target bytes look like padding ($FF / $00 fill) per
         `_dispatch_target_is_padding`
      8. max_entries hit (defensive)

    `func_start` (16-bit) is the entry PC of the function containing the
    dispatch site. The dominant 65816 layout puts the table immediately
    BEFORE its dispatcher (`<table bytes> ; <dispatcher code>`), so when
    `base < func_start` the table cannot extend at/beyond `func_start`
    without overrunning into the dispatcher's own opcodes. Without this
    bound the walk reads the dispatcher bytes (e.g. `A5 B0 0A AA …`) as
    bogus entries whenever none of the real handlers happens to sit at
    the table's true end.

    Entry size: 2 for JMP (length 3) — INDIR_X target stays in current
    bank. 3 for JML (length 4) — INDIR_X target is a 24-bit pointer.
    """
    base = insn.operand & 0xFFFF
    entry_size = 3 if _dispatch_kind(insn) == 'long' else 2
    # --- Where does the table actually START? ---------------------------
    # The operand of `JSR/JMP ($base,X)` is the address the index is added
    # to, NOT necessarily the address of entry 0. The walk below has always
    # assumed the two coincide and that X is a multiple of entry_size; that
    # assumption is a real ROM fact for most tables and a silent wrong
    # answer for the rest.
    #
    # Yoshi's Island proves the difference. Two of its dispatchers name
    # their own `RTL` opcode as the operand so the table begins one byte
    # later, and index with a state variable that steps 1, 3, 5, ... :
    #
    #     CODE_01DE80: JSR ($DE84,x)   ; X = r_msg_box_state (1,3,5,...)
    #                  PLB
    #                  RTL             ; $01DE84 -- the operand byte
    #     message_box_state_ptr:       ; $01DE85 -- entry 0 lives HERE
    #                  dw $DE93 ...
    #
    # Walking from $DE84 at stride 2 reads every pointer one byte low
    # ($6B93 -> $01936B, $DEA9 -> $01A9DE, ...). Those are addresses in the
    # middle of unrelated routines; they compile, link and run, and the
    # guest disappears into them. Nothing downstream can tell such a list
    # from a real one -- the only authority that can is the cfg
    # `data_region` overlay, which states outright which bytes are the
    # table. Use it: align the walk to the region and bound it by the
    # region's end (a table that runs past the end of a declared data span
    # is reading code bytes as pointers, which is provably wrong).
    #
    # `index_bias` is the byte distance from the operand to entry 0; it is
    # handed to codegen, which recovers the logical index as
    # `(idx_reg - index_bias) / entry_size`. A selector that lands outside
    # the table (e.g. an even X here) wraps out of range and takes the
    # live-pointer interpreter path, which is faithful by construction.
    index_bias = 0
    region_end: Optional[int] = None
    _region = _data_region_containing(data_regions, bank, base)
    if _region is not None:
        region_end = _region[2]
    else:
        for _delta in range(1, entry_size):
            _region = _data_region_starting_at(data_regions, bank,
                                               (base + _delta) & 0xFFFF)
            if _region is not None:
                index_bias = _delta
                region_end = _region[2]
                break
    entries: List[int] = []
    tbl_pc = (base + index_bias) & 0xFFFF
    nulls_in_a_row = 0
    # Hard code boundary for the table-precedes-dispatcher layout: the
    # table ends where the dispatcher's own function begins.
    code_boundary = None
    if func_start is not None and base < (func_start & 0xFFFF):
        code_boundary = func_start & 0xFFFF
    # In-bank handler PCs we've already accepted. Used as an upper bound
    # on the table — once tbl_pc would meet or cross any accepted
    # in-bank handler, we've walked into that handler's code and any
    # further "entry" is mis-decoded handler bytes. Catches the class
    # where the table sits immediately before its first handler (most
    # common 65816 layout: `JSR ($base,X) ; JMP <after> ; <table bytes> ;
    # <handler 0 code>`). Without this check, the walker reads the first
    # 2-3 bytes of handler 0 as a bogus entry, which then gets auto-
    # promoted to a phony function entry — manifests downstream as a
    # cross-fn goto trap to garbage (MMX bank 01 $848E from the
    # $01:D11B dispatch + bank 02 $8F20 from the $02:CFD4 dispatch).
    #
    # Only handlers AT OR ABOVE the table base count: the walk grows
    # upward from `base`, so a target that lives BELOW the table (a
    # handler elsewhere in the bank, e.g. Zelda Module11's submodule-3
    # handler at $8D10 sitting below its table at $9AED) can never be
    # "code the table ran into" and must not terminate the walk. Before
    # this filter, accepting such an entry falsely capped the table at
    # the next slot (Module11 truncated 6→4 entries → submodule-4
    # dispatch_oob trap on walking up into a dungeon falling entrance).
    inbank_handler_pcs: List[int] = []
    while len(entries) < max_entries:
        if tbl_pc + entry_size - 1 > 0xFFFF:
            break
        # Stop at the dispatcher's own function start (table-precedes-
        # dispatcher layout): no entry can begin at/after it.
        if code_boundary is not None and tbl_pc >= code_boundary:
            break
        # Stop at the end of the declared data span holding the table. An
        # entry that reaches past it is composed of code bytes, which is a
        # mis-decode however plausible the resulting address looks. This is
        # the same authority that fixed the start, applied to the end.
        if region_end is not None and tbl_pc + entry_size > region_end:
            break
        # Stop if the next entry's read range would overlap any already-
        # accepted in-bank handler at/above the table base. Equivalent
        # to: table_top >= min(handler_pc for handler_pc >= base).
        if any(tbl_pc >= h for h in inbank_handler_pcs):
            break
        try:
            off = lorom_offset(bank, tbl_pc & 0xFFFF)
        except AssertionError:
            break
        if off + entry_size - 1 >= len(rom):
            break
        addr16 = rom[off] | (rom[off + 1] << 8)
        if entry_size == 3:
            eb = rom[off + 2]
            full = (eb << 16) | addr16
        else:
            eb = bank
            full = (bank << 16) | addr16
        if addr16 == 0 and (entry_size == 2 or eb == 0):
            # Null entry. Tolerate one in a row (some tables leave a
            # slot blank intentionally); two consecutive nulls = pad.
            nulls_in_a_row += 1
            if nulls_in_a_row >= 2:
                # Drop the trailing null we already appended (one too
                # many).
                if entries and entries[-1] == 0:
                    entries.pop()
                break
            entries.append(0)
            tbl_pc += entry_size
            continue
        nulls_in_a_row = 0
        if addr16 < 0x8000:
            break
        if entry_size == 3 and (eb < 0x00 or eb > 0xFF):  # defensive
            break
        if entry_size == 3 and addr16 < 0x8000:
            break
        if _addr_in_data_regions(data_regions, eb, addr16):
            break
        if _dispatch_target_is_padding(rom, eb, addr16):
            break
        entries.append(full)
        # Track in-bank handler PCs so the next iteration's overlap
        # check can stop walking once tbl_pc would cross into one. Only
        # handlers at/above the table base are candidates for "code the
        # upward-growing table ran into"; targets below `base` live
        # elsewhere in the bank and must not bound the walk.
        if eb == bank and base <= addr16 <= 0xFFFF:
            inbank_handler_pcs.append(addr16)
        tbl_pc += entry_size
    if not entries:
        return None
    return entries, index_bias


def _autorecover_local_stride_runway(rom: bytes, bank: int, func_start: int,
                                     site_pc: int, insn,
                                     *,
                                     end: Optional[int] = None,
                                     data_regions=None,
                                     max_entries: int = 4096,
                                     barrier_sites=frozenset(),
                                     ) -> Optional[List[int]]:
    """Recover same-function Duff-runway computed jumps.

    Super Metroid clears OAM with a computed `JMP ($dp)` into the middle
    of a same-function run of `STA abs` instructions:

        LSR A
        STA $dp
        LSR A
        ADC $dp
        CLC
        ADC #runway_base
        STA $dp
        LDA #imm16
        SEP #$30
        JMP ($dp)

    The target pointer is `runway_base + 3 * logical_index`, so every valid
    target is an interior label in the current generated C function. These
    entries must be decoded as local successors, not auto-promoted as
    standalone callable functions.
    """
    if not (insn.mnem == 'JMP' and insn.mode == INDIR and insn.length == 3):
        return None
    dp_addr = insn.operand & 0xFFFF
    if dp_addr > 0x00FF:
        return None

    def read8(pc16: int) -> Optional[int]:
        if not (0x8000 <= pc16 <= 0xFFFF):
            return None
        try:
            off = lorom_offset(bank, pc16)
        except AssertionError:
            return None
        if off >= len(rom):
            return None
        return rom[off]

    site_pc &= 0xFFFF
    p = site_pc - 17
    if p < 0x8000:
        return None

    dp = dp_addr & 0xFF
    expected = (
        (0, 0x4A),        # LSR A
        (1, 0x85),        # STA dp
        (2, dp),
        (3, 0x4A),        # LSR A
        (4, 0x65),        # ADC dp
        (5, dp),
        (6, 0x18),        # CLC
        (7, 0x69),        # ADC #imm16
        (10, 0x85),       # STA dp
        (11, dp),
        (12, 0xA9),       # LDA #imm16
        (15, 0xE2),       # SEP #$30
        (16, 0x30),
        (17, 0x6C),       # JMP ($dp)
        (18, dp),
        (19, 0x00),
    )
    for rel, byte in expected:
        got = read8(p + rel)
        if got != byte:
            return None
    # The pointer is computed by the pattern's own instructions. A `mod_hook`
    # (or a redirect into the pattern) after its first instruction may change
    # A, D or the slot before the JMP reads it: no target universe is proven.
    if any(((bank & 0xFF) << 16 | (pc16 & 0xFFFF)) in barrier_sites
           for pc16 in range(p + 1, (site_pc & 0xFFFF) + 1)):
        return None

    base_lo = read8(p + 8)
    base_hi = read8(p + 9)
    if base_lo is None or base_hi is None:
        return None
    base = base_lo | (base_hi << 8)
    if not (0x8000 <= base <= 0xFFFF):
        return None
    start16 = func_start & 0xFFFF
    if base < start16:
        return None
    if end is not None and base >= (end & 0xFFFF):
        return None
    if _addr_in_data_regions(data_regions, bank, base):
        return None
    if _dispatch_target_is_padding(rom, bank, base):
        return None

    entries: List[int] = []
    first_store_addr: Optional[int] = None
    for i in range(max_entries):
        target_pc = base + i * 3
        if target_pc + 2 > 0xFFFF:
            break
        if end is not None and target_pc >= (end & 0xFFFF):
            break
        if _addr_in_data_regions(data_regions, bank, target_pc):
            break
        op = read8(target_pc)
        lo = read8(target_pc + 1)
        hi = read8(target_pc + 2)
        if op != 0x8D or lo is None or hi is None:
            break
        store_addr = lo | (hi << 8)
        if first_store_addr is None:
            first_store_addr = store_addr
        elif store_addr != ((first_store_addr + i * 4) & 0xFFFF):
            break
        entries.append((bank << 16) | target_pc)

    # Require several consecutive runway slots. A one- or two-instruction
    # match is more likely ordinary code than a computed Duff runway.
    if len(entries) < 4:
        return None
    return entries


def _data_region_containing(data_regions, bank: int, pc16: int
                            ) -> Optional[Tuple[int, int, int]]:
    """The cfg `data_region` tuple (bank, start, end_exclusive) covering
    (bank, pc16), or None. Lets a caller use the region's own bounds, not
    just the yes/no answer `_addr_in_data_regions` gives."""
    if not data_regions:
        return None
    for region in data_regions:
        b, start, end = region
        if b == bank and start <= (pc16 & 0xFFFF) < end:
            return region
    return None


def _data_region_starting_at(data_regions, bank: int, pc16: int
                             ) -> Optional[Tuple[int, int, int]]:
    """The cfg `data_region` tuple that STARTS exactly at (bank, pc16), or
    None. Used to recognise a dispatch table whose first entry sits just
    after the operand byte (see `_autorecover_indirect_xtable`)."""
    if not data_regions:
        return None
    for region in data_regions:
        b, start, _end = region
        if b == bank and start == (pc16 & 0xFFFF):
            return region
    return None


def _addr_in_data_regions(data_regions, bank: int, pc16: int) -> bool:
    """Return True iff (bank, pc16) is inside any cfg-declared
    `data_region <bank> <start> <end>` range.

    cfg `data_region` directives encode a real ROM fact: this byte
    range is a data table, not executable code. Used by the dispatch-
    table reader to halt at entries whose targets land inside data,
    and by the auto-promote pass to refuse synthesizing function
    entries inside data ranges. The classic case is a JSL dispatcher
    whose table overruns into a sibling data table — without the
    cfg fact the decoder can't tell those bytes apart from real
    handlers.

    `data_regions` is the list[tuple[int, int, int]] of (bank, start,
    end_exclusive) tuples produced by cfg_loader. None / empty list
    is a no-op (returns False).
    """
    if not data_regions:
        return False
    pc16 &= 0xFFFF
    bank &= 0xFF
    for (b, s, e) in data_regions:
        if (b & 0xFF) != bank:
            continue
        if (s & 0xFFFF) <= pc16 < (e & 0xFFFF):
            return True
    return False


@dataclass(frozen=True)
class DecodeKey:
    """Identifies a decoded instruction by 24-bit address + entry M/X +
    PHP/PLP stack history.

    Two DecodeKeys are equal iff (pc, m, x, p_stack) all match. Same `pc`
    with different (m, x, p_stack) is multiple distinct keys → multiple
    distinct decoded instances in the graph.

    `p_stack` tracks the LIFO (m, x) snapshots PHP'd within the current
    function body but not yet PLP'd. Each PHP pushes the current (m, x)
    onto this stack; each PLP pops the top entry and RESTORES (m, x) to
    that popped value. Without this tracking, the canonical SMW idiom
    `PHX ; PHY ; PHP ; SEP #$30 ; … ; PLP ; PLY ; PLX ; RTS` (used by
    UpdateSaveBuffer, NMI handlers, and many SEP-bracketed helpers)
    de-syncs static-width pinning at the PLP-restored PLX/PLY: the
    decoder otherwise stays at the post-SEP (m=1, x=1) state through
    PLP, producing 1-byte pops where the runtime expects 2-byte (entry)
    width. PHP/PLP tracking lets the decoder revert to the saved state
    at PLP so push and pull widths match across the bracket.

    Bounded at depth 8; deeper PHP nesting is treated as an unmodeled
    runtime-only state (PHP becomes a no-op for p_stack growth).
    """
    pc: int   # 24-bit ((bank << 16) | local_pc)
    m: int    # entry M flag, 0 or 1
    x: int    # entry X flag, 0 or 1
    p_stack: Tuple[Tuple[int, int], ...] = ()  # PHP-pushed (m, x) LIFO


@dataclass
class DecodedInsn:
    """One instruction decoded at one specific (pc, m, x) entry state."""
    key: DecodeKey
    insn: Insn               # the underlying snes65816.Insn (m_flag/x_flag set to entry m/x)
    successors: List[DecodeKey]


@dataclass
class SuppressedIndirectCall:
    """Bookkeeping entry for a JSR (abs,X) site whose fall-through edge
    was severed because cfg has no `indirect_call_table` directive
    authorising it.

    cfg-required-dispatch-or-kill rule (2026-05-03): the v2 decoder
    refuses to follow the fall-through of an indirect JSR (a,X) when
    cfg hasn't declared a static dispatch table for it. The insn is
    still placed in the graph (so predecessors' successor edges
    resolve), but with successors=[] — that severs the post-JSR
    decode chain so phantom M=0 paths through SMW's SMC-dispatch byte
    sequences don't pollute downstream codegen.

    Each suppressed site is recorded here for the build report. Any
    reach of `site_pc24` at runtime is caught by the always-armed
    phantom-PC trap (runner/src/cpu_trace.c).
    """
    site_pc24: int
    table_base: int
    function_entry_pc24: int
    entry_m: int
    entry_x: int


@dataclass
class DispatchTargetSuppressed:
    """Bookkeeping for a dispatch-table entry the decoder REFUSED to
    accept because the target lands inside a cfg `data_region` (an
    explicit ROM-structure fact saying "these bytes are data, not
    code"). The dispatch table is truncated at this entry; the
    target never becomes a callable handler. Recorded so the build
    report can list every suppression — never silent.
    """
    site_pc24: int       # PC of the dispatcher JSL/JML
    target_pc24: int     # 24-bit address of the rejected entry
    reason: str          # 'data_region' (extensible)
    table_index: int     # 0-based index of the entry that triggered the stop


@dataclass
class UnresolvedIndirect:
    """Bookkeeping entry for an indirect JMP/JML/JSR whose static target
    list the decoder could not recover. Either:
      - auto-recovery didn't match a known idiom at the site, AND
      - no cfg `indirect_dispatch` directive authorised the site.
    v2_regen hard-fails on any non-empty list — there is no stub
    fallback. Authoring an `indirect_dispatch <site> <count> idx:<reg>
    [tables:...]` line in the cfg is the resolution path; recompiler-
    level auto-recovery extensions are the more-complete path.
    """
    site_pc24: int
    mnem: str                # 'JMP' | 'JML' | 'JSR'
    mode: int                # raw addressing mode (snes65816 module)
    operand: int             # raw operand from the insn
    function_entry_pc24: int
    entry_m: int
    entry_x: int


@dataclass
class ConstZFold:
    """Bookkeeping entry for a BEQ/BNE rewritten to an unconditional Goto
    by `_apply_constant_z_fold`. Recorded for the build report so each
    fold is visible/auditable rather than silently absorbed.
    """
    branch_pc24: int          # PC of the BEQ/BNE
    prev_pc24: int            # PC of the preceding LDA/LDX/LDY #imm
    branch_mnem: str          # 'BEQ' | 'BNE'
    prev_mnem: str            # 'LDA' | 'LDX' | 'LDY'
    prev_imm: int             # masked immediate value used for Z
    width_bits: int           # 8 or 16 (op width at the load)
    z_value: int              # 0 or 1
    taken_kind: str           # 'jump' (live edge is the explicit target)
                              # or 'fall' (live edge is fall-through PC)
    live_pc24: int            # surviving successor's 24-bit PC
    dead_pc24: int            # pruned successor's 24-bit PC
    func_entry_pc24: int      # decode_function's entry PC for context
    entry_m: int
    entry_x: int


@dataclass
class FunctionDecodeGraph:
    """Output of `decode_function` for one function entry.

    Attributes:
        entry: the DecodeKey we started at.
        insns: dict keyed by DecodeKey. Two entries may share `key.pc`
            iff they have different `key.m` or `key.x` — that means the
            same PC was decoded twice, once per reaching mode-state, and
            both are preserved. (This is the central correctness fix.)
        suppressed_indirect_calls: list of JSR (abs,X) sites whose
            fall-through edge was severed because cfg has no
            `indirect_call_table` authorisation. See class
            SuppressedIndirectCall above.
        const_z_folds: list of BEQ/BNE rewrites by the constant-Z fold
            post-pass. Each entry records the original branch + the
            statically-proven Z + the surviving and pruned edges.
    """
    entry: DecodeKey
    authority_conflict: bool = False
    insns: Dict[DecodeKey, DecodedInsn] = field(default_factory=dict)
    suppressed_indirect_calls: List[SuppressedIndirectCall] = field(default_factory=list)
    const_z_folds: List[ConstZFold] = field(default_factory=list)
    dispatch_targets_suppressed: List[DispatchTargetSuppressed] = field(default_factory=list)
    # Indirect JMP / JML / JSR sites that the decoder COULD NOT resolve
    # statically: no auto-recovery pattern matched AND no cfg
    # `indirect_dispatch` directive authorised them. v2_regen treats any
    # non-empty list as a hard build failure (no-stub policy).
    unresolved_indirects: List['UnresolvedIndirect'] = field(default_factory=list)
    # Direct calls whose architectural return M/X state was not yet proven.
    # LLE-first analysis asks the decoder to stop at these sites instead of
    # guessing that the callee preserves the caller's widths.  Each tuple is
    # (site_pc24, target_pc24, entry_m, entry_x).
    unknown_callee_exit_sites: List[Tuple[int, int, int, int]] = field(
        default_factory=list)
    # Exact control-flow edges rejected only because they cross a declared
    # function boundary.  The target remains a tail continuation of this
    # function for reachability and exit-mode purposes.  Each tuple is
    # (source_pc24, target DecodeKey).
    boundary_exits: List[Tuple[int, DecodeKey]] = field(default_factory=list)
    # PCs reached by control flow even though the decomp explicitly declares
    # their bytes as data. Some anti-tamper paths deliberately execute an
    # embedded BRK/COP trap; analysis can tier down exactly there without
    # treating the surrounding routine as a wrong-width phantom.
    data_region_exec_pcs: Set[int] = field(default_factory=set)
    # True when a cfg `mod_hook` or `mod_hook_target` PC is decoded in this
    # function. A mutating host callback may change registers, D and memory
    # there, so whole-function value idioms (the TSC/TCS entry-stack restore)
    # are not proven. Mirrors the native graph's `mod_hook_barrier`.
    mod_hook_barrier: bool = False

    def keys_at_pc(self, pc24: int) -> List[DecodeKey]:
        """Return all DecodeKeys with this 24-bit PC (across entry mode states)."""
        return [k for k in self.insns if k.pc == pc24]

    def insns_at_pc(self, pc24: int) -> List[DecodedInsn]:
        return [self.insns[k] for k in self.keys_at_pc(pc24)]


# Mnemonics with no fall-through successor.
_TERMINATORS = frozenset({'RTS', 'RTL', 'RTI', 'STP', 'WAI', 'BRK'})

# Mnemonics with two successors: fall-through AND taken-branch target.
_COND_BRANCHES = frozenset({'BPL', 'BMI', 'BVC', 'BVS', 'BCC', 'BCS', 'BNE', 'BEQ'})



def _reject_unimplemented_pointer_mode(auth, site_pc24, insn, consumer):
    """Fail loudly when a cfg indirect_dispatch names a pointer mode this
    site's opcode cannot implement.

    The pointer modes are opcode-scoped: `rtsstack` is recognised only on a
    PEI site (the PEI;RTS synthetic-frame idiom) and on a PHA site, where it
    names the continuations the PHA pushes (read by the pushed-word dataflow,
    see _stack_state_dataflow). Before this check, a
    `rtsstack` directive on any other opcode was accepted by the cfg loader,
    silently dropped here, and then handled by the GENERIC indexed path --
    which selects a target with `_idx = cpu->X / entry_size`. That produces C
    that compiles, links and runs, and dispatches on a register having nothing
    to do with the intended selector.

    Measured cost of the silence (GWED $00:8F77, a `JML [$00E0]` whose target
    is a rewritten return address): the build reached 66% AOT share and wiped
    the screen at f3127 behind a runaway stack leak, because case 0 fired for
    almost every call. Nothing in the toolchain said the directive had been
    ignored -- the fault was only visible by reading the emitted C.
    """
    if not auth.get('rts_stack'):
        return
    raise ValueError(
        f"indirect_dispatch at ${site_pc24:06X}: `rtsstack` is implemented "
        f"only for a PEI site (the PEI;RTS synthetic-frame idiom) or a PHA "
        f"site (pushed continuations), but this "
        f"site is {insn.mnem} (reached by the {consumer} handler). It would "
        f"otherwise be silently ignored and the site dispatched by INDEX on "
        f"{auth.get('idx_reg', 'X')}, which is not the intended selector. If "
        f"the target is derived from a return address, it is a function of "
        f"the CALLER and no indexed target list at this site can express it.")

def _resolve_indirect_dispatch_targets(rom: bytes, bank: int, insn,
                                       auth: dict) -> Optional[List[int]]:
    """Read N dispatch targets from ROM per the cfg `indirect_dispatch`
    directive. Returns a list of 24-bit PC targets, or None if the
    table-base layout doesn't fit the addressing mode of `insn`.

    auth shape: {
      'count':       int N,
      'idx_reg':     'X' | 'Y',
      'table_bases': tuple of 0..3 16-bit bases.
    }

    Resolution rules:
      ()         — table base is `insn.operand` (JSR/JMP/JML (abs,X) form,
                   or JMP (abs)/JML [abs] with operand as table addr).
                   Entry size = 3 for JML/JSL and opcode DC (`JMP [abs]`),
                   else 2.
      (lo,)      — single static table at `lo`. Entry size from `insn`.
      (lo, hi)   — 2 parallel byte-tables forming a 16-bit pointer per
                   index. Target = (bank << 16) | (rom[hi+i] << 8) | rom[lo+i].
      (lo, hi, bk) — 3 parallel byte-tables forming a 24-bit pointer per
                   index. Target = (rom[bk+i] << 16) | (rom[hi+i] << 8) | rom[lo+i].
                   This is the Module_MainRouting / JML [DP] form.

    All table reads are in the dispatching insn's bank (`bank`). LoROM
    range check + ROM-length check applied per entry; out-of-range
    returns None (cfg/ROM mismatch).
    """
    count = int(auth['count'])
    bases = auth.get('table_bases') or ()

    # Explicit target list: no ROM table to walk. Used by pointer-sourced
    # CALL cfg (`ptrcall`) and by local computed-goto runway recovery.
    if auth.get('targets'):
        entries: List[int] = []
        for t in auth['targets']:
            tv = int(t)
            if tv > 0xFFFFFF:
                return None
            # Zero is a real null dispatch slot, not bank:$0000. Preserve it
            # so every downstream consumer can skip the slot consistently.
            if tv == 0:
                entries.append(0)
            elif get_rom_mapping() == 'hirom' and _dispatch_kind(insn, bases) == 'short':
                # An inherited contract may spell the physical target in its
                # authored bank. Near transfers keep the executing PB, which
                # can give the same bytes different successors (ROM vs RAM).
                entries.append((bank << 16) | (tv & 0xFFFF))
            else:
                entries.append(tv if tv > 0xFFFF else ((bank << 16) | tv))
        if len(entries) != count:
            return None
        return entries

    if len(bases) >= 2:
        # Parallel byte-tables. Walk i = 0..count-1, read one byte from
        # each table, compose the target.
        lo_base = bases[0] & 0xFFFF
        hi_base = bases[1] & 0xFFFF
        bk_base = bases[2] & 0xFFFF if len(bases) == 3 else None
        entries: List[int] = []
        for i in range(count):
            try:
                lo_off = lorom_offset(bank, (lo_base + i) & 0xFFFF)
                hi_off = lorom_offset(bank, (hi_base + i) & 0xFFFF)
            except AssertionError:
                return None
            if max(lo_off, hi_off) >= len(rom):
                return None
            lo = rom[lo_off]
            hi = rom[hi_off]
            if bk_base is not None:
                try:
                    bk_off = lorom_offset(bank, (bk_base + i) & 0xFFFF)
                except AssertionError:
                    return None
                if bk_off >= len(rom):
                    return None
                eb = rom[bk_off]
                entries.append((eb << 16) | (hi << 8) | lo)
            else:
                entries.append((bank << 16) | (hi << 8) | lo)
        return entries

    # Single-table form. Base is operand (bases=()) or bases[0] (bases=(lo,)).
    if bases:
        base = bases[0] & 0xFFFF
    else:
        base = insn.operand & 0xFFFF
    # Entry size: 3 for JML/JSL and for opcode DC (`JMP [abs]`, a
    # 3-byte instruction that loads a 24-bit target); otherwise 2.
    entry_size = 3 if _dispatch_kind(insn) == 'long' else 2
    entries: List[int] = []
    tbl_pc = base
    for _i in range(count):
        if tbl_pc + entry_size - 1 > 0xFFFF:
            return None
        try:
            off = lorom_offset(bank, tbl_pc & 0xFFFF)
        except AssertionError:
            return None
        if off + entry_size - 1 >= len(rom):
            return None
        addr16 = rom[off] | (rom[off + 1] << 8)
        if entry_size == 3:
            eb = rom[off + 2]
            entries.append((eb << 16) | addr16)
        else:
            entries.append((bank << 16) | addr16)
        tbl_pc += entry_size
    return entries


# Maximum PHP nesting depth tracked by p_stack. Bounded to keep the
# state space finite — beyond this depth, additional PHPs are no-ops for
# decoder state (any PLP at that depth conservatively keeps the current
# (m, x)). SMW typical code uses depth 0–1, sometimes 2; 8 is safe.
_PHP_STACK_MAX_DEPTH = 8


def post_state(insn: Insn, in_m: int, in_x: int,
               in_p_stack: Tuple[Tuple[int, int], ...] = ()
               ) -> Tuple[int, int, Tuple[Tuple[int, int], ...]]:
    """Compute (m, x, p_stack) AFTER executing `insn`, given entry state.

    REP/SEP clear/set M and X bits independently per the operand bitmask;
    p_stack is unchanged (REP/SEP don't push P).

    PHP pushes the current (m, x) onto p_stack; (m, x) themselves are
    unchanged (PHP only pushes P, doesn't modify the flag bits). At PLP
    later, this snapshot is restored.

    PLP pops the top of p_stack and restores (m, x) to that snapshot. If
    p_stack is empty (unbalanced PLP — caller pushed P, or a coding
    error), keep (m, x) at the current state (conservative).

    XCE, RTI, and other M/X-affecting ops not modeled here — they keep
    the current state. PLP via this path correctly handles the
    PHP/PLP-balanced common case.
    """
    mnem = insn.mnem
    if mnem == 'REP':
        m = 0 if (insn.operand & 0x20) else in_m
        x = 0 if (insn.operand & 0x10) else in_x
        return m, x, in_p_stack
    if mnem == 'SEP':
        m = 1 if (insn.operand & 0x20) else in_m
        x = 1 if (insn.operand & 0x10) else in_x
        return m, x, in_p_stack
    if mnem == 'PHP':
        if len(in_p_stack) < _PHP_STACK_MAX_DEPTH:
            return in_m, in_x, in_p_stack + ((in_m, in_x),)
        # Stack overflow — keep current state, drop the push silently.
        # Beyond depth 8 we lose tracking but don't pollute state.
        return in_m, in_x, in_p_stack
    if mnem == 'PLP':
        if in_p_stack:
            popped_m, popped_x = in_p_stack[-1]
            return popped_m, popped_x, in_p_stack[:-1]
        # PLP with empty p_stack — caller pushed P before JSR, or
        # unbalanced. Keep current state.
        return in_m, in_x, in_p_stack
    return in_m, in_x, in_p_stack


def post_mx(insn: Insn, in_m: int, in_x: int) -> Tuple[int, int]:
    """Back-compat shim: returns just (m, x) without p_stack tracking.

    Callers that don't thread p_stack will lose PHP/PLP-bracketed
    correctness. New code should use post_state() directly. Kept for
    any external/test code that imports post_mx.
    """
    m, x, _ = post_state(insn, in_m, in_x, ())
    return m, x


def _successors(insn: Insn, key: DecodeKey, bank: int,
                callee_exit_mx: Optional[Dict] = None,
                callee_exit_mx_modes: Optional[Dict] = None,
                stop_on_unknown_callee_exit: bool = False,
                unknown_callee_exit_sites: Optional[List] = None,
                ) -> List[DecodeKey]:
    """Compute successor DecodeKeys for one decoded instruction.

    Returns plain DecodeKey list (kind-agnostic) for callers that only
    need successors. See `_labeled_successors` for the (key, kind)
    variant used by `decode_function`'s end: gating logic.
    """
    return [k for (k, _kind) in
            _labeled_successors(insn, key, bank,
                                callee_exit_mx=callee_exit_mx,
                                callee_exit_mx_modes=callee_exit_mx_modes,
                                stop_on_unknown_callee_exit=(
                                    stop_on_unknown_callee_exit),
                                unknown_callee_exit_sites=(
                                    unknown_callee_exit_sites))]


def _labeled_successors(insn: Insn, key: DecodeKey, bank: int,
                        callee_exit_mx: Optional[Dict] = None,
                        callee_exit_mx_modes: Optional[Dict] = None,
                        rom: Optional[bytes] = None,
                        inline_arg_map: Optional[Dict[int, int]] = None,
                        stop_on_unknown_callee_exit: bool = False,
                        unknown_callee_exit_sites: Optional[List] = None):
    """Compute (DecodeKey, edge_kind) tuples for one decoded instruction.

    `edge_kind` is one of:
        'jump'        — control-flow edge whose TARGET is named explicitly
                        in the insn (BRA/BRL/cond-branch-taken/JMP-ABS).
                        These edges may cross the cfg-declared end:
                        boundary because the asm explicitly transfers
                        there — the original routine's lifetime extends
                        across them, even though `end:` says the next
                        cfg function starts at that PC.
        'fall'        — natural fall-through to the next instruction
                        (linear, JSR/JSL-after-call, cond-branch-not-
                        taken). These edges respect end:; falling
                        through past end: would pull the next function's
                        body into this one and is forbidden.
        terminator    -> [] (no successors)
        JMP INDIR/(X) -> [] (table-driven; caller's job)
        JMP LONG/JML  -> [] (cross-bank; caller's job)

    The distinction matters for the inline-cross-fn-blocks model
    (control-flow correctness fix, 2026-05-02): a BRA into a label past
    end: must IMPORT that label's blocks into the current function so
    PHB/PLB pairs and other stack-lifetime invariants stay matched
    within one C function scope. Treating arbitrary jump targets as new
    C functions (the prior auto-promote behavior) split asm routines
    across multiple C bodies and stranded their PHBs without their
    matching PLBs — root cause of DB=$C0 at dispatch entry.
    """
    post_m, post_x, post_p_stack = post_state(insn, key.m, key.x, key.p_stack)
    pc = insn.addr & 0xFFFF
    next_pc = (pc + insn.length) & 0xFFFF

    mnem = insn.mnem

    if mnem == 'BRK' and getattr(insn, 'brk_rti', False):
        # brk_rti: the interrupt round trip returns past the signature byte
        # with P restored, so the widths and the PHP stack are unchanged.
        return [(DecodeKey(addr24(bank, next_pc), key.m, key.x, key.p_stack), 'fall')]

    if mnem in _TERMINATORS:
        return []

    if mnem in ('BRA', 'BRL'):
        return [(DecodeKey(addr24(bank, insn.operand), post_m, post_x, post_p_stack), 'jump')]

    if mnem in _COND_BRANCHES:
        return [
            (DecodeKey(addr24(bank, next_pc), post_m, post_x, post_p_stack), 'fall'),
            (DecodeKey(addr24(bank, insn.operand), post_m, post_x, post_p_stack), 'jump'),
        ]

    if mnem == 'JMP':
        if insn.mode == ABS:
            return [(DecodeKey(addr24(bank, insn.operand), post_m, post_x, post_p_stack), 'jump')]
        # INDIR / INDIR_X (table-dispatch) and LONG (cross-bank) — no
        # static successors at this layer.
        return []

    # Long-jump (JML) is decoded as JMP+LONG above; JSL is its own mnem.
    # Both are cross-routine calls; only the fall-through (return site)
    # is decoded into THIS function. The callee is a separate cfg entry.
    #
    # If `callee_exit_mx` provides this callee's exit (m, x) under the
    # entry variant we're calling with, use it for the fall-through key.
    # Without that, we'd assume m/x are preserved across the JSR — wrong
    # whenever the callee has an internal SEP/REP that doesn't restore
    # before returning (e.g. SMW's $00:F465 sets m=1 via SEP #$20,
    # leaving caller in m=1 even though caller had m=0 pre-call). The
    # decoder previously kept caller's (m, x), causing it to mis-decode
    # subsequent operand widths and synthesise phantom branch targets
    # at mid-instruction bytes (root cause of the RunPlayerBlockCode
    # -1 stack drift / "Mario dies on slope" bug, 2026-05-03).
    #
    # p_stack is preserved across JSR/JSL: the callee's own PHP/PLP is
    # internal to its body. A well-balanced callee leaves the caller's
    # PHP/PLP stack untouched.
    if mnem in ('JSR', 'JSL'):
        # Source-authoritative inline-return-address ABI.  This direct JSR's
        # callee consumes the frame as table data and never resumes lexical
        # fall-through, so it is terminal regardless of whether the callee has
        # a conventional exit-mode fact.
        if (getattr(insn, 'terminal_jsr', False)
                or getattr(insn, 'noreturn_jsr', False)):
            return []
        ret_m, ret_x = post_m, post_x
        target_pc24: Optional[int] = None
        if mnem == 'JSR' and insn.length == 3 and insn.mode != INDIR_X:
            target_pc24 = addr24(bank, insn.operand & 0xFFFF)
        elif mnem == 'JSL':
            target_pc24 = insn.operand & 0xFFFFFF
        # JSR/JSL to an INLINE-ARGUMENT routine: the callee reads its own
        # return address off the stack, consumes the N bytes that follow
        # the call as a parameter, and advances the stacked return address
        # by N so its RTS/RTL returns past them (the classic 65816
        # inline-arg idiom; see detect_inline_arg_bytes). The recompiled
        # callee still reads those bytes correctly (the emitted JSL pushes
        # the real return PC), but the CALLER's fall-through must skip them
        # — otherwise the decoder runs straight into the argument data and
        # misdecodes it as code (Super Metroid I_RESET: the 3-byte ROM
        # pointer after `JSL APU_UploadBankIP` decoded as BRK, truncating
        # reset). Auto-detected per callee, applied at every call site — no
        # cfg hint. Skip N bytes for the return/fall-through key.
        if inline_arg_map and target_pc24 is not None:
            nskip = inline_arg_map.get(target_pc24)
            if nskip is None:
                tbank = (target_pc24 >> 16) & 0xFF
                if rom_bank_mirror(tbank) is not None:
                    nskip = inline_arg_map.get(target_pc24 ^ 0x800000)
            if nskip:
                next_pc = (next_pc + nskip) & 0xFFFF
        callee_exit_known = False
        if callee_exit_mx is not None:
            if target_pc24 is not None:
                # Lookup keyed by (target_pc24, entry_m, entry_x) — same
                # entry variant we're invoking. Different variants of
                # the same callee may have different exit (m, x).
                key_lookup = (target_pc24, post_m, post_x)
                hit = callee_exit_mx.get(key_lookup)
                if hit is None:
                    tbank = (target_pc24 >> 16) & 0xFF
                    if rom_bank_mirror(tbank) is not None:
                        mirror_pc24 = target_pc24 ^ 0x800000
                        hit = callee_exit_mx.get(
                            (mirror_pc24, post_m, post_x))
                if hit is not None:
                    em, ex = hit
                    if em is not None and ex is not None:
                        ret_m, ret_x = em & 1, ex & 1
                        callee_exit_known = True
        # Proven multi-mode exit set: the callee provably returns in more
        # than one (m, x) state (e.g. a conditional SEP/REP on one return
        # path). Fork the fall-through into one DecodeKey per PROVEN mode;
        # the emitter selects the live continuation with its post-call
        # runtime-width switch (`/* dynamic post-call MxXy */`). This is
        # exact — every forked width is a real, proven callee exit — and
        # it replaces the historic behaviors at these sites (truncate-to-
        # LLE under stop_on_unknown_callee_exit, or the unsound width-
        # preservation assumption otherwise). The former <=2-mode and
        # next-insn-must-be-a-branch gates dated from when mode sets came
        # from the heuristic exit-mx autoroute rather than the whole-
        # program fixed point; proven facts need no such fences.
        if (not callee_exit_known and target_pc24 is not None
                and callee_exit_mx_modes is not None):
            mode_set = callee_exit_mx_modes.get((target_pc24, post_m, post_x))
            if mode_set is None:
                tbank = (target_pc24 >> 16) & 0xFF
                if rom_bank_mirror(tbank) is not None:
                    mode_set = callee_exit_mx_modes.get(
                        (target_pc24 ^ 0x800000, post_m, post_x))
            if mode_set is not None:
                if not mode_set:
                    # Empty is a positive proof that this callee never
                    # returns to the instruction after JSR/JSL. The call is a
                    # terminal edge for this function, not an unknown exit.
                    return []
                seen = set()
                succs = []
                for em, ex in sorted((m & 1, x & 1) for (m, x) in mode_set):
                    if (em, ex) in seen:
                        continue
                    seen.add((em, ex))
                    succs.append(
                        (DecodeKey(addr24(bank, next_pc), em, ex, post_p_stack),
                         'fall'))
                if succs:
                    return succs
        if (stop_on_unknown_callee_exit and target_pc24 is not None
                and not callee_exit_known):
            if unknown_callee_exit_sites is not None:
                item = (insn.addr & 0xFFFFFF, target_pc24,
                        post_m & 1, post_x & 1)
                if item not in unknown_callee_exit_sites:
                    unknown_callee_exit_sites.append(item)
            return []
        return [(DecodeKey(addr24(bank, next_pc), ret_m, ret_x, post_p_stack), 'fall')]

    # Default: linear fall-through with post-instruction mode.
    return [(DecodeKey(addr24(bank, next_pc), post_m, post_x, post_p_stack), 'fall')]


def _pea_ptrcall_return_pc(rom: Optional[bytes], bank: int, pc: int,
                           fallback_next: int) -> int:
    """Return the RTS destination for `PEA <ret_minus_1>; JMP (ptr)`.

    The dispatched handler does not return to the byte after the JMP. It
    returns through the 16-bit value pushed by PEA, so hardware resumes at
    `PEA_operand + 1`. Some state-machine dispatchers choose that to equal
    the lexical fall-through; instruction-list loops intentionally point it
    back to their loop body.
    """
    if rom is None:
        return fallback_next & 0xFFFF
    prev_pc = (pc - 3) & 0xFFFF
    try:
        off = lorom_offset(bank, prev_pc)
    except AssertionError:
        return fallback_next & 0xFFFF
    if off + 2 >= len(rom) or rom[off] != 0xF4:  # PEA abs
        return fallback_next & 0xFFFF
    pea_operand = rom[off + 1] | (rom[off + 2] << 8)
    return (pea_operand + 1) & 0xFFFF


def _detect_inline_arg_bytes_stack_slot(rom: bytes, bank: int, addr: int,
                                        entry_m: int = 1, entry_x: int = 1,
                                        barrier_sites=frozenset()):
    """Detect whether the subroutine at (bank, addr) is a JSR/JSL
    INLINE-ARGUMENT routine, returning the inline byte count N (or None).

    An inline-arg routine reads its own return address off the stack, uses
    the N bytes immediately following the call site as a parameter, and
    ADVANCES the stacked return address by a constant N so its RTS/RTL
    returns PAST the inline data. The game-agnostic 65816 signature:

        LDA $rr,S        ; load the current return-address-low slot
        ... (A preserved: STA dp/abs, CLC/SEC) ...
        ADC #N           ; advance the return address by N
        STA $rr,S        ; write it back to the SAME slot

    N is the count of inline bytes every call site must skip after the
    JSR/JSL (see `_labeled_successors`). Auto-detecting this from the
    callee — rather than a per-target cfg hint — is the correct fix
    (PRINCIPLES: hints are not correctness; the byte count is a property
    of the callee's own code). Canonical case: Super Metroid
    APU_UploadBankIP ($80:800A), 3-byte inline ROM pointer.

    Conservative by construction: only the exact load-add-store-back-to-
    same-slot idiom matches, and any A-clobbering instruction in between
    resets the match — so a routine that merely reads its return address
    (e.g. a JSL dispatch helper) without adding a constant and storing it
    back is NOT flagged. Returns None on the first terminator or after a
    short instruction budget.

    The routine is assumed to be entered in binary mode. SED and SEP #$08
    set the decimal flag, CLD and REP #$08 clear it, and PHP/PLP carry it the
    same way they carry M/X. ADC #imm in decimal mode is BCD and does not
    yield a usable byte count, so it stops the match."""
    from snes65816 import decode_insn, lorom_offset, STK
    # Opcodes that PRESERVE A (may appear between the load and the
    # add/store-back): stores, flag set/clear, register transfers that
    # read A, pushes, index ops, compares, NOPs.
    A_PRESERVING = {
        0x85, 0x8D, 0x8F, 0x95, 0x9D, 0x99, 0x92, 0x87, 0x97, 0x81, 0x91,
        0x9C, 0x9E,                                   # STA / STZ
        0x86, 0x8E, 0x96, 0x84, 0x8C, 0x94,           # STX / STY
        0x18, 0x38, 0xD8, 0xF8, 0x58, 0x78, 0xB8,     # CLC/SEC/CLD/SED/CLI/SEI/CLV
        0xAA, 0xA8,                                   # TAX/TAY (read A)
        0xE8, 0xC8, 0xCA, 0x88,                       # INX/INY/DEX/DEY
        0xA2, 0xA6, 0xB6, 0xAE, 0xBE,                 # LDX
        0xA0, 0xA4, 0xB4, 0xAC, 0xBC,                 # LDY
        0xE0, 0xE4, 0xEC, 0xC0, 0xC4, 0xCC,           # CPX/CPY
        0x48, 0xDA, 0x5A, 0x08, 0x8B, 0x4B, 0x0B,     # PHA/PHX/PHY/PHP/PHB/PHK/PHD
        0xEA, 0x42,                                   # NOP / WDM
    }
    Y_MUTATING = {
        0x44, 0x54, 0xA0, 0xA4, 0xB4, 0xAC, 0xBC, 0xC8, 0x88, 0x7A, 0xA8, 0x9B,
    }
    X_MUTATING = {
        0x44, 0x54, 0xA2, 0xA6, 0xB6, 0xAE, 0xBE, 0xE8, 0xCA, 0xFA, 0xAA, 0xBA,
        0xBB,
    }
    CONTROL_TRANSFER = {
        0x00, 0x02, 0x10, 0x20, 0x22, 0x30, 0x40, 0x4C, 0x50, 0x5C, 0x60, 0x6B,
        0x70, 0x80, 0x82, 0x90, 0xB0, 0xD0, 0xDC, 0xF0, 0x6C, 0x7C,
    }
    pc = addr & 0xFFFF
    m, x = entry_m & 1, entry_x & 1
    stack_depth = 0
    return_valid = 0b11
    status_slots = {}

    def return_mask(start, size):
        mask = 0
        if start <= 1 < start + size:
            mask |= 0b01
        if start <= 2 < start + size:
            mask |= 0b10
        return mask

    def return_bytes_valid(start, size):
        if start != 1 or size not in (1, 2):
            return False
        mask = (1 << size) - 1
        return return_valid & mask == mask

    def invalidate_stack_write(start, size):
        nonlocal return_valid
        return_valid &= ~return_mask(start, size)
        for pos in range(start, start + size):
            status_slots.pop(pos, None)

    def push_bytes(size):
        nonlocal stack_depth
        stack_depth -= size
        start = stack_depth + 1
        invalidate_stack_write(start, size)
        return start

    a_slot = None
    a_slot_size = 0
    a_pulled = False
    a_pulled_size = 0
    a_added = 0
    a_carry = None
    # Decimal flag: 0 binary, 1 BCD, None unknown. ADC #imm only yields a
    # usable constant in binary mode, so anything else stops the match.
    decimal = 0
    y_slot = None
    y_slot_size = 0
    y_pulled = False
    y_pulled_size = 0
    y_added = 0
    x_pulled = False
    x_pulled_size = 0
    x_added = 0
    budget = 0
    while budget < 96:
        budget += 1
        # cfg `mod_hook` / `mod_hook_target` past the entry: a host callback
        # (or a redirect) may change A, X, Y, D or memory mid-idiom.
        if pc != (addr & 0xFFFF) and ((bank & 0xFF) << 16 | pc) in barrier_sites:
            return None
        from snes65816 import is_rom_address
        if not is_rom_address(bank, pc):
            return None
        try:
            off = lorom_offset(bank, pc)
        except AssertionError:
            return None
        if off >= len(rom):
            return None
        try:
            ins = decode_insn(rom, off, pc, bank, m=m, x=x)
        except Exception:
            return None
        if ins is None:
            return None
        op, mn = ins.opcode, ins.mnem
        if mn in _TERMINATORS:
            return None
        if mn == 'REP':
            if ins.operand & 0x20:
                changed = m != 0
                m = 0
                if changed:
                    a_slot = None
                    a_slot_size = 0
                    a_pulled = False
                    a_pulled_size = 0
                    a_added = 0
                    a_carry = None
            if ins.operand & 0x10:
                changed = x != 0
                x = 0
                if changed:
                    y_slot = None
                    y_slot_size = 0
                    y_pulled = False
                    y_pulled_size = 0
                    y_added = 0
                    x_pulled = False
                    x_pulled_size = 0
                    x_added = 0
            if ins.operand & 0x01 and (a_slot is not None or a_pulled):
                a_carry = 0
            if ins.operand & 0x08:
                decimal = 0
        elif mn == 'SEP':
            if ins.operand & 0x20:
                changed = m != 1
                m = 1
                if changed:
                    a_slot = None
                    a_slot_size = 0
                    a_pulled = False
                    a_pulled_size = 0
                    a_added = 0
                    a_carry = None
            if ins.operand & 0x10:
                changed = x != 1
                x = 1
                if changed:
                    y_slot = None
                    y_slot_size = 0
                    y_pulled = False
                    y_pulled_size = 0
                    y_added = 0
                    x_pulled = False
                    x_pulled_size = 0
                    x_added = 0
            if ins.operand & 0x01 and (a_slot is not None or a_pulled):
                a_carry = 1
            if ins.operand & 0x08:
                decimal = 1
        elif mn == 'LDA' and ins.mode == STK:
            slot = ins.operand & 0xFF
            size = 1 if m else 2
            tracked = return_bytes_valid(stack_depth + slot, size)
            a_slot = slot if tracked else None
            a_slot_size = size if tracked else 0
            a_pulled = False
            a_pulled_size = 0
            a_added = 0
            a_carry = None
        elif op == 0x68:                       # PLA
            size = 1 if m else 2
            a_slot = None
            a_slot_size = 0
            a_pulled = return_bytes_valid(stack_depth + 1, size)
            a_pulled_size = size if a_pulled else 0
            a_added = 0
            a_carry = None
            stack_depth += size
        elif op == 0xA8:                       # TAY
            if m == x and (a_slot is not None or a_pulled):
                y_slot = a_slot
                y_slot_size = a_slot_size
                y_pulled = a_pulled
                y_pulled_size = a_pulled_size
                y_added = a_added
            else:
                y_slot = None
                y_slot_size = 0
                y_pulled = False
                y_pulled_size = 0
                y_added = 0
        elif op == 0x98:                       # TYA
            if m == x and (y_slot is not None or y_pulled):
                a_slot = y_slot
                a_slot_size = y_slot_size
                a_pulled = y_pulled
                a_pulled_size = y_pulled_size
                a_added = y_added
                a_carry = None
            else:
                a_slot = None
                a_slot_size = 0
                a_pulled = False
                a_pulled_size = 0
                a_added = 0
                a_carry = None
        elif op == 0x18:                       # CLC
            if a_slot is not None or a_pulled:
                a_carry = 0
        elif op == 0x38:                       # SEC
            if a_slot is not None or a_pulled:
                a_carry = 1
        elif op == 0x69 and (a_slot is not None or a_pulled):   # ADC #imm
            if a_carry is None or decimal != 0:
                a_slot = None
                a_slot_size = 0
                a_pulled = False
                a_pulled_size = 0
                a_added = 0
            else:
                width_mask = 0xFF if m else 0xFFFF
                a_added = (a_added + ins.operand + a_carry) & width_mask
            a_carry = None
        elif op == 0x83 and ins.mode == STK:      # STA $nn,S — return-addr write-back
            slot = ins.operand & 0xFF
            size = 1 if m else 2
            start = stack_depth + slot
            writeback = (a_slot is not None and slot == a_slot and
                         a_slot_size == size and start == 1)
            mask = return_mask(start, size)
            if writeback and a_added and (return_valid | mask) == 0b11:
                return a_added if a_added <= 0xFF else None
            invalidate_stack_write(start, size)
            if writeback and not a_added:
                return_valid |= mask
        elif op == 0x48:                          # PHA
            size = 1 if m else 2
            start = push_bytes(size)
            if (a_pulled and a_pulled_size == size and
                    start == 1):
                if a_added:
                    if (return_valid | return_mask(start, size)) == 0b11:
                        return a_added if a_added <= 0xFF else None
                else:
                    return_valid |= return_mask(start, size)
        elif op == 0xFA:                          # PLX
            size = 1 if x else 2
            x_pulled = return_bytes_valid(stack_depth + 1, size)
            x_pulled_size = size if x_pulled else 0
            x_added = 0
            stack_depth += size
        elif op == 0xE8 and x_pulled:             # INX
            x_added = (x_added + 1) & 0xFFFF
        elif op == 0xDA:                          # PHX
            size = 1 if x else 2
            start = push_bytes(size)
            if (x_pulled and x_pulled_size == size and
                    start == 1):
                if x_added:
                    if (return_valid | return_mask(start, size)) == 0b11:
                        return x_added & 0xFF
                else:
                    return_valid |= return_mask(start, size)
        elif op == 0x5A:                          # PHY
            push_bytes(1 if x else 2)
        elif op == 0x08:                          # PHP
            status_slots[push_bytes(1)] = (m, x, decimal)
        elif op in (0x8B, 0x4B):                 # PHB / PHK
            push_bytes(1)
        elif op == 0x0B:                          # PHD
            push_bytes(2)
        elif op in (0xF4, 0xD4, 0x62):           # PEA / PEI / PER
            push_bytes(2)
            a_slot = None
            a_slot_size = 0
            a_pulled = False
            a_pulled_size = 0
            a_added = 0
            a_carry = None
        elif op == 0x7A:                          # PLY
            stack_depth += 1 if x else 2
            a_slot = None
            a_slot_size = 0
            a_pulled = False
            a_pulled_size = 0
            a_added = 0
            a_carry = None
            y_slot = None
            y_slot_size = 0
            y_pulled = False
            y_pulled_size = 0
            y_added = 0
        elif op == 0xAB:                          # PLB
            stack_depth += 1
            a_slot = None
            a_slot_size = 0
            a_pulled = False
            a_pulled_size = 0
            a_added = 0
            a_carry = None
        elif op == 0x2B:                          # PLD
            stack_depth += 2
            a_slot = None
            a_slot_size = 0
            a_pulled = False
            a_pulled_size = 0
            a_added = 0
            a_carry = None
        elif op == 0x28:                          # PLP
            saved = status_slots.pop(stack_depth + 1, None)
            if saved is None:
                return None
            stack_depth += 1
            # The pulled status byte carries D as well as M/X, so the matching
            # PHP records all three.
            m, x, decimal = saved
            a_slot = None
            a_slot_size = 0
            a_pulled = False
            a_pulled_size = 0
            a_added = 0
            a_carry = None
            y_slot = None
            y_slot_size = 0
            y_pulled = False
            y_pulled_size = 0
            y_added = 0
            x_pulled = False
            x_pulled_size = 0
            x_added = 0
        elif op in (0x9A, 0x1B, 0xFB):           # TXS / TCS / XCE
            return None
        elif op in CONTROL_TRANSFER:
            a_slot = None
            a_slot_size = 0
            a_pulled = False
            a_pulled_size = 0
            a_added = 0
            a_carry = None
            y_slot = None
            y_slot_size = 0
            y_pulled = False
            y_pulled_size = 0
            y_added = 0
            x_pulled = False
            x_pulled_size = 0
            x_added = 0
        elif op in A_PRESERVING:
            if op in (0xE0, 0xE4, 0xEC, 0xC0, 0xC4, 0xCC):
                a_carry = None
            elif op == 0xD8:                      # CLD
                decimal = 0
            elif op == 0xF8:                      # SED
                decimal = 1
            if op in Y_MUTATING:
                y_slot = None
                y_slot_size = 0
                y_pulled = False
                y_pulled_size = 0
                y_added = 0
            if op in X_MUTATING:
                x_pulled = False
                x_pulled_size = 0
                x_added = 0
            pass                                  # A unchanged; keep tracking
        else:
            a_slot = None                         # A clobbered — reset
            a_slot_size = 0
            a_pulled = False
            a_pulled_size = 0
            a_added = 0
            a_carry = None
            if op in Y_MUTATING:
                y_slot = None
                y_slot_size = 0
                y_pulled = False
                y_pulled_size = 0
                y_added = 0
            if op in X_MUTATING:
                x_pulled = False
                x_pulled_size = 0
                x_added = 0
        pc = (pc + ins.length) & 0xFFFF
    return None


def _pulled_return_slots(insns) -> set:
    """Addresses that received a byte pulled straight off the stack.

    `PLA` immediately followed by `STA <dp/abs>` is how a routine copies its
    own return address out of the stack frame. Two or more of those in a row,
    into consecutive addresses, is a 16- or 24-bit return-address pointer.
    Returns the base address of every such run.
    """
    got = []
    pending = False
    for ins in insns:
        if ins.opcode == 0x68:            # PLA
            pending = True
            continue
        if pending and ins.opcode in (0x85, 0x8D):   # STA dp / STA abs
            got.append(ins.operand & 0xFFFF)
        pending = False
    bases = set()
    run_start = None
    for i, a in enumerate(got):
        if run_start is None:
            run_start = a
        elif a != got[i - 1] + 1:
            run_start = a
        if run_start is not None and a - run_start >= 1:
            bases.add(run_start)
    return bases


def _indirect_through_pulled_return(insns, last) -> bool:
    """True when `last` is an indirect jump through a pulled return address."""
    bases = _pulled_return_slots(insns)
    if not bases:
        return False
    ptr = last.operand & 0xFFFF
    return ptr in bases


def detect_dp_return_inline_arg_bytes(rom: bytes, bank: int, addr: int,
                                      barrier_sites=frozenset()):
    """Inline-argument count for the PLA-into-direct-page return idiom.

    `detect_inline_arg_bytes` above recognises the form that writes the
    adjusted return address BACK TO THE STACK SLOT and leaves through RTS/RTL.
    This is the other spelling: pull the 24-bit return address into consecutive
    direct-page bytes, add the inline size to the low word, and leave through
    `JML [dp]`. Gundam Wing Endless Duel's $00:8F2F is the canonical case and
    has 37 call sites, so getting it wrong is not a local defect.

        STA $E4              ; (the routine's own index argument)
        SEP #$20
        PLA / STA $E0        ; return address low
        PLA / STA $E1        ;                high
        PLA / STA $E2        ;                bank
        ...
        CLC / LDA $E0 / ADC #$0007 / STA $E0
        JML [$00E0]          ; return, past 7 bytes of inline data

    Returns N, or None when the shape does not match exactly.
    """
    from snes65816 import decode_insn, lorom_offset
    pc = addr & 0xFFFF
    m = x = 1
    pulled = []          # dp addresses that received a PLA byte, in order
    pending_pla = False
    ret_base = None
    armed = False        # LDA <ret_base> seen, tracking an ADC
    added = 0
    found_n = None
    budget = 0
    while budget < 160:
        budget += 1
        # cfg `mod_hook` / `mod_hook_target` past the entry: a host callback
        # (or a redirect) may change A, X, Y, D or memory mid-idiom.
        if pc != (addr & 0xFFFF) and ((bank & 0xFF) << 16 | pc) in barrier_sites:
            return None
        from snes65816 import is_rom_address
        if not is_rom_address(bank, pc):
            return None
        try:
            off = lorom_offset(bank, pc)
        except AssertionError:
            return None
        if off >= len(rom):
            return None
        try:
            ins = decode_insn(rom, off, pc, bank, m=m, x=x)
        except Exception:
            return None
        if ins is None:
            return None
        op = ins.opcode

        if ins.mnem == 'REP':
            if ins.operand & 0x20: m = 0
            if ins.operand & 0x10: x = 0
        elif ins.mnem == 'SEP':
            if ins.operand & 0x20: m = 1
            if ins.operand & 0x10: x = 1

        if op == 0x68:                                  # PLA
            pending_pla = True
        elif pending_pla and op == 0x85:                # STA dp, right after PLA
            pulled.append(ins.operand & 0xFF)
            pending_pla = False
            if len(pulled) >= 2 and pulled[-1] == pulled[-2] + 1:
                ret_base = pulled[0]
        else:
            pending_pla = False
            if ret_base is not None:
                if op == 0xA5 and (ins.operand & 0xFF) == ret_base:   # LDA dp
                    armed, added = True, 0
                elif armed and op == 0x69:                            # ADC #imm
                    added = (added + ins.operand) & 0xFFFF
                elif armed and op == 0x85 and (ins.operand & 0xFF) == ret_base:
                    if added:
                        found_n = added                  # LDA/ADC/STA back to dp
                    armed = False
                elif op == 0xDC:                                      # JML [abs]
                    ptr = ins.operand & 0xFFFF
                    if (ptr & 0xFF) == ret_base and (ptr >> 8) == 0 and found_n:
                        return found_n & 0xFF
                    return None
                elif ins.mnem in ('RTS', 'RTL', 'RTI', 'JMP', 'JML', 'STP'):
                    return None
        pc = (pc + ins.length) & 0xFFFF
    return None


def detect_inline_arg_bytes(rom: bytes, bank: int, addr: int,
                            entry_m: int = 1, entry_x: int = 1,
                            barrier_sites=frozenset()):
    """Inline-argument byte count for the routine at (bank, addr), or None.

    Two spellings of the same idiom, tried in order:
      * stack-slot write-back, leaving through RTS/RTL
        (`_detect_inline_arg_bytes_stack_slot`)
      * pull into direct page, leaving through `JML [dp]`
        (`detect_dp_return_inline_arg_bytes`)

    The second cannot be folded into the first: that scanner returns None the
    moment it meets a terminator, and `JML [dp]` IS this form's terminator.
    """
    n = _detect_inline_arg_bytes_stack_slot(rom, bank, addr, entry_m, entry_x,
                                            barrier_sites)
    if n is not None:
        return n
    return detect_dp_return_inline_arg_bytes(rom, bank, addr, barrier_sites)


def classify_dispatch_helper(rom: bytes, bank: int, addr: int,
                             barrier_sites=frozenset()):
    """Identify whether the subroutine at (bank, addr) is a JSL-jump-table
    dispatch helper. Returns 'short' (16-bit table entries), 'long'
    (24-bit table entries), or None.

    Pattern (canonical SMW + general 65816 ExecutePtr-style):
      - body PULAs/PLYs the JSL return PC off the SNES stack
      - body computes a table index and JMPs through (table,X) / [abs]
      - between the first `ASL A` and the next `TAY/TAX`, the presence
        of `ADC` distinguishes 24-bit vs 16-bit entries

    Ported from v1 recomp.py:_classify_dispatch_helper. Tracks REP/SEP
    so AND #imm decodes at correct width — without that tracking, the
    AND #$FFFF in $00:86DF gets sliced into AND #$FF + BRK $0A, eating
    the ASL A that's the classifier's signature.
    """
    from snes65816 import (decode_insn, lorom_offset, ACC, INDIR, INDIR_X,
                            INDIR_L)
    insns = []
    pc = addr & 0xFFFF
    m, x = 1, 1
    safety = 0
    while safety < 256:
        safety += 1
        # cfg `mod_hook` / `mod_hook_target` past the entry: a host callback
        # (or a redirect) may change A, X, Y, D or memory mid-idiom.
        if pc != (addr & 0xFFFF) and ((bank & 0xFF) << 16 | pc) in barrier_sites:
            return None
        from snes65816 import is_rom_address
        if not is_rom_address(bank, pc):
            return None
        try:
            offset = lorom_offset(bank, pc)
        except AssertionError:
            return None
        if offset >= len(rom):
            return None
        try:
            ins = decode_insn(rom, offset, pc, bank, m=m, x=x)
        except Exception:
            return None
        if ins is None:
            return None
        insns.append(ins)
        # Update mode for subsequent decodes.
        if ins.mnem == 'REP':
            if ins.operand & 0x20: m = 0
            if ins.operand & 0x10: x = 0
        elif ins.mnem == 'SEP':
            if ins.operand & 0x20: m = 1
            if ins.operand & 0x10: x = 1
        if ins.mnem in ('RTS', 'RTL', 'RTI', 'BRA', 'BRL', 'JMP', 'JML', 'STP'):
            break
        pc = (pc + ins.length) & 0xFFFF

    if not insns:
        return None
    # Must pull return address off stack.
    if not any(i.mnem in ('PLA', 'PLY') for i in insns):
        return None
    # Must end with an indirect jump.
    last = insns[-1]
    if not (last.mnem in ('JMP', 'JML') and
            last.mode in (INDIR, INDIR_X, INDIR_L)):
        return None
    # ...but an indirect jump THROUGH THE PULLED RETURN ADDRESS is a return,
    # not a dispatch. The inline-argument idiom pulls its own 24-bit return
    # address into consecutive direct-page bytes, advances it past the inline
    # data, and leaves through `JML [dp]`. That matches every structural test
    # above — PLA present, terminal indirect jump, and an `ASL A ... TAX` that
    # is really indexing a DATA table (Gundam Wing's $00:8F2F indexes a bitmask
    # table for TSB, not a jump table). Classifying it as a dispatch synthesises
    # a jump table out of unrelated data and abandons every call site.
    if _indirect_through_pulled_return(insns, last):
        return None
    # Width: ASL A ... TAY/TAX, with ADC in between → long.
    asl_seen = False
    has_adc = False
    for ins in insns:
        if not asl_seen:
            if ins.mnem == 'ASL' and ins.mode == ACC:
                asl_seen = True
            continue
        if ins.mnem == 'ADC':
            has_adc = True
        if ins.mnem in ('TAY', 'TAX'):
            return 'long' if has_adc else 'short'
    return None


# ── decode_function memoization cache ───────────────────────────────
#
# decode_function is pure for fixed inputs: no module-level mutable
# state is read, and grep verifies external callers never mutate the
# returned FunctionDecodeGraph (only decoder.py itself writes to
# graph.insns inside the worklist). Returned graphs are therefore safe
# to share across callers via cache. Callers must not mutate; doing so
# poisons the cached entry for every subsequent caller with the same
# key.
#
# Key composition: immutable ROM bytes + primitive args + a strong-reference
# identity token for every Optional dict/list/set.
#
# Why hash(rom): rom bytes are immutable; CPython caches the hash on
# the bytes object after first compute (O(n) once, O(1) thereafter).
# id(rom) would NOT be safe across multiple bytes objects in one
# process — Python may reuse the address of a GC'd object.
#
# Why identity for dict/list/set kwargs (NOT _freeze): freezing big dicts
# (callee_exit_mx in a late auto-promote pass has thousands of items)
# is O(N) per decode call. With ~30k decode calls per pass × full
# freeze of a 10k-item dict per call, the freeze dominates wall-clock
# and makes A1 a regression vs the pre-cache pipeline. id() is O(1).
# A bare id() still permits address reuse because the integer does not retain
# the object. _ObjectIdentity below owns a strong reference and compares by
# identity, closing that collision without an O(N) semantic freeze.
# Callers must not mutate a kwarg dict while passing it to
# decode_function — that would poison the cache silently.
#
# **Memory bounding is the caller's responsibility.** Different
# pipeline phases pass different kwarg combinations, so the same
# (entry, m, x) tuple gets cached under N keys across N phases.
# v2_regen.py calls clear_decode_cache() at every phase boundary.

_DECODE_CACHE: Dict[tuple, "FunctionDecodeGraph"] = {}
_DECODE_CACHE_HITS = 0
_DECODE_CACHE_MISSES = 0
_DECODE_CACHE_ENABLED = False  # v2_regen enables unless --no-decode-cache

# Process-wide default inline-argument map (see detect_inline_arg_bytes /
# _labeled_successors). v2_regen builds it once per regen and installs it
# here so EVERY decode_function caller in the process picks it up without
# threading the param through every pre-pass call site. An explicit
# `inline_arg_map=` arg still overrides this (used on the multiprocessing
# emit-worker path, which can't see a main-process global). None => no
# inline-arg routines known (pre-detection / no callers declared).
_ACTIVE_INLINE_ARG_MAP: Optional[Dict[int, int]] = None


def set_active_inline_arg_map(m: Optional[Dict[int, int]]) -> None:
    """Install the process-wide default inline-arg map used as the
    fall-back when decode_function is called without an explicit
    `inline_arg_map`. Pass None/{} to clear."""
    global _ACTIVE_INLINE_ARG_MAP
    _ACTIVE_INLINE_ARG_MAP = m or None


# Process-wide cfg `longjmp_slot` set (16-bit absolute slots that only hold a
# stack pointer saved in an enclosing frame). program_emit installs it once per
# run, like the inline-arg map. Peer: DecodeEnv::longjmp_slots in recompiler-rs.
_ACTIVE_LONGJMP_SLOTS: frozenset = frozenset()


def set_active_longjmp_slots(slots) -> None:
    """Install the cfg `longjmp_slot` set. Clears the decode cache when it
    changes, since a TCS reloading one of these slots decodes differently."""
    global _ACTIVE_LONGJMP_SLOTS
    new = frozenset(int(slot) & 0xFFFF for slot in (slots or ()))
    if new != _ACTIVE_LONGJMP_SLOTS:
        _ACTIVE_LONGJMP_SLOTS = new
        clear_decode_cache()


def set_decode_cache_enabled(enabled: bool) -> None:
    """Enable/disable decode_function memoization. Disabling clears."""
    global _DECODE_CACHE_ENABLED
    _DECODE_CACHE_ENABLED = bool(enabled)
    if not _DECODE_CACHE_ENABLED:
        clear_decode_cache()


_INSTRUCTION_AUTHORITY = {}
_AUTHORITY_DATA = {}


def set_instruction_authority(parsed):
    """Install byte/boundary constraints for one analysis and emission run."""
    global _INSTRUCTION_AUTHORITY, _AUTHORITY_DATA
    authority = {}
    data = {}
    for bank, _path, cfg in parsed:
        for start, end in cfg.authority_data:
            banks = [bank]
            mirror = rom_bank_mirror(bank)
            if mirror is not None and start >= 0x8000:
                banks.append(mirror)
            for mapped_bank in banks:
                mask = data.setdefault(mapped_bank, bytearray(0x10000))
                mask[start:end] = b'\x01' * (end-start)
        for start, raw in cfg.authority_insns.items():
            banks = [bank]
            mirror = rom_bank_mirror(bank)
            if mirror is not None and start >= 0x8000:
                banks.append(mirror)
            for mapped_bank in banks:
                for n in range(len(raw)):
                    pc = (mapped_bank << 16) | (start + n)
                    value = raw if n == 0 else b""
                    if pc in authority and authority[pc] != value:
                        raise ValueError(f"overlapping instruction authority at {pc:06X}")
                    authority[pc] = value
    if any(data.get(pc >> 16, b'')[pc & 0xFFFF: (pc & 0xFFFF)+1] == b'\x01'
           for pc in authority):
        raise ValueError("instruction authority overlaps authoritative data")
    _INSTRUCTION_AUTHORITY = authority
    _AUTHORITY_DATA = data
    clear_decode_cache()


def clear_decode_cache() -> None:
    """Drop every cached decode result and reset counters."""
    global _DECODE_CACHE_HITS, _DECODE_CACHE_MISSES
    _DECODE_CACHE.clear()
    _DECODE_CACHE_HITS = 0
    _DECODE_CACHE_MISSES = 0


def decode_cache_stats() -> Dict[str, int]:
    """Snapshot of {enabled, hits, misses, size}."""
    return {
        "enabled": 1 if _DECODE_CACHE_ENABLED else 0,
        "hits": _DECODE_CACHE_HITS,
        "misses": _DECODE_CACHE_MISSES,
        "size": len(_DECODE_CACHE),
    }


def _freeze(obj):
    """Recursively convert dict/list/set into a hashable, deterministic
    representation for cache keys. dicts are sorted by repr(key) so two
    dicts with the same content but different insertion order produce
    the same frozen form. Handles tuple keys (callee_exit_mx uses
    (pc24, m, x) keys) via repr-sort."""
    if obj is None:
        return None
    if isinstance(obj, (int, str, bool, float, bytes)):
        return obj
    if isinstance(obj, tuple):
        return tuple(_freeze(x) for x in obj)
    if isinstance(obj, frozenset):
        return frozenset(_freeze(x) for x in obj)
    if isinstance(obj, dict):
        return tuple(sorted(
            ((_freeze(k), _freeze(v)) for k, v in obj.items()),
            key=lambda kv: repr(kv[0]),
        ))
    if isinstance(obj, list):
        return tuple(_freeze(x) for x in obj)
    if isinstance(obj, set):
        return frozenset(_freeze(x) for x in obj)
    return obj


class _ObjectIdentity:
    """Hashable, strong-reference identity token for context objects.

    A bare ``id(obj)`` cache key does not retain ``obj``, allowing Python to
    reuse that address after a pipeline phase replaces a mapping.  This token
    makes address reuse impossible without paying an O(N) content-freeze on
    every decode.  Context mappings are immutable snapshots within a cache
    phase; callers replace the snapshot or clear the cache when facts change.
    """

    __slots__ = ('obj', '_hash')

    def __init__(self, obj):
        self.obj = obj
        self._hash = id(obj)

    def __hash__(self):
        return self._hash

    def __eq__(self, other):
        return isinstance(other, _ObjectIdentity) and self.obj is other.obj


def _identity(obj):
    return _ObjectIdentity(obj) if obj is not None else None


def decode_function(rom: bytes, bank: int, start: int,
                    entry_m: int, entry_x: int,
                    *, end: Optional[int] = None,
                    max_insns: int = 12000,
                    dispatch_helpers: Optional[Dict[int, str]] = None,
                    indirect_call_tables: Optional[Dict[int, dict]] = None,
                    indirect_dispatch: Optional[Dict[int, dict]] = None,
                    hle_dispatch: Optional[Dict[int, str]] = None,
                    data_regions: Optional[List[Tuple[int, int, int]]] = None,
                    callee_exit_mx: Optional[Dict] = None,
                    callee_exit_mx_modes: Optional[Dict] = None,
                    sibling_entry_pcs: Optional[set] = None,
                     inline_arg_map: Optional[Dict[int, int]] = None,
                     terminal_jsr_sites: Optional[set] = None,
                     noreturn_jsr_sites: Optional[set] = None,
                     brk_rti_sites: Optional[set] = None,
                     stop_on_unknown_callee_exit: bool = False,
                     hle_entry_pcs: Optional[set] = None,
                     live_operand_sites: Optional[set] = None,
                     mod_operand_sites: Optional[set] = None,
                     mod_hook_sites: Optional[set] = None,
                     mod_hook_target_sites: Optional[set] = None,
                    ) -> "FunctionDecodeGraph":
    """Public cached wrapper around `_decode_function_uncached`.

    See `_decode_function_uncached` for decoder semantics. The cache is
    process-local; callers must treat the returned graph as immutable
    (it is shared across cache hits with the same key). v2_regen.py
    calls clear_decode_cache() between phases to bound memory."""
    # Both interfaces have runtime values, so neither may seed constant folds.
    # Emission still distinguishes cartridge reads from mod-owned values.
    live_operand_sites = (set(live_operand_sites or ()) |
                          set(mod_operand_sites or ())) or None
    if inline_arg_map is None:
        inline_arg_map = _ACTIVE_INLINE_ARG_MAP
    if not _DECODE_CACHE_ENABLED:
        return _decode_function_uncached(
            rom, bank, start, entry_m, entry_x,
            end=end, max_insns=max_insns,
            dispatch_helpers=dispatch_helpers,
            indirect_call_tables=indirect_call_tables,
            indirect_dispatch=indirect_dispatch,
            hle_dispatch=hle_dispatch,
            data_regions=data_regions,
            callee_exit_mx=callee_exit_mx,
            callee_exit_mx_modes=callee_exit_mx_modes,
            sibling_entry_pcs=sibling_entry_pcs,
            inline_arg_map=inline_arg_map,
            terminal_jsr_sites=terminal_jsr_sites,
            noreturn_jsr_sites=noreturn_jsr_sites,
            brk_rti_sites=brk_rti_sites,
            stop_on_unknown_callee_exit=stop_on_unknown_callee_exit,
            hle_entry_pcs=hle_entry_pcs,
            live_operand_sites=live_operand_sites,
            mod_hook_sites=mod_hook_sites,
            mod_hook_target_sites=mod_hook_target_sites,
        )

    cache_key = (
        rom, bank, start, entry_m & 1, entry_x & 1, end, max_insns,
        _identity(dispatch_helpers),
        _identity(indirect_call_tables),
        _identity(indirect_dispatch),
        _identity(hle_dispatch),
        _identity(data_regions),
        _identity(callee_exit_mx),
        _identity(callee_exit_mx_modes),
        _identity(sibling_entry_pcs),
        _identity(inline_arg_map),
        _identity(terminal_jsr_sites),
        _identity(noreturn_jsr_sites),
        _identity(brk_rti_sites),
        bool(stop_on_unknown_callee_exit),
        frozenset(pc & 0xFFFF for pc in (hle_entry_pcs or ())),
        frozenset(pc & 0xFFFFFF for pc in (live_operand_sites or ())),
        frozenset(pc & 0xFFFFFF for pc in (mod_hook_sites or ())),
        frozenset(pc & 0xFFFFFF for pc in (mod_hook_target_sites or ())),
    )
    cached = _DECODE_CACHE.get(cache_key)
    if cached is not None:
        global _DECODE_CACHE_HITS
        _DECODE_CACHE_HITS += 1
        return cached

    global _DECODE_CACHE_MISSES
    _DECODE_CACHE_MISSES += 1
    graph = _decode_function_uncached(
        rom, bank, start, entry_m, entry_x,
        end=end, max_insns=max_insns,
        dispatch_helpers=dispatch_helpers,
        indirect_call_tables=indirect_call_tables,
        indirect_dispatch=indirect_dispatch,
        hle_dispatch=hle_dispatch,
        data_regions=data_regions,
        callee_exit_mx=callee_exit_mx,
        callee_exit_mx_modes=callee_exit_mx_modes,
        sibling_entry_pcs=sibling_entry_pcs,
        inline_arg_map=inline_arg_map,
        terminal_jsr_sites=terminal_jsr_sites,
        noreturn_jsr_sites=noreturn_jsr_sites,
        brk_rti_sites=brk_rti_sites,
        stop_on_unknown_callee_exit=stop_on_unknown_callee_exit,
        hle_entry_pcs=hle_entry_pcs,
        live_operand_sites=live_operand_sites,
        mod_hook_sites=mod_hook_sites,
        mod_hook_target_sites=mod_hook_target_sites,
    )
    _DECODE_CACHE[cache_key] = graph
    return graph


def _decode_function_uncached(rom: bytes, bank: int, start: int,
                              entry_m: int, entry_x: int,
                              **kwargs) -> "FunctionDecodeGraph":
    """Decode passes until no sibling split holds a pending push.

    A jump onto a sibling entry is a tail edge only when the path holds no
    bytes of its own on the stack. With an outstanding PHB/PHA/PHX/PHY/PHD/...
    the sibling's pulls consume this entry's pushes, and split there its RTS
    looks like an outer-caller return (issue #323). Such siblings are decoded
    through, as for a pending PHP. Mirrors decode_function in decoder.rs.

    An RTS that pops a word this function pushed (PEA <cont-1> ... RTS, or a
    cfg `rtsstack` PHA) is a local goto, not a return. Which RTSes do that is
    a property of the decoded graph, so decode, solve the pushed words, and
    decode again with those RTSes as gotos until the set is stable. A set that
    keeps changing is abandoned: those RTSes stay returns and the variant
    keeps its unproven-nonlocal-return dependency.
    """
    through: Set[int] = set()
    rts_gotos: Dict[DecodeKey, Tuple[int, ...]] = {}
    rts_rounds = 0
    rts_abandoned = False
    while True:
        graph = _decode_function_pass(rom, bank, start, entry_m, entry_x,
                                      through=frozenset(through),
                                      rts_gotos=dict(rts_gotos), **kwargs)
        changed = False
        sibling_entry_pcs = kwargs.get('sibling_entry_pcs')
        if sibling_entry_pcs is not None:
            before = len(through)
            through.update(_sibling_splits_with_pending_push(
                graph, sibling_entry_pcs))
            changed |= len(through) != before
        if not rts_abandoned:
            found = _rts_continuation_targets(graph)
            if found != rts_gotos:
                rts_rounds += 1
                if rts_rounds > _RTS_GOTO_MAX_ROUNDS:
                    rts_abandoned = True
                    rts_gotos = {}
                else:
                    rts_gotos = found
                changed = True
        if not changed:
            return graph


# Re-decode rounds allowed for the pushed-continuation RTS set to settle.
_RTS_GOTO_MAX_ROUNDS = 16


def _sibling_splits_with_pending_push(graph: "FunctionDecodeGraph",
                                      sibling_entry_pcs) -> List[int]:
    """16-bit sibling entry PCs this graph splits at while the jumping path
    holds a positive local stack delta."""
    out_states, _ = _stack_delta_dataflow(graph)
    out: List[int] = []
    for key, di in graph.insns.items():
        for succ in di.successors:
            pc16 = succ.pc & 0xFFFF
            if succ in graph.insns or pc16 not in sibling_entry_pcs:
                continue
            if any(state is not None and state > 0
                   for state in out_states.get(key, ())):
                out.append(pc16)
    return out


def _decode_function_pass(rom: bytes, bank: int, start: int,
                    entry_m: int, entry_x: int,
                    *, end: Optional[int] = None,
                    max_insns: int = 12000,
                    dispatch_helpers: Optional[Dict[int, str]] = None,
                    indirect_call_tables: Optional[Dict[int, dict]] = None,
                    indirect_dispatch: Optional[Dict[int, dict]] = None,
                    hle_dispatch: Optional[Dict[int, str]] = None,
                    data_regions: Optional[List[Tuple[int, int, int]]] = None,
                    callee_exit_mx: Optional[Dict] = None,
                    callee_exit_mx_modes: Optional[Dict] = None,
                    sibling_entry_pcs: Optional[set] = None,
                     inline_arg_map: Optional[Dict[int, int]] = None,
                     terminal_jsr_sites: Optional[set] = None,
                     noreturn_jsr_sites: Optional[set] = None,
                     brk_rti_sites: Optional[set] = None,
                     stop_on_unknown_callee_exit: bool = False,
                     hle_entry_pcs: Optional[set] = None,
                     live_operand_sites: Optional[set] = None,
                     mod_hook_sites: Optional[set] = None,
                     mod_hook_target_sites: Optional[set] = None,
                     through: frozenset = frozenset(),
                     rts_gotos: Optional[Dict] = None,
                    ) -> FunctionDecodeGraph:
    """Decode a function starting at (bank, start) with entry (m, x) state.

    Worklist over DecodeKey tuples. Each key is decoded at most once;
    same PC with divergent (m, x) produces multiple keys → multiple
    DecodedInsn records.

    `dispatch_helpers`: optional map of {target_addr_24 -> 'short'|'long'}.
    When a JSL/JML hits a target in this map, the bytes immediately AFTER
    the JSL are decoded as a function-pointer TABLE (not as instructions).
    Each table entry is recorded as a successor key (so the dispatched
    handlers get decoded too) and the ORIGINAL JSL is marked with
    `insn.dispatch_entries` for downstream codegen. Decode resumes
    AFTER the table (not at the JSL+length offset). Without this hook,
    SMW's "JSL Foo; .dw target0, target1, ..." pattern at $00:9325 would
    decode the TABLE BYTES as garbage instructions.

    `indirect_call_tables`: optional map of {site_pc24 -> dict} where
    each value is `{'base': int, 'count': int, 'kind': 'short'|'long'}`.
    Authorises a JSR (abs,X) site as a real indirect dispatch. When
    set, the decoder reads `count` table entries at `bank:base`,
    stamps `insn.dispatch_entries`, and adds the entries as decode
    successors so handlers get decoded too. Without an entry, JSR
    (abs,X) is treated as cfg-unauthorised: the insn is placed in the
    graph with no successors (severing fall-through) and recorded in
    graph.suppressed_indirect_calls for the build report. See the
    cfg-required-dispatch-or-kill rule documented on
    SuppressedIndirectCall.

    `sibling_entry_pcs`: optional set of 16-bit PCs in THIS bank that
    are named function entries OTHER than `start`. When a `jump` edge
    crosses end: and lands on a sibling entry, the decoder refuses the
    inline-import — the boundary becomes a tail-call handled by
    emit_function's `_goto_or_return`. Without this gate, the inline-
    cross-fn-blocks model would import the sibling's entire body into
    THIS function's CFG (the Zelda intro-loop root cause 2026-05-17:
    Intro_Init_Continue's BCS to Intro_InitializeMemory_darken at
    $0C:C1F5 inlined darken into Intro_Init_Continue's body, so darken's
    `submodule_index++` ran on a wrong path and submodule oscillated
    0→1→2→0 instead of progressing).

    The PHB/PLB-balanced cross-fn-jump case is preserved because those
    targets are NOT named function entries — the inline-import path
    still applies. Only cfg-named entries get the tail-call routing.
    The same set also ends a JSL/JML dispatch-helper inline table: a
    sibling entry cannot also be table bytes.
    """
    entry_m &= 1
    entry_x &= 1
    entry_key = DecodeKey(addr24(bank, start), entry_m, entry_x)
    graph = FunctionDecodeGraph(entry=entry_key)
    # cfg `mod_hook` sites and their redirect targets (24-bit, mirrors
    # included): value barriers. See docs/MOD_HOOK.md "Analysis".
    mod_hook_sites = frozenset(pc & 0xFFFFFF for pc in (mod_hook_sites or ()))
    mod_hook_target_sites = frozenset(
        pc & 0xFFFFFF for pc in (mod_hook_target_sites or ()))
    hle_entry_pcs = frozenset(
        pc & 0xFFFF for pc in (hle_entry_pcs or ())) - {start & 0xFFFF}

    def _hle_local_goto_entries(entries) -> frozenset:
        # Local computed-goto dispatch targets that name an HLE boundary.
        # The worklist turns those edges into boundary exits, so codegen
        # must emit tail transfers to the stub instead of local gotos.
        return frozenset(
            addr24(bank, e & 0xFFFF) for e in entries
            if e and ((e >> 16) & 0xFF) in (0, bank)
            and (e & 0xFFFF) in hle_entry_pcs)

    # Worklist holds (key, edge_kind, pred_pc). edge_kind is
    # 'entry' for the initial seed, 'jump' for BRA/BRL/JMP-ABS/cond-
    # branch-target, 'fall' for linear next-PC after non-control or
    # JSR/JSL. pred_pc is the predecessor PC (-1 for entry seed).
    #
    # end: gates the boundary CROSSING, not the imported territory:
    # we reject a fall-through edge whose SOURCE is inside [start,end)
    # and whose TARGET is past end:. That stops natural drift of the
    # entry's body into the NEXT cfg function. Inside imported
    # territory (source.pc >= end, reached via prior 'jump'), all
    # successors are decoded — fall-through within an imported routine
    # is part of that routine's lifetime, not a boundary crossing.
    worklist: List = [(entry_key, 'entry', -1)]

    while worklist:
        if len(graph.insns) >= max_insns:
            raise RuntimeError(
                f"v2 decoder exceeded max_insns={max_insns} at "
                f"function ${addr24(bank, start):06X}"
            )
        key, edge_kind, pred_pc = worklist.pop()
        if key in graph.insns:
            continue

        pc = key.pc & 0xFFFF
        # Boundary-crossing fall-through: predecessor was inside the
        # nominal range, and this fall-through would land past end: in
        # the next function's body. Reject — that's exactly what end:
        # was put in cfg to prevent. (Jump targets past end: were
        # already accepted by the same predecessor; this only blocks
        # the unintended drift.)
        if (end is not None
                and pc >= end
                and edge_kind == 'fall'
                and pred_pc >= 0
                and pred_pc < end):
            boundary = ((bank << 16) | (pred_pc & 0xFFFF), key)
            if boundary not in graph.boundary_exits:
                graph.boundary_exits.append(boundary)
            continue
        # A cfg `hle_func` / `hle_spc_upload` PC is replaced by a host
        # implementation: its ROM bytes must never be compiled into another
        # function's body. Every edge into it -- jump, fall-through, local
        # computed goto, from imported territory, inside a caller's explicit
        # end: range, or in a function with an internal stack dispatch -- is
        # a tail transfer to the HLE stub. The sibling gate below is not
        # enough: it covers only jump edges and has range/stack exemptions.
        if (hle_entry_pcs
                and edge_kind != 'entry'
                and pc in hle_entry_pcs):
            boundary = ((bank << 16) | (pred_pc & 0xFFFF), key)
            if boundary not in graph.boundary_exits:
                graph.boundary_exits.append(boundary)
            continue
        # JUMP edge that lands on a named sibling function entry:
        # refuse the inline-import. emit_function's `_goto_or_return`
        # then emits a tail-call to the sibling (recompiler-level fix
        # 2026-05-17, generalised 2026-05-22). Without this, the
        # inline-cross-fn-blocks model would pull the sibling's entire
        # body into THIS function's CFG — root cause of the Zelda intro
        # submodule oscillation (Intro_Init_Continue's BCS to Intro_
        # InitializeMemory_darken inlined darken's submodule_index++),
        # and root cause of MMX TaskDie ($00:80F8) being inlined into
        # every task body's tail (the asm scheduler walk overwrote
        # slot state on every yield).
        #
        # The earlier form gated this on `pc >= end` + `pred_pc < end`,
        # which only matched siblings ABOVE the current function in PC
        # space. MMX's TaskDie sits BELOW its callers ($80F8 < $852C,
        # $B091, $B25B, ...) and slipped through. The address ordering
        # is incidental — if the cfg declares pc as another function's
        # entry, every cross-fn jump to that pc is by definition a
        # tail-call. sibling_entry_pcs already excludes THIS function's
        # own start, so back-edges to entry are unaffected. The PHB/
        # PLB-balanced cross-fn-jump case is unaffected — those targets
        # aren't in `sibling_entry_pcs`.
        # Not while this path holds a PHP the sibling will PLP (Super
        # Metroid QueueSfxN_MaxK -> QueueSfxN_Internal): split there, the
        # sibling pops a P it never pushed. Mirrors the native decoder.
        if (sibling_entry_pcs is not None
                and edge_kind == 'jump'
                and not getattr(graph, 'has_internal_stack_dispatch', False)
                and not key.p_stack
                and pc in sibling_entry_pcs
                and pc not in through):
            boundary = ((bank << 16) | (pred_pc & 0xFFFF), key)
            if boundary not in graph.boundary_exits:
                graph.boundary_exits.append(boundary)
            continue
        from snes65816 import is_rom_address
        if not is_rom_address(bank, pc):
            # Out-of-bank reference; surface upstream by skipping here.
            continue
        if _addr_in_data_regions(data_regions, bank, pc):
            graph.data_region_exec_pcs.add(key.pc & 0xFFFFFF)

        try:
            offset = lorom_offset(bank, pc)
        except AssertionError:
            continue
        if offset >= len(rom) or not is_materialized_rom_address(bank, pc, offset):
            continue

        insn = decode_insn(rom, offset, pc, bank, m=key.m, x=key.x)
        if insn is None:
            # Every opcode is defined; decode_insn refuses only an instruction
            # cut off by the end of the image or running past $FFFF. Like an
            # address outside ROM, it is left to the interpreter.
            continue

        # A conditional branch arm entering authority data at a BRK byte
        # executes it as a software interrupt (the `BPL +; db $00; +:`
        # assertion trap). BRK is a terminator; like a cfg data region reached
        # by control flow it is executed exactly in the interpreter. A call
        # continuation landing on data is the callee's inline arguments, not
        # a reachable BRK, and stays a conflict. Mirrors the native decoder.
        authority_data = _AUTHORITY_DATA.get(bank, b'')
        pred_is_cond_branch = False
        if pred_pc >= 0:
            try:
                pred_offset = lorom_offset(bank, pred_pc & 0xFFFF)
            except AssertionError:
                pred_offset = None
            pred_is_cond_branch = (pred_offset is not None and pred_offset < len(rom)
                                   and rom[pred_offset] in (0x10, 0x30, 0x50, 0x70,
                                                            0x90, 0xB0, 0xD0, 0xF0))
        authority_data_trap = (pred_is_cond_branch and insn.mnem == 'BRK'
                               and pc < len(authority_data)
                               and bool(authority_data[pc]))
        expected = _INSTRUCTION_AUTHORITY.get(key.pc)
        if authority_data_trap:
            graph.data_region_exec_pcs.add(key.pc & 0xFFFFFF)
        elif (any(authority_data[pc:pc+insn.length])
                or (expected is not None and
             (len(expected) != insn.length or rom[offset:offset + insn.length] != expected))
                or any(_INSTRUCTION_AUTHORITY.get(key.pc + n)
                       for n in range(1, insn.length))):
            graph.authority_conflict = True
            continue

        # Stamp entry mode on the Insn so downstream consumers (cfg, IR,
        # codegen) see the entry state without needing the DecodeKey.
        insn.m_flag = key.m
        insn.x_flag = key.x
        insn.data_region_exec = (
            (key.pc & 0xFFFFFF) in graph.data_region_exec_pcs)
        if (terminal_jsr_sites
                and (insn.addr & 0xFFFFFF) in terminal_jsr_sites):
            if not (insn.mnem == 'JSR' and insn.mode != INDIR_X
                    and insn.length == 3):
                raise ValueError(
                    f"terminal_jsr at ${insn.addr & 0xFFFFFF:06X} does not "
                    f"name a direct three-byte JSR (decoded {insn.mnem})")
            insn.terminal_jsr = True
        if (noreturn_jsr_sites
                and (insn.addr & 0xFFFFFF) in noreturn_jsr_sites):
            if not (insn.mnem == 'JSR' and insn.mode != INDIR_X
                    and insn.length == 3):
                raise ValueError(
                    f"noreturn_jsr at ${insn.addr & 0xFFFFFF:06X} does not "
                    f"name a direct three-byte JSR (decoded {insn.mnem})")
            if insn.terminal_jsr:
                raise ValueError(
                    f"JSR at ${insn.addr & 0xFFFFFF:06X} cannot be both "
                    "terminal_jsr and noreturn_jsr")
            insn.noreturn_jsr = True
        if brk_rti_sites and (insn.addr & 0xFFFFFF) in brk_rti_sites:
            from v2.brk_rti import check_brk_rti_site
            check_brk_rti_site(rom, insn.addr)
            insn.brk_rti = True

        # JSL/JML dispatch-table detection: if the call target is a
        # registered dispatch helper, decode the bytes immediately
        # following as the target table and record successors.
        is_jsl_or_jml = (insn.mnem == 'JSL' or
                         (insn.mnem == 'JMP' and insn.length == 4))  # JML
        helper_kind = None
        if dispatch_helpers and is_jsl_or_jml:
            helper_kind = dispatch_helpers.get(insn.operand & 0xFFFFFF)
        if helper_kind is not None:
            entries = []
            entry_size = 3 if helper_kind == 'long' else 2
            tbl_pc = (pc + insn.length) & 0xFFFF
            # A data region beginning exactly at the inline table supplies
            # its byte boundary. An unused slot targeting data inside that
            # boundary is not the end of the table (SMW sprite $36 precedes
            # valid sprites $37..$C8). Keep its index/target, while the normal
            # data-region gate still prevents compiling that target as code.
            table_ends = [e for b, s, e in (data_regions or ())
                          if b == bank and s == tbl_pc and e > s
                          and (e-s) % entry_size == 0]
            table_end = min(table_ends) if table_ends else None
            while len(entries) < 256 and tbl_pc + entry_size - 1 <= 0xFFFF:
                if table_end is not None and tbl_pc + entry_size > table_end:
                    break
                # Bound the table at the next declared function entry: a
                # sibling entry starts the following routine, so its bytes
                # cannot also be table data (SMW ProcessPlayerAnimation
                # `JSL ExecutePtr` at $00C595 has 14 entries; without this
                # bound two more are read from PlayerState0B_RescuedPeach at
                # $C5B5). Mirrors the native analyzer, so analysis and
                # emission agree on the table length.
                if (entries and sibling_entry_pcs is not None
                        and (tbl_pc & 0xFFFF) in sibling_entry_pcs):
                    break
                try:
                    tbl_off = lorom_offset(bank, tbl_pc)
                except AssertionError:
                    break
                if tbl_off + entry_size - 1 >= len(rom):
                    break
                lo = rom[tbl_off]
                hi = rom[tbl_off + 1]
                addr16 = lo | (hi << 8)
                if helper_kind == 'long':
                    eb = rom[tbl_off + 2]
                    if addr16 == 0 and eb == 0:
                        entries.append(0)
                        tbl_pc += entry_size
                        continue
                    # Long-format dispatch tables can target ANY bank —
                    # the whole point of 24-bit entries is cross-bank
                    # dispatch. The earlier `eb != bank` reject was too
                    # strict; it truncated zelda3's Intro_Init_Continue
                    # dispatch table at 8 entries instead of 11
                    # (Intro_LoadTextPointersAndPalettes at $02:8116,
                    # LoadItemGFXIntoWRAM4BPPBuffer at $00:D231,
                    # LoadFollowerGraphics at $00:D423 all rejected).
                    # The intro pipeline would skip these init handlers
                    # — root cause of the Nintendo-jingle endless-loop
                    # (subsubmodule 8/9/10 dispatched to nothing).
                    # Replacement check: accept any valid LoROM bank
                    # ($00-$3F or $80-$FF) with addr16 >= 0x8000. The
                    # `_dispatch_target_is_padding` gate below catches
                    # genuine table-end junk.
                    if addr16 < 0x8000:
                        break
                    is_valid_lorom_bank = (eb < 0x40) or (eb >= 0x80)
                    if not is_valid_lorom_bank:
                        break
                    # Validity gate: stop the table if the entry points
                    # into all-FF or all-00 bytes. See
                    # `_dispatch_target_is_padding` doc.
                    if _dispatch_target_is_padding(rom, eb, addr16):
                        break
                    # cfg `data_region:` gate — explicit ROM fact that
                    # (bank, pc16) range is data. Trumps any addr-range
                    # heuristic since the directive is ground truth.
                    if _addr_in_data_regions(data_regions, eb, addr16):
                        graph.dispatch_targets_suppressed.append(
                            DispatchTargetSuppressed(
                                site_pc24=(bank << 16) | pc,
                                target_pc24=(eb << 16) | addr16,
                                reason='data_region',
                                table_index=len(entries),
                            ))
                        if table_end is None:
                            break
                    full_entry = (eb << 16) | addr16
                else:
                    if addr16 == 0:
                        entries.append(0)
                        tbl_pc += entry_size
                        continue
                    if addr16 < 0x8000:
                        break
                    if _dispatch_target_is_padding(rom, bank, addr16):
                        break
                    if _addr_in_data_regions(data_regions, bank, addr16):
                        graph.dispatch_targets_suppressed.append(
                            DispatchTargetSuppressed(
                                site_pc24=(bank << 16) | pc,
                                target_pc24=(bank << 16) | addr16,
                                reason='data_region',
                                table_index=len(entries),
                            ))
                        if table_end is None:
                            break
                    full_entry = (bank << 16) | addr16
                # NOTE: do NOT bound the entry value by the dispatching
                # function's [start, end) range. The TABLE bytes live in
                # the function's range, but the table ENTRIES point to
                # OTHER handlers (e.g. GameMode00 at \$00:9391, well past
                # the dispatcher's $937D end). v1's recomp.py applied a
                # similar range check ONLY as a fallback when the entry
                # wasn't in `dispatch_known_addrs`; v2 doesn't have that
                # set yet, so any range bound here would terminate the
                # table at zero entries — exactly what was happening to
                # the SMW GameMode dispatch at $00:9325 before this fix.
                entries.append(full_entry if helper_kind == 'long' else addr16)
                tbl_pc += entry_size
            if entries:
                # Stash on the insn for codegen. Don't add dispatch
                # entries as decode successors — they're CROSS-FUNCTION
                # calls (auto-promote will pick them up). The JSL itself
                # is a TERMINATOR (no fall-through past the table because
                # the dispatcher returns to the dispatched handler's
                # caller, not to bytes after the JSL).
                insn.dispatch_entries = entries
                insn.dispatch_kind = helper_kind
                graph.insns[key] = DecodedInsn(key=key, insn=insn, successors=[])
                continue

        # cfg `indirect_dispatch` for JMP / JML indirect — recovers the
        # static target list of an IndirectGoto. Class fix for the
        # "IndirectGoto: dispatch table" stub class (Zelda Module_MainRouting
        # boot blocker + ~50 other sites; SMW 2 sites).
        #
        # Form-handling:
        #   - JMP (abs,X) / JML (abs,X)  — single table at insn.operand,
        #     entry size from JMP/JML width (16 or 24 bit). AUTO-RECOVERED
        #     when no cfg directive exists: walk entries at insn.operand
        #     until one falls outside the bank, points into data_region,
        #     or looks like padding. cfg can override.
        #   - JMP (abs) [opcode 6C]      — single fixed-target indirect
        #     (16-bit). Static recovery needs cfg (no table to walk).
        #   - JML [abs]  [opcode DC]     — single fixed-target indirect
        #     (24-bit). Same caveat as JMP (abs).
        #   - JMP/JML [DP] — DP-built pointer (Module_MainRouting form).
        #     cfg supplies tables: <lo>[,<hi>[,<bank>]] — 1, 2 or 3
        #     parallel byte-tables forming a 16/24-bit pointer per
        #     dispatch index.
        if (insn.mnem in ('JMP', 'JML')
                and insn.mode in (INDIR, INDIR_X)):
            site_pc24 = (bank << 16) | pc
            auth = (indirect_dispatch or {}).get(site_pc24)
            # Auto-recovery for (abs,X) form: walk the table at the
            # operand until invalid. Skipped when cfg already authorised
            # the site (cfg overrides — same count, but explicit beats
            # heuristic).
            if auth is None and insn.mode == INDIR_X:
                recovered = _autorecover_indirect_xtable(rom, bank, insn,
                                                         data_regions,
                                                         func_start=start)
                if recovered:
                    entries, index_bias = recovered
                    auth = {
                        'count': len(entries),
                        'idx_reg': 'X',
                        'table_bases': (),
                        # Preserve tolerated null slots. Re-reading only the
                        # count turned a raw $0000 into bank:$0000.
                        'targets': tuple(entries),
                        'index_bias': index_bias,
                        '_autorecovered': True,
                    }
            # Auto-recovery for (abs) / [abs] DP-built-pointer form:
            # walk back from func start to find LDA <tbl>,<idx> /
            # STA $<dp+k> pairs that compose the dispatch pointer
            # immediately before the JMP/JML. count comes from a
            # walk-until-invalid pass over the recovered tables.
            if auth is None and insn.mode == INDIR:
                # Operand is the abs addr the JMP/JML indirects through.
                # For DP-resident pointer (most common in zelda3), op
                # is < $0100 and we can walk-back to find tables.
                dp_op = insn.operand & 0xFFFF
                if 0x0000 <= dp_op <= 0x00FF:
                    from .pointer_recovery import recover_pointer_targets
                    entries = recover_pointer_targets(
                        rom, graph, key, dp_op, insn.opcode == 0xDC,
                        hook_sites=mod_hook_sites,
                        join_sites=mod_hook_target_sites,
                        target_is_code=lambda target: (
                            (target & 0xFFFF) >= 0x8000
                            and not _addr_in_data_regions(data_regions, target >> 16, target & 0xFFFF)
                            and not _dispatch_target_is_padding(rom, target >> 16, target & 0xFFFF)))
                    if entries:
                        auth = {
                            'count': len(entries), 'idx_reg': 'X',
                            'table_bases': (), 'targets': entries,
                            'pointer_match': True, '_autorecovered': True,
                        }
                if auth is None:
                    entries = _autorecover_local_stride_runway(
                        rom, bank, start, pc, insn,
                        end=end, data_regions=data_regions,
                        barrier_sites=mod_hook_sites | mod_hook_target_sites)
                    if entries:
                        auth = {
                            'count': len(entries),
                            'idx_reg': 'X',
                            'table_bases': (insn.operand & 0xFFFF,),
                            'targets': tuple(e & 0xFFFF for e in entries),
                            'local_goto': True,
                            '_autorecovered': True,
                        }
            # Static single-target form: `JMP ($<abs>)` / `JML [$<abs>]`
            # where <abs> is in ROM range ($8000+). The pointer lives
            # directly in ROM at (bank, abs) — read it once at decode
            # time and treat the site as a 1-entry dispatch. Equivalent
            # to a plain JMP to the read target, but produced as a
            # dispatch so the same emit path applies.
            if (auth is None and insn.mode == INDIR
                    and (insn.operand & 0xFFFF) >= 0x8000):
                tbl_pc = insn.operand & 0xFFFF
                entry_size = 3 if _dispatch_kind(insn) == 'long' else 2
                try:
                    tbl_off = lorom_offset(bank, tbl_pc)
                    rom_ok = tbl_off + entry_size - 1 < len(rom)
                except AssertionError:
                    rom_ok = False
                if rom_ok:
                    tgt_lo = rom[tbl_off]
                    tgt_hi = rom[tbl_off + 1]
                    tgt16 = tgt_lo | (tgt_hi << 8)
                    tgt_bank = rom[tbl_off + 2] if entry_size == 3 else bank
                    if (tgt16 >= 0x8000
                            and not _addr_in_data_regions(
                                data_regions, tgt_bank, tgt16)
                            and not _dispatch_target_is_padding(
                                rom, tgt_bank, tgt16)):
                        auth = {
                            'count': 1,
                            # Index isn't really used (count=1), but the
                            # emit path requires X or Y. X is harmless;
                            # the runtime branch is `if (idx >= 1) trap;
                            # switch (0)`, which collapses to the call.
                            'idx_reg': 'X',
                            'table_bases': (tbl_pc,),
                            '_autorecovered': True,
                            '_single_target': True,
                        }
            if auth is not None:
                _reject_unimplemented_pointer_mode(
                    auth, site_pc24, insn, 'JMP/JML indirect')
                entries = _resolve_indirect_dispatch_targets(
                    rom, bank, insn, auth)
                if entries is not None:
                    is_ptr_call = bool(auth.get('ptr_call'))
                    is_pointer_match = bool(auth.get('pointer_match'))
                    is_local_goto = bool(auth.get('local_goto'))
                    insn.dispatch_entries = entries
                    insn.dispatch_kind = _dispatch_kind(
                        insn, auth.get('table_bases', ()))
                    insn.dispatch_idx_reg = auth['idx_reg']
                    # Byte distance from the operand to entry 0 (see
                    # `_autorecover_indirect_xtable`). codegen subtracts it
                    # before dividing by the entry size.
                    insn.dispatch_index_bias = int(auth.get('index_bias', 0) or 0)
                    insn.dispatch_local_goto = is_local_goto
                    if is_local_goto:
                        insn.dispatch_hle_tail_entries = (
                            _hle_local_goto_entries(entries))
                    insn.dispatch_pointer_match = is_pointer_match
                    insn.dispatch_popped_call_frame = bool(
                        auth.get('popped_call_frame'))
                    if is_pointer_match:
                        # Match the loaded runtime pointer against an explicit
                        # decomp-enumerated target universe. For (abs,X), the
                        # emitter includes the live X offset in the pointer
                        # read; for [abs], it reads the full 24-bit value.
                        insn.dispatch_table_bases = (insn.operand & 0xFFFF,)
                        insn.dispatch_call = is_ptr_call
                    elif is_ptr_call:
                        # Value-matched switch on the pointer loaded from the
                        # operand address (codegen INDIR path keys on a single
                        # table_base to read `cpu_read16(PB, operand)`).
                        insn.dispatch_table_bases = (insn.operand & 0xFFFF,)
                        insn.dispatch_call = True
                    elif is_local_goto:
                        # Value-matched switch on the computed pointer, but
                        # targets are labels inside this generated function.
                        insn.dispatch_table_bases = (insn.operand & 0xFFFF,)
                    else:
                        insn.dispatch_table_bases = tuple(auth.get('table_bases', ()) or ())
                    if is_ptr_call:
                        # The emitted dynamic call executes after an explicit
                        # PEA return frame (plus PHK for the long form). Its
                        # handler's RTS/RTL consumes that frame before the
                        # decoded continuation resumes.
                        # Opcode $DC is represented by the shared decoder as
                        # mnemonic JMP plus a long-indirect addressing mode,
                        # not as mnemonic JML.  Key the frame size off the
                        # already-resolved dispatch width so PHK+PEA+JML
                        # consumes all three synthetic return bytes.
                        configured_frame_size = auth.get('frame_size')
                        insn.dispatch_configured_stack_bytes = (
                            configured_frame_size or 0)
                        insn.dispatch_consumed_stack_bytes = (
                            configured_frame_size or
                            (3 if insn.dispatch_kind == 'long' else 2))
                    # Register each in-bank target as a decode successor
                    # so reach-analysis + auto-promote pick up the handlers.
                    extra_succs = []
                    site_m = insn.m_flag & 1
                    site_x = insn.x_flag & 1
                    for e in entries:
                        if e is None or e == 0:
                            continue
                        eb = (e >> 16) & 0xFF
                        e16 = e & 0xFFFF
                        if eb == bank and 0x8000 <= e16 <= 0xFFFF:
                            extra_succs.append(
                                (DecodeKey(addr24(eb, e16), site_m, site_x, ()),
                                 'jump'))
                    # JMP/JML indirect is normally a TERMINATOR (no
                    # fall-through). The pointer-sourced CALL form (PEA <ret>;
                    # JMP (ptr)) is non-terminal: the dispatched handler RTSes
                    # to the PEA'd return, resuming the next sequential block —
                    # so add it as a fall-through successor.
                    succ = [k for (k, _) in extra_succs]
                    decode_succs = list(extra_succs)
                    if is_ptr_call:
                        nxt = auth.get('return_pc')
                        if nxt is None:
                            nxt = _pea_ptrcall_return_pc(
                                rom, bank, pc, (pc + insn.length) & 0xFFFF)
                        nxt &= 0xFFFF
                        insn.dispatch_return_pc = nxt
                        return_modes = set()
                        missing_targets = []
                        for entry in entries:
                            if not entry:
                                continue
                            target = (entry & 0xFFFFFF
                                      if insn.dispatch_kind == 'long'
                                      else addr24(bank, entry & 0xFFFF))
                            modes = _lookup_exit_mx_mode_set(
                                callee_exit_mx, callee_exit_mx_modes,
                                target, site_m, site_x)
                            if modes is None:
                                missing_targets.append(target)
                            else:
                                return_modes.update(modes)
                        if missing_targets and stop_on_unknown_callee_exit:
                            for target in missing_targets:
                                item = (insn.addr & 0xFFFFFF, target, site_m, site_x)
                                if item not in graph.unknown_callee_exit_sites:
                                    graph.unknown_callee_exit_sites.append(item)
                            succ = []
                        else:
                            if missing_targets or not return_modes:
                                return_modes.add((site_m, site_x))
                            succ = [DecodeKey(addr24(bank, nxt), m, x, key.p_stack)
                                    for m, x in sorted(return_modes)]
                        # Candidate handlers are cross-function call demands,
                        # not CFG successors of the enclosing caller. Decode
                        # only the PEA-selected continuation here; otherwise
                        # every explicit pointer target is inlined and also
                        # mis-recorded as a boundary tail exit.
                        decode_succs = [(next_key, 'fall') for next_key in succ]
                    graph.insns[key] = DecodedInsn(key=key, insn=insn,
                                                   successors=succ)
                    for s, sk in decode_succs:
                        if s not in graph.insns:
                            worklist.append((s, sk, pc))
                    continue

        # Indirect JMP / JML reached here ⇒ no cfg authorisation. Record
        # as unresolved (v2_regen hard-fails on any). The insn stays in
        # the graph with no successors so predecessors' edges still
        # resolve — same shape as suppressed JSR (abs,X).
        #
        # Exception: cfg `hle_dispatch <pc16> <c_helper>` claims the site
        # for a host-side dispatcher. Treat as terminal (same shape, no
        # successors) but DO NOT record as unresolved — emit_function
        # will emit a tail-call to the helper from every caller-body
        # that inlined this dispatch.
        if (insn.mnem in ('JMP', 'JML')
                and insn.mode in (INDIR, INDIR_X)):
            if hle_dispatch and (pc & 0xFFFF) in hle_dispatch:
                helper = hle_dispatch[pc & 0xFFFF]
                # Reserved balanced-interpreter sites may use either hardware
                # dynamic-call idiom:
                #   PEA <ret-1>; JMP (ptr)       (2-byte RTS frame)
                #   PHK; PEA <ret-1>; JML [ptr] (3-byte RTL frame)
                # The dynamic callee consumes the already-pushed frame and
                # compiled execution resumes at the PEA destination.
                pushed_call_size = 0
                if helper == '__balanced_interp__' and rom is not None:
                    try:
                        pea = lorom_offset(bank, (pc - 3) & 0xFFFF)
                        if (pea + 2 < len(rom) and rom[pea] == 0xF4):
                            pushed_call_size = 2
                            try:
                                phk = lorom_offset(bank, (pc - 4) & 0xFFFF)
                                if phk < len(rom) and rom[phk] == 0x4B:
                                    pushed_call_size = 3
                            except AssertionError:
                                pass
                    except AssertionError:
                        pushed_call_size = 0
                if pushed_call_size:
                    site_m = insn.m_flag & 1
                    site_x = insn.x_flag & 1
                    nxt = _pea_ptrcall_return_pc(
                        rom, bank, pc, (pc + insn.length) & 0xFFFF)
                    nxt_key = DecodeKey(addr24(bank, nxt), site_m, site_x, key.p_stack)
                    insn.dispatch_pushed_call = True
                    insn.dispatch_pushed_call_frame_size = pushed_call_size
                    insn.dispatch_consumed_stack_bytes = pushed_call_size
                    insn.dispatch_return_pc = nxt
                    insn.dispatch_return_m = site_m
                    insn.dispatch_return_x = site_x
                    graph.insns[key] = DecodedInsn(
                        key=key, insn=insn, successors=[nxt_key])
                    if nxt_key not in graph.insns:
                        worklist.append((nxt_key, 'fall', pc))
                else:
                    graph.insns[key] = DecodedInsn(
                        key=key, insn=insn, successors=[])
                continue
            graph.insns[key] = DecodedInsn(key=key, insn=insn, successors=[])
            graph.unresolved_indirects.append(UnresolvedIndirect(
                site_pc24=(bank << 16) | pc,
                mnem=insn.mnem,
                mode=insn.mode,
                operand=insn.operand & 0xFFFFFF,
                function_entry_pc24=addr24(bank, start),
                entry_m=key.m,
                entry_x=key.x,
            ))
            continue

        # cfg `indirect_dispatch` for RTS-stack dispatchers. Some 65816
        # code computes an index, loads a 16-bit handler address from a
        # ROM table, decrements it, PHA's it, then SEP #$30 + RTS. The
        # RTS adds one to the pulled address, so this is a tail-call
        # through the table rather than an ordinary stack push. When cfg
        # authorises the PHA site, stamp the PHA as a terminal dispatch
        # so emit_function replaces the literal push with a switch and
        # does not leak the synthetic return address onto the simulated
        # SNES stack.
        # A TCS that reloads S from a cfg `longjmp_slot` (LDA abs slot;
        # TCS) leaves for the enclosing frame that saved it, unless the
        # dataflow proves this function saved it (_longjmp_restore_keys).
        if (insn.mnem == 'TCS' and (key.m & 1) == 0 and pc >= 3
                and _ACTIVE_LONGJMP_SLOTS):
            try:
                lda_off = lorom_offset(bank, pc - 3)
            except AssertionError:
                lda_off = None
            if (lda_off is not None and lda_off + 3 <= len(rom)
                    and rom[lda_off] == 0xAD):
                slot = rom[lda_off + 1] | (rom[lda_off + 2] << 8)
                insn.longjmp_restore = slot in _ACTIVE_LONGJMP_SLOTS
        if insn.mnem == 'PHA':
            site_pc24 = (bank << 16) | pc
            auth = (indirect_dispatch or {}).get(site_pc24)
            if auth is not None and auth.get('rts_stack'):
                # An `rtsstack` PHA is not a dispatcher: it only names the
                # values it pushes (each a continuation minus one), which
                # the pushed-word solver reads to turn the RTS that pops
                # them into a local goto.
                insn.rts_push_targets = tuple(auth.get('targets') or ())
            elif auth is not None:
                entries = _resolve_indirect_dispatch_targets(
                    rom, bank, insn, auth)
                if entries is not None:
                    insn.dispatch_entries = entries
                    insn.dispatch_kind = _dispatch_kind(
                        insn, auth.get('table_bases', ()))
                    insn.dispatch_idx_reg = auth['idx_reg']
                    insn.dispatch_table_bases = tuple(auth.get('table_bases', ()) or ())
                    insn.dispatch_terminal = True
                    labeled_succ = []
                    for e in entries:
                        if e is None or e == 0:
                            continue
                        eb = (e >> 16) & 0xFF
                        e16 = e & 0xFFFF
                        if eb == bank and 0x8000 <= e16 <= 0xFFFF:
                            labeled_succ.append(
                                (DecodeKey(addr24(eb, e16), 1, 1, ()),
                                 'jump'))
                    succ = [k for (k, _) in labeled_succ]
                    graph.insns[key] = DecodedInsn(key=key, insn=insn,
                                                   successors=succ)
                    for s, sk in labeled_succ:
                        if s not in graph.insns:
                            worklist.append((s, sk, pc))
                    continue

        # RTS that pops a word this function pushed (see
        # _decode_function_uncached): a value-matched local goto to popped+1.
        # Widths and the PHP stack carry over unchanged; the two popped bytes
        # leave the local frame. Mirrors the RTS branch in decoder.rs.
        if insn.mnem == 'RTS' and rts_gotos and key in rts_gotos:
            targets = list(rts_gotos[key])
            insn.dispatch_entries = targets
            insn.dispatch_kind = 'short'
            insn.dispatch_idx_reg = 'X'  # unused by value dispatch
            insn.dispatch_table_bases = ()
            insn.dispatch_terminal = True
            insn.dispatch_local_goto = True
            insn.dispatch_rts_pop = True
            insn.dispatch_hle_tail_entries = _hle_local_goto_entries(targets)
            insn.dispatch_forced_m = key.m & 1
            insn.dispatch_forced_x = key.x & 1
            succ = [DecodeKey(t, key.m, key.x, key.p_stack) for t in targets]
            graph.insns[key] = DecodedInsn(key=key, insn=insn, successors=succ)
            for s_key in succ:
                if s_key not in graph.insns:
                    worklist.append((s_key, 'dispatch', pc))
            continue

        # Explicit PEI;RTS internal computed transfer. DKC2's decompressor
        # stores a return-address-minus-one in DP, PEI pushes it, and the next
        # RTS consumes that synthetic frame to jump into one of a finite set
        # of command handlers. Model the pair as a same-function goto: no
        # architectural local-stack delta remains after the transfer, and the
        # live M/X state is unchanged by the transfer itself.
        if insn.mnem == 'PEI':
            site_pc24 = (bank << 16) | pc
            site_m = insn.m_flag & 1
            site_x = insn.x_flag & 1
            auth = (indirect_dispatch or {}).get(site_pc24)
            if auth is not None and auth.get('rts_stack'):
                entries = _resolve_indirect_dispatch_targets(
                    rom, bank, insn, auth)
                if entries is not None:
                    insn.dispatch_entries = entries
                    insn.dispatch_kind = 'short'
                    insn.dispatch_idx_reg = 'X'  # unused by value dispatch
                    insn.dispatch_table_bases = ()
                    insn.dispatch_terminal = True
                    insn.dispatch_local_goto = True
                    insn.dispatch_hle_tail_entries = (
                        _hle_local_goto_entries(entries))
                    insn.dispatch_stack_pointer = True
                    insn.dispatch_forced_m = site_m
                    insn.dispatch_forced_x = site_x
                    graph.has_internal_stack_dispatch = True
                    labeled_succ = []
                    for e in entries:
                        if e is None or e == 0:
                            continue
                        eb = (e >> 16) & 0xFF
                        e16 = e & 0xFFFF
                        if eb == bank and 0x8000 <= e16 <= 0xFFFF:
                            labeled_succ.append(
                                (DecodeKey(addr24(eb, e16), site_m, site_x, ()),
                                 'dispatch'))
                    graph.insns[key] = DecodedInsn(
                        key=key, insn=insn,
                        successors=[k for k, _ in labeled_succ])
                    for s, sk in labeled_succ:
                        if s not in graph.insns:
                            worklist.append((s, sk, pc))
                    continue

        # cfg-required-dispatch-or-kill for JSR (abs,X). See class
        # SuppressedIndirectCall above and the regression test at
        # tests/v2/test_decoder_smc_phantom_suppression.py.
        if insn.mnem == 'JSR' and insn.mode == INDIR_X:
            site_pc24 = (bank << 16) | pc
            # Prefer the unified `indirect_dispatch` directive (new path,
            # 2026-05-17 class fix). Fall back to the legacy
            # `indirect_call_table` map for compat. If the unified
            # directive matches, recover targets through the same helper
            # the JMP path uses — keeps semantics symmetric.
            ud_auth = (indirect_dispatch or {}).get(site_pc24)
            # 2026-05-18 class fix: auto-recover same-bank JSR (abs,X)
            # dispatch tables when cfg has no authorisation. Mirrors the
            # JMP (abs,X) auto-recovery flow above — walks the table at
            # the operand until the first invalid entry, applies the
            # same structural gating (in-bank PC range, data_region
            # check, padding check, null-pair stop). Closes the
            # `Call indirect SUPPRESSED` stub class without per-site
            # cfg `indirect_dispatch` declarations. cfg still wins when
            # present (explicit beats heuristic).
            if ud_auth is None:
                recovered = _autorecover_indirect_xtable(rom, bank, insn,
                                                         data_regions,
                                                         func_start=start)
                if recovered:
                    entries, index_bias = recovered
                    ud_auth = {
                        'count': len(entries),
                        'idx_reg': 'X',
                        'table_bases': (),
                        # Preserve tolerated null slots. Re-reading only the
                        # count turned a raw $0000 into bank:$0000.
                        'targets': tuple(entries),
                        'index_bias': index_bias,
                        '_autorecovered': True,
                    }
            if ud_auth is not None:
                entries = _resolve_indirect_dispatch_targets(
                    rom, bank, insn, ud_auth)
                if entries is not None:
                    is_ptr_call = bool(ud_auth.get('ptr_call'))
                    kind = _dispatch_kind(
                        insn, ud_auth.get('table_bases', ()))
                    insn.dispatch_entries = entries
                    insn.dispatch_kind = kind
                    insn.dispatch_idx_reg = ud_auth['idx_reg']
                    insn.dispatch_index_bias = int(
                        ud_auth.get('index_bias', 0) or 0)
                    # JSR (abs,X) is always a call dispatch. Candidate
                    # handlers are separate functions/demands; they are not
                    # jump successors inside the caller's CFG.
                    insn.dispatch_call = True
                    if is_ptr_call:
                        # Explicit target-list JSR (abs,X): X points at a
                        # runtime descriptor/pointer, not a contiguous ROM
                        # dispatch table. Codegen must switch on the loaded
                        # pointer value rather than X / entry_size.
                        insn.dispatch_table_bases = (insn.operand & 0xFFFF,)
                        insn.dispatch_pointer_match = True
                    else:
                        insn.dispatch_table_bases = tuple(ud_auth.get('table_bases', ()) or ())
                    site_m = insn.m_flag & 1
                    site_x = insn.x_flag & 1
                    return_pc = (pc + insn.length) & 0xFFFF
                    return_modes = set()
                    missing_targets = []
                    for e in entries:
                        if e is None or e == 0:
                            continue
                        if kind == 'long':
                            target_pc24 = e & 0xFFFFFF
                        else:
                            target_pc24 = addr24(bank, e & 0xFFFF)
                        handler_modes = _lookup_exit_mx_mode_set(
                            callee_exit_mx, callee_exit_mx_modes,
                            target_pc24, site_m, site_x)
                        if handler_modes is None:
                            missing_targets.append(target_pc24)
                        else:
                            return_modes.update(handler_modes)
                    if missing_targets and stop_on_unknown_callee_exit:
                        for target_pc24 in missing_targets:
                            item = (insn.addr & 0xFFFFFF, target_pc24,
                                    site_m, site_x)
                            if item not in graph.unknown_callee_exit_sites:
                                graph.unknown_callee_exit_sites.append(item)
                        labeled_succ = []
                    else:
                        if missing_targets or not return_modes:
                            # Proof-probe mode only: preserve the site widths.
                            return_modes.add((site_m, site_x))
                        labeled_succ = [
                            (DecodeKey(addr24(bank, return_pc), em & 1, ex & 1,
                                       key.p_stack), 'fall')
                            for em, ex in sorted(return_modes)
                        ]
                    succ = [k for (k, _) in labeled_succ]
                    graph.insns[key] = DecodedInsn(key=key, insn=insn,
                                                   successors=succ)
                    for s, sk in labeled_succ:
                        if s not in graph.insns:
                            worklist.append((s, sk, pc))
                    continue
            auth = (indirect_call_tables or {}).get(site_pc24)
            if auth is not None:
                # AUTHORISED: read the static dispatch table from
                # `bank:base`, register entries as decode successors,
                # stamp `insn.dispatch_entries` for codegen.
                base = int(auth['base']) & 0xFFFF
                count = int(auth['count'])
                kind = auth.get('kind', 'short')
                entry_size = 3 if kind == 'long' else 2
                entries = []
                tbl_pc = base
                for _i in range(count):
                    if tbl_pc + entry_size - 1 > 0xFFFF:
                        break
                    try:
                        tbl_off = lorom_offset(bank, tbl_pc)
                    except AssertionError:
                        break
                    if tbl_off + entry_size - 1 >= len(rom):
                        break
                    addr16 = rom[tbl_off] | (rom[tbl_off + 1] << 8)
                    if kind == 'long':
                        eb = rom[tbl_off + 2]
                        entries.append((eb << 16) | addr16)
                    else:
                        entries.append(addr16)
                    tbl_pc += entry_size
                insn.dispatch_entries = entries
                insn.dispatch_kind = kind
                # Fall-through edge IS preserved for an authorised JSR
                # (the call returns to the next insn, like any JSR).
                # Table entries are added as decode successors (jump
                # edges) so handlers get auto-promoted.
                labeled_succ = _labeled_successors(
                    insn, key, bank,
                    callee_exit_mx=callee_exit_mx,
                    callee_exit_mx_modes=callee_exit_mx_modes,
                    rom=rom, inline_arg_map=inline_arg_map,
                    stop_on_unknown_callee_exit=(
                        stop_on_unknown_callee_exit),
                    unknown_callee_exit_sites=(
                        graph.unknown_callee_exit_sites))
                # Append jump-kind edges to the in-bank handlers. Each
                # dispatch target enters as its own function — empty
                # p_stack, not the caller's.
                site_m = insn.m_flag & 1
                site_x = insn.x_flag & 1
                for e in entries:
                    e16 = e & 0xFFFF
                    eb = (e >> 16) & 0xFF if kind == 'long' else bank
                    if eb == bank and 0x8000 <= e16 <= 0xFFFF:
                        labeled_succ.append(
                            (DecodeKey(addr24(eb, e16), site_m, site_x, ()), 'jump')
                        )
                succ = [k for (k, _) in labeled_succ]
                graph.insns[key] = DecodedInsn(key=key, insn=insn, successors=succ)
                for s, sk in labeled_succ:
                    if s not in graph.insns:
                        worklist.append((s, sk, pc))
                continue
            # Runtime-pointer dispatch recovery (2026-06-21): a reachable
            # JSR (abs,X) whose pointer-table base is in WRAM/DP/low-RAM
            # ($0000-$1FFF) is a genuine per-object runtime function-pointer
            # dispatch — SM's enemy/PLM/eproj instruction-list interpreters
            # call `JSR ($0FA8/$0FAE/$0FB0/$0FB2,X)` where $0FAx holds a
            # per-object handler pointer written at runtime. The target is a
            # WRAM value, so it CANNOT be statically enumerated (the
            # `indirect_dispatch ... ptrcall targets:` form does not apply).
            # Route it through the runtime dispatcher (cpu_dispatch_call_pc):
            # read the pointer + dispatch the live (m,x) variant at run time,
            # AOT body if present else interpreter tier. The fall-through IS
            # preserved (a JSR returns to the next instruction).
            #
            # Phantom JSR (abs,X) decoded from garbage past an RTS have
            # ROM-range operands (>= $2000 — e.g. the $EA1D phantom pinned by
            # test_decoder_smc_phantom_suppression), so they stay SUPPRESSED
            # below. A WRAM-range operand is the discriminator: a function-
            # pointer table never lives in PPU/APU registers ($2000-$5FFF)
            # or ROM ($8000+); it lives in WRAM.
            if (insn.operand & 0xFFFF) < 0x2000:
                insn.dispatch_runtime = True
                insn.dispatch_idx_reg = 'X'
                labeled_succ = _labeled_successors(
                    insn, key, bank,
                    callee_exit_mx=callee_exit_mx,
                    callee_exit_mx_modes=callee_exit_mx_modes,
                    rom=rom, inline_arg_map=inline_arg_map,
                    stop_on_unknown_callee_exit=(
                        stop_on_unknown_callee_exit),
                    unknown_callee_exit_sites=(
                        graph.unknown_callee_exit_sites))
                succ = [k for (k, _) in labeled_succ]
                graph.insns[key] = DecodedInsn(key=key, insn=insn,
                                               successors=succ)
                for s, sk in labeled_succ:
                    if s not in graph.insns:
                        worklist.append((s, sk, pc))
                continue
            # UNAUTHORISED: drop fall-through; record for build report.
            # The insn lives in the graph (so predecessors' successor
            # edges still resolve) but with no outgoing successors.
            graph.insns[key] = DecodedInsn(key=key, insn=insn, successors=[])
            graph.suppressed_indirect_calls.append(SuppressedIndirectCall(
                site_pc24=site_pc24,
                table_base=insn.operand & 0xFFFF,
                function_entry_pc24=addr24(bank, start),
                entry_m=key.m,
                entry_x=key.x,
            ))
            continue

        labeled_succ = _labeled_successors(
            insn, key, bank,
            callee_exit_mx=callee_exit_mx,
            callee_exit_mx_modes=callee_exit_mx_modes,
            rom=rom, inline_arg_map=inline_arg_map,
            stop_on_unknown_callee_exit=stop_on_unknown_callee_exit,
            unknown_callee_exit_sites=graph.unknown_callee_exit_sites)
        succ = [k for (k, _) in labeled_succ]
        graph.insns[key] = DecodedInsn(key=key, insn=insn, successors=succ)

        for s, sk in labeled_succ:
            if s not in graph.insns:
                worklist.append((s, sk, pc))

    # PHP/PLP tracking causes the decoder to produce multiple DecodeKey
    # variants at the same (pc, m, x) when different p_stack histories
    # reach the same PC. The downstream IR + codegen identify blocks by
    # (pc, m, x) only (see emit_function._label_for), so multiple keys
    # at the same (pc, m, x) collide at C-label emission. Merge those
    # duplicates here: keep ONE representative DecodedInsn per (pc, m,
    # x), with the union of successors. Successor keys themselves are
    # remapped to the canonical key at each (pc, m, x).
    #
    # The merge preserves PHP/PLP correctness for the common case (one
    # bracket → one p_stack value reaches each PC) and degrades
    # gracefully for nested PHP/PLP (multiple variants at PLP produce
    # multiple successor (m, x) — the codegen emits each as a separate
    # downstream block).
    _dedupe_by_pcmx(graph)

    # Constant-Z branch fold + reachability prune. Runs once after the
    # worklist drains so predecessor counts are stable. See
    # `_apply_constant_z_fold` for the narrow scope.
    barrier_sites = mod_hook_sites | mod_hook_target_sites
    _apply_constant_z_fold(graph, live_operand_sites, barrier_sites)
    graph.mod_hook_barrier = any(
        (k.pc & 0xFFFFFF) in barrier_sites for k in graph.insns)

    return graph


def _dedupe_by_pcmx(graph: 'FunctionDecodeGraph') -> None:
    """Collapse DecodeKeys at the same (pc, m, x) — different p_stack —
    into one canonical key. Used by `decode_function` post-pass.

    Without dedupe, the gen-time _label_for(key) — which only uses
    (pc, m, x) — produces duplicate C labels when multiple p_stack
    histories reach the same PC + (m, x). The C compiler rejects with
    `error C2045: 'L_xxxx_MyXz': label redefined`.

    The merge keeps ONE DecodedInsn per (pc, m, x). Successors from
    all merged variants are unioned and themselves remapped to canonical
    keys.
    """
    canonical: Dict[Tuple[int, int, int], DecodeKey] = {}
    remap: Dict[DecodeKey, DecodeKey] = {}

    # Pass 1: pick canonical key per (pc, m, x). First-encountered wins.
    for key in graph.insns:
        pcmx = (key.pc, key.m, key.x)
        if pcmx not in canonical:
            canonical[pcmx] = key
        remap[key] = canonical[pcmx]

    # Pass 2: rebuild graph.insns with canonical keys + merged successors.
    #
    # IMPORTANT: deduplicate successors only ACROSS different DecodedInsn
    # variants at the same (pc, m, x), NOT within a single variant's
    # successors list. _labeled_successors emits (fall, jump) pairs for
    # conditional branches; when fall and jump point at the same target
    # (e.g. BRA offset 0), the duplicate must be preserved so that
    # downstream passes seeing `len(successors) == 2` (like the
    # constant-Z fold) still recognise the conditional shape.
    merged: Dict[DecodeKey, DecodedInsn] = {}
    seen_succ_per_canonical: Dict[DecodeKey, set] = {}
    for key, di in graph.insns.items():
        ck = remap[key]
        if ck not in merged:
            # First variant we see for this canonical key: take its
            # successors verbatim (duplicates intact), starting fresh.
            remapped_first = [remap.get(s, s) for s in di.successors]
            merged[ck] = DecodedInsn(key=ck, insn=di.insn,
                                     successors=remapped_first)
            seen_succ_per_canonical[ck] = set(remapped_first)
            continue
        # Subsequent variants at the same canonical (pc, m, x): append
        # only successors not already present in the merged successor
        # set. (We only see additional successors from variants reaching
        # this PC under a different p_stack — the per-variant successor
        # set was constructed by _labeled_successors already with the
        # right (fall, jump) duplication rules.)
        for s in di.successors:
            ms = remap.get(s, s)
            if ms not in seen_succ_per_canonical[ck]:
                merged[ck].successors.append(ms)
                seen_succ_per_canonical[ck].add(ms)

    graph.insns = merged

    # Remap the entry key in case the entry itself had a non-canonical
    # variant (unusual but possible if the entry has nonempty p_stack).
    if graph.entry in remap:
        graph.entry = remap[graph.entry]


def _direct_tail_exit_keys(graph: 'FunctionDecodeGraph',
                           decoded: 'DecodedInsn') -> List[Tuple[int, int, int]]:
    """Return exact entry keys reached by a direct tail transfer.

    A cfg sibling boundary deliberately leaves the successor outside this
    graph. Its callee exit is therefore also this function's exit. Long JMP
    has no decoder successor, so derive that target from its operand.
    """
    ins = decoded.insn
    if ins.mnem not in ('JMP', 'BRA', 'BRL'):
        return []
    outside = [
        (successor.pc & 0xFFFFFF, successor.m & 1, successor.x & 1)
        for successor in decoded.successors
        if successor not in graph.insns
    ]
    if outside:
        return outside
    if (ins.mnem == 'JMP' and ins.length == 4
            and not getattr(ins, 'dispatch_entries', None)):
        return [(ins.operand & 0xFFFFFF,
                 ins.m_flag & 1, ins.x_flag & 1)]
    return []


def _lookup_exit_mx(callee_exit_mx: Optional[Dict],
                    pc24: int, m: int, x: int):
    if callee_exit_mx is None:
        return None
    hit = callee_exit_mx.get((pc24 & 0xFFFFFF, m & 1, x & 1))
    if hit is None:
        bank = (pc24 >> 16) & 0xFF
        if rom_bank_mirror(bank) is not None:
            hit = callee_exit_mx.get(
                ((pc24 ^ 0x800000) & 0xFFFFFF, m & 1, x & 1))
    return hit


def _lookup_exit_mx_mode_set(callee_exit_mx: Optional[Dict],
                             callee_exit_mx_modes: Optional[Dict],
                             pc24: int, m: int, x: int):
    """Resolve a callee's proven exit states as a set, or None.

    An exact fact yields a one-element set; a proven multi-mode set is
    returned as-is. Exact facts win when both exist (they should never
    coexist, but the precedence keeps this total).
    """
    exact = _lookup_exit_mx(callee_exit_mx, pc24, m, x)
    if exact is not None and exact[0] is not None and exact[1] is not None:
        return {(exact[0] & 1, exact[1] & 1)}
    mode_set = _lookup_exit_mx(callee_exit_mx_modes, pc24, m, x)
    if mode_set is not None:
        return {(em & 1, ex & 1) for em, ex in mode_set}
    return None


def _return_stack_delta_states(
    graph: 'FunctionDecodeGraph',
) -> Dict[int, Set[Optional[int]]]:
    """Return local stack deltas reaching each RTS/RTL/RTI site."""
    return _stack_delta_dataflow(graph)[1]


def _stack_delta_dataflow(
    graph: 'FunctionDecodeGraph',
) -> Tuple[Dict[DecodeKey, Set[Optional[int]]], Dict[int, Set[Optional[int]]]]:
    """Per-key local stack deltas after each non-return instruction executes
    (what its successors receive), and the deltas reaching each return.

    v2 represents architectural call frames separately, so ordinary
    JSR/JSL/RTS/RTL contribute zero here.  Explicit guest pushes and pulls do
    contribute.  A return reached below the function-entry stack watermark is
    therefore an internal computed transfer (DKC2's PHB;PHY;PEI;RTS
    decompressor dispatcher is the canonical case), not evidence for the
    function's architectural exit M/X state.

    ``None`` denotes an indeterminate height after TCS/TXS.  Deltas are
    clamped to keep malformed push loops finite while preserving realistic
    local frames.

    A mid-function ``TSC; STA slot ... LDA slot; TCS`` puts S back where it
    was saved, so the TCS sets the local height to the saved height. That
    holds only when the dataflow proves a single saved height and that DB (or
    D) is unchanged between save and restore; see _proven_stack_restores.
    Mirrors stack_delta_dataflow in decoder.rs.
    """
    return _proven_stack_restores(graph)[1]


def _local_stack_delta(ins) -> Optional[int]:
    """Local guest-stack height change of one decoded instruction; ``None``
    for an S rewrite the dataflow cannot follow (TCS/TXS)."""
    mnem = ins.mnem
    if getattr(ins, 'dispatch_rts_pop', False):
        # The RTS goto pops the pushed continuation word.
        return -2
    consumed = int(getattr(ins, 'dispatch_consumed_stack_bytes', 0) or 0)
    if consumed:
        return -consumed
    if (mnem == 'PEI'
            and getattr(ins, 'dispatch_stack_pointer', False)):
        # The authorized PEI is fused with its immediately following RTS;
        # the synthetic two-byte frame is consumed by that transfer.
        return 0
    if (mnem == 'PHA' and getattr(ins, 'dispatch_terminal', False)
            and getattr(ins, 'dispatch_entries', None) is not None):
        # PHA; SEP #$30; RTS is fused into the handler transfer. Its
        # synthetic frame has been consumed before every successor.
        return 0
    if mnem in ('PEA', 'PEI', 'PER', 'PHD'):
        return 2
    if mnem in ('PHP', 'PHB', 'PHK'):
        return 1
    if mnem == 'PHA':
        return 1 if (ins.m_flag & 1) else 2
    if mnem in ('PHX', 'PHY'):
        return 1 if (ins.x_flag & 1) else 2
    if mnem == 'PLD':
        return -2
    if mnem in ('PLP', 'PLB'):
        return -1
    if mnem == 'PLA':
        return -(1 if (ins.m_flag & 1) else 2)
    if mnem in ('PLX', 'PLY'):
        return -(1 if (ins.x_flag & 1) else 2)
    if mnem in ('TCS', 'TXS'):
        return None
    return 0


def _is_function_return(ins) -> bool:
    """An architectural return from the function being summarized. An RTS
    the decoder proved to pop this function's own pushed word is a local
    goto."""
    return (ins.mnem in ('RTS', 'RTL', 'RTI')
            and not getattr(ins, 'dispatch_rts_pop', False))


# Local height for S reloaded into an enclosing frame (a longjmp). It sits at
# the clamp floor, so everything after it reads as an outer caller's frame:
# its returns belong to that caller (_return_site_is_partial_nlr), exactly as
# for any return that has already consumed caller bytes.
_OUTER_FRAME_HEIGHT = -64


def _single_height(states_by_key, key) -> Optional[int]:
    states = states_by_key.get(key)
    if not states or len(states) != 1:
        return None
    (only,) = tuple(states)
    return only


def _graph_predecessors(graph: 'FunctionDecodeGraph'
                        ) -> Dict[DecodeKey, List[DecodeKey]]:
    predecessors: Dict[DecodeKey, List[DecodeKey]] = defaultdict(list)
    for key, di in graph.insns.items():
        for succ in di.successors:
            if succ in graph.insns:
                predecessors[succ].append(key)
    return predecessors


@dataclass
class _SavedStackRestore:
    """A `TSC; STA slot ... LDA slot; TCS` candidate (FFMQ $00:BCEA/$00:BCFE
    keeps S in $0105 across a call). Peer: SavedStackRestore in decoder.rs."""
    tcs: DecodeKey
    tsc: DecodeKey
    # The save's STA.
    store: DecodeKey
    # Instructions strictly between the save's STA and the restore.
    window: Set[DecodeKey]
    # Absolute slot: DB must be proven back at its save value (PLB/MVN/MVP in
    # the window). Direct-page slots refuse PLD/TCD outright.
    db_must_hold: bool


def _saved_stack_restore_candidates(graph: 'FunctionDecodeGraph'
                                    ) -> List[_SavedStackRestore]:
    """Candidate (TCS, TSC) pairs for a stack pointer saved to a scratch slot
    and restored from it later in the same function. The entry-save form is
    handled by _entry_stack_restore_tcs_keys. Nothing between the save and
    the restore may write the slot or change the register its address
    depends on (DB for absolute, D for direct page); calls are trusted to
    leave it alone, as every call here is trusted to be stack-balanced. A
    PLB/MVN/MVP in the window is recorded rather than refused:
    _proven_stack_restores keeps the pair only if DB provably holds."""
    if getattr(graph, 'mod_hook_barrier', False):
        return []
    predecessors = _graph_predecessors(graph)
    # (mode, slot) -> (TSC key, STA key); a slot saved twice is ambiguous.
    saves: Dict[Tuple[int, int], Optional[Tuple[DecodeKey, DecodeKey]]] = {}
    for key, di in graph.insns.items():
        if di.insn.mnem != 'TSC' or key == graph.entry:
            continue
        if len(di.successors) != 1:
            continue
        store_key = di.successors[0]
        store = graph.insns.get(store_key)
        if store is None:
            continue
        st = store.insn
        if st.mnem != 'STA' or (st.m_flag & 1) or st.mode not in (ABS, DP):
            continue
        slot = (st.mode, st.operand & 0xFFFF)
        if slot in saves:
            saves[slot] = None
        else:
            saves[slot] = (key, store_key)

    def reach(start: DecodeKey, forward: bool) -> Set[DecodeKey]:
        seen = {start}
        stack = [start]
        while stack:
            k = stack.pop()
            if forward:
                di = graph.insns.get(k)
                nxt = list(di.successors) if di is not None else []
            else:
                nxt = predecessors.get(k, [])
            for n in nxt:
                if n in graph.insns and n not in seen:
                    seen.add(n)
                    stack.append(n)
        return seen

    writers = ('STA', 'STX', 'STY', 'STZ', 'INC', 'DEC', 'ASL', 'LSR',
               'ROL', 'ROR', 'TRB', 'TSB')
    out: List[_SavedStackRestore] = []
    for key, di in graph.insns.items():
        if di.insn.mnem != 'TCS':
            continue
        preds = predecessors.get(key, [])
        if len(preds) != 1:
            continue
        load_key = preds[0]
        load = graph.insns.get(load_key)
        if load is None:
            continue
        ld = load.insn
        if ld.mnem != 'LDA' or (ld.m_flag & 1):
            continue
        slot = (ld.mode, ld.operand & 0xFFFF)
        saved = saves.get(slot)
        if saved is None:
            continue
        tsc, store = saved
        window = (reach(store, True) & reach(load_key, False)) - {store}
        moves_db = False
        stack_relative_store = False
        clean = True
        for wk in window:
            wdi = graph.insns.get(wk)
            if wdi is None:
                continue
            ins = wdi.insn
            writes_slot = (ins.mnem in writers and ins.mode == slot[0]
                           and (ins.operand & 0xFFFF) == slot[1])
            if ins.mnem == 'STA' and ins.mode in (STK, STK_IY):
                stack_relative_store = True
            moves_base = False
            if slot[0] == DP:
                moves_base = ins.mnem in ('PLD', 'TCD')
            elif ins.mnem in ('PLB', 'MVN', 'MVP'):
                moves_db = True
            if writes_slot or moves_base:
                clean = False
                break
        # A stack-relative store could rewrite a byte a PHB pushed.
        if clean and not (stack_relative_store and moves_db):
            out.append(_SavedStackRestore(
                tcs=key, tsc=tsc, store=store, window=window,
                db_must_hold=moves_db))
    return out


_DB_AT_SAVE = 'at_save'
_DB_UNKNOWN = 'unknown'


def _db_holds_across_window(graph: 'FunctionDecodeGraph',
                            c: _SavedStackRestore,
                            out_states: Dict[DecodeKey, Set[Optional[int]]],
                            adjusting_tcs: Dict[DecodeKey, int]) -> bool:
    """Whether DB is provably the save's DB when the restore reads the slot.

    Forward over the window from the save's STA: PHB records the current DB
    at the byte it pushes, PLB takes back the byte it pops (unknown unless a
    window PHB recorded it and nothing has pushed over it since), MVN/MVP
    make DB unknown. Heights come from the stack dataflow; an instruction
    with more than one height, or an unfollowable one, forgets every recorded
    byte. Calls are trusted to leave DB alone, as the slot rule already
    trusts them with the slot. Peer: db_holds_across_window in decoder.rs."""
    def in_scope(k):
        return k in c.window or k == c.tcs

    store = graph.insns.get(c.store)
    if store is None:
        return False
    in_states: Dict[DecodeKey, Tuple[str, Dict[int, str]]] = {}
    worklist: List[DecodeKey] = []
    for succ in store.successors:
        if in_scope(succ):
            in_states[succ] = (_DB_AT_SAVE, {})
            worklist.append(succ)
    while worklist:
        key = worklist.pop()
        if key == c.tcs:
            continue
        d = graph.insns.get(key)
        if d is None:
            continue
        db, bytes_ = in_states[key]
        bytes_ = dict(bytes_)
        ins = d.insn
        top = _single_height(out_states, key)
        delta = adjusting_tcs.get(key)
        if delta is None:
            delta = _local_stack_delta(ins)
        if top is not None and delta is not None:
            if ins.mnem == 'PLB':
                db = bytes_.get(top + 1, _DB_UNKNOWN)
            bytes_ = {h: v for h, v in bytes_.items() if h <= top}
            if delta > 0:
                for h in range(top - delta + 1, top + 1):
                    bytes_.pop(h, None)
                if ins.mnem == 'PHB':
                    bytes_[top] = db
        else:
            bytes_ = {}
            if ins.mnem == 'PLB':
                db = _DB_UNKNOWN
        if ins.mnem in ('MVN', 'MVP'):
            db = _DB_UNKNOWN
        state = (db, bytes_)
        for succ in d.successors:
            if not in_scope(succ):
                continue
            existing = in_states.get(succ)
            if existing is None:
                in_states[succ] = (state[0], dict(state[1]))
                worklist.append(succ)
                continue
            new_db = existing[0] if existing[0] == state[0] else _DB_UNKNOWN
            new_bytes = {h: v for h, v in existing[1].items()
                         if state[1].get(h) == v}
            if (new_db, new_bytes) != existing:
                in_states[succ] = (new_db, new_bytes)
                worklist.append(succ)
    final = in_states.get(c.tcs)
    return final is not None and final[0] == _DB_AT_SAVE


def _proven_stack_restores(graph: 'FunctionDecodeGraph'):
    """The saved-stack restores (`TSC; STA slot ... LDA slot; TCS`) the
    height dataflow proves, each with the local height it restores, and the
    (out_heights, returns) dataflow solved under them.

    A candidate is kept when the TSC sees exactly one height H and, for an
    absolute slot whose window touches DB, DB is provably back at its save
    value when the slot is read (_db_holds_across_window). Heights come from
    the dataflow itself, so solve, check, and solve again until the kept set
    is stable. Peer: proven_stack_restores in decoder.rs."""
    candidates = _saved_stack_restore_candidates(graph)
    restores: Dict[DecodeKey, int] = {}
    adjusting_tcs = None
    round_ = 0
    while True:
        result = _stack_delta_dataflow_with(graph, restores)
        # A restore whose height keeps moving feeds back into its own save;
        # give up on all of them rather than pick one.
        if round_ > 8:
            return {}, _stack_delta_dataflow_with(graph, {})
        if not candidates:
            return restores, result
        if adjusting_tcs is None:
            adjusting_tcs = _stack_adjust_tcs_deltas(graph)
        nxt: Dict[DecodeKey, int] = {}
        kept = []
        for c in candidates:
            saved = _single_height(result[0], c.tsc)
            if saved is None:
                continue
            if (not c.db_must_hold
                    or _db_holds_across_window(graph, c, result[0],
                                               adjusting_tcs)):
                nxt[c.tcs] = saved
                kept.append(c)
        candidates = kept
        if nxt == restores:
            return restores, result
        restores = nxt
        round_ += 1


def _stack_delta_dataflow_with(graph: 'FunctionDecodeGraph',
                               stack_restores: Dict[DecodeKey, int]):
    out_heights, returns, _ = _stack_state_dataflow(graph, stack_restores)
    return out_heights, returns


def _longjmp_restore_keys(graph: 'FunctionDecodeGraph') -> Set[DecodeKey]:
    """TCS keys that reload a cfg `longjmp_slot` (sole predecessor the LDA the
    decoder stamped them for). A proven local save/restore of the same slot
    takes precedence (_stack_state_dataflow consults it first)."""
    stamped = [di for di in graph.insns.values()
               if getattr(di.insn, 'longjmp_restore', False)]
    if not stamped:
        return set()
    predecessors: Dict[DecodeKey, List] = defaultdict(list)
    for di in graph.insns.values():
        for succ in di.successors:
            predecessors[succ].append(di)
    out: Set[DecodeKey] = set()
    for tcs in stamped:
        lda_pc = ((tcs.insn.addr & 0xFFFFFF) - 3) & 0xFFFFFFFF
        preds = predecessors.get(tcs.key, [])
        if preds and all(p.insn.mnem == 'LDA' and p.insn.mode == ABS
                         and (p.insn.addr & 0xFFFFFF) == lda_pc
                         for p in preds):
            out.add(tcs.key)
    return out


def _merge_pushed_words(into: Dict[int, Optional[frozenset]],
                        from_: Dict[int, Optional[frozenset]]) -> bool:
    changed = False
    for h in set(into) | set(from_):
        a = into.get(h)
        b = from_.get(h)
        if h in into and h in from_ and a is not None and b is not None:
            merged = a | b
        else:
            merged = None
        if h not in into or into[h] != merged:
            into[h] = merged
            changed = True
    return changed


def _stack_state_dataflow(graph: 'FunctionDecodeGraph',
                          stack_restores: Dict[DecodeKey, int]):
    """Local stack heights, and the words this function pushed and still
    holds (a small value-set analysis over abstract stack locations:
    Balakrishnan & Reps, "Analyzing Memory Accesses in x86 Executables",
    CC 2004).

    `PEA #imm` pushes {imm}; a cfg `rtsstack` PHA pushes its declared targets
    minus one; any other two-byte push is unknown. Pulls and frame discards
    drop the words above the new height; an unfollowable S rewrite drops
    everything; `STA d,S` / `STA (d,S),Y` make every held word unknown. Calls
    are trusted to be stack-balanced and to leave the caller's words alone,
    as everywhere else in this decoder. An RTS already resolved as a local
    goto routes each state only to the targets its popped word can select,
    as the emitted switch does.

    Returns (out_heights, returns, in_states): heights after each non-return
    instruction, heights reaching each architectural return (by pc24), and
    height -> {height_after_push: values-or-None} reaching each key.
    Peer: stack_state_dataflow in decoder.rs."""
    out_heights: Dict[DecodeKey, Set[Optional[int]]] = defaultdict(set)
    returns: Dict[int, Set[Optional[int]]] = defaultdict(set)
    in_states: Dict[DecodeKey, Dict[Optional[int], Dict[int, Optional[frozenset]]]] = {}
    if graph.entry is None:
        return {}, {}, {}
    restoring_tcs = _entry_stack_restore_tcs_keys(graph)
    adjusting_tcs = _stack_adjust_tcs_deltas(graph)
    longjmps = _longjmp_restore_keys(graph)

    def clamp(value: int) -> int:
        return max(-64, min(64, int(value)))

    in_states[graph.entry] = {0: {}}
    worklist = [graph.entry]
    while worklist:
        key = worklist.pop()
        di = graph.insns.get(key)
        if di is None:
            continue
        states = in_states.get(key)
        if not states:
            continue
        states = {h: dict(w) for h, w in states.items()}
        ins = di.insn
        if _is_function_return(ins):
            returns[ins.addr & 0xFFFFFF].update(states.keys())
            continue
        delta = adjusting_tcs.get(key)
        if delta is None:
            delta = _local_stack_delta(ins)
        if ins.mnem == 'PEA':
            pushed_value = frozenset({ins.operand & 0xFFFF})
        elif ins.mnem == 'PHA' and getattr(ins, 'rts_push_targets', ()):
            pushed_value = frozenset(((t & 0xFFFF) - 1) & 0xFFFF
                                     for t in ins.rts_push_targets)
        else:
            pushed_value = None
        clobbers_stack = ins.mnem == 'STA' and ins.mode in (STK, STK_IY)
        nxt = []
        for height, words in states.items():
            popped = None
            if key in restoring_tcs:
                # A source-verified TSC;STA scratch save at entry and the
                # matching LDA scratch;TCS restore the exact entry S.
                new_height, new_words = 0, {}
            elif key in stack_restores:
                saved = stack_restores[key]
                new_words = {at: v for at, v in words.items() if at <= saved}
                # Words between the saved height and here are discarded; a
                # path that reached the restore below the saved height has
                # lost what it would re-expose.
                if height is None or height < saved:
                    new_words = {}
                new_height = saved
            elif key in longjmps:
                new_height, new_words = _OUTER_FRAME_HEIGHT, {}
            elif height is not None and delta is not None:
                if getattr(ins, 'dispatch_rts_pop', False):
                    popped = words.get(height)
                nh = clamp(height + delta)
                new_words = {at: v for at, v in words.items() if at <= nh}
                if delta == 2:
                    new_words[nh] = pushed_value
                new_height = nh
            else:
                new_height, new_words = None, {}
            if clobbers_stack:
                new_words = {at: None for at in new_words}
            out_heights[key].add(new_height)
            nxt.append((new_height, new_words, popped))
        for succ in di.successors:
            if succ not in graph.insns:
                continue
            selector = ((succ.pc & 0xFFFF) - 1) & 0xFFFF
            target = in_states.setdefault(succ, {})
            changed = False
            for height, words, popped in nxt:
                if popped is not None and selector not in popped:
                    continue
                if height in target:
                    changed |= _merge_pushed_words(target[height], words)
                else:
                    target[height] = dict(words)
                    changed = True
            if changed:
                worklist.append(succ)
    return dict(out_heights), dict(returns), in_states


def _rts_continuation_targets(graph: 'FunctionDecodeGraph'
                              ) -> Dict[DecodeKey, Tuple[int, ...]]:
    """RTSes that pop a word this function pushed, with the local-goto
    targets (popped value + 1, in the RTS's bank). An RTS qualifies only if
    every height reaching it is at least 2 and the word on top is known on
    every path. Codegen matches the popped value at run time and hands
    anything unlisted to the interpreter. Peer: rts_continuation_targets in
    decoder.rs."""
    out: Dict[DecodeKey, Tuple[int, ...]] = {}
    if getattr(graph, 'mod_hook_barrier', False):
        return out
    if not any(di.insn.mnem == 'RTS' for di in graph.insns.values()):
        return out
    stack_restores, _ = _proven_stack_restores(graph)
    _, _, in_states = _stack_state_dataflow(graph, stack_restores)
    for key, di in graph.insns.items():
        if di.insn.mnem != 'RTS':
            continue
        states = in_states.get(key)
        if not states:
            continue
        bank = (di.insn.addr >> 16) & 0xFF
        targets: Set[int] = set()
        resolved = True
        for height, words in states.items():
            if height is None or height < 2:
                resolved = False
                break
            values = words.get(height)
            if values is None:
                resolved = False
                break
            for value in values:
                t16 = (value + 1) & 0xFFFF
                if not (0x8000 <= t16 <= 0xFFFF and is_rom_address(bank, t16)):
                    resolved = False
                    break
                targets.add(addr24(bank, t16))
            if not resolved:
                break
        if resolved:
            out[key] = tuple(sorted(targets))
    return out


def _stack_adjust_tcs_deltas(
    graph: 'FunctionDecodeGraph',
) -> Dict[DecodeKey, int]:
    """Prove the frame-discard idiom ``TSC; CLC; ADC #n; TCS``.

    Also accepted: the CLC before the TSC, and the ``SEC; SBC #n`` allocation
    form. The new S is the old S plus or minus a constant, so the local stack
    delta moves by that constant instead of becoming indeterminate. FFMQ drops
    pushed argument blocks this way before PLD/PLP/RTS. Every link must be
    straight-line (one predecessor), so nothing changes S or A in the window.
    Mirrors ``stack_adjust_tcs_deltas`` in recompiler-rs.
    """
    predecessors: Dict[DecodeKey, List[DecodeKey]] = defaultdict(list)
    for key, di in graph.insns.items():
        for succ in di.successors:
            if succ in graph.insns:
                predecessors[succ].append(key)

    def sole_pred(key):
        preds = predecessors.get(key, [])
        return graph.insns.get(preds[0]) if len(preds) == 1 else None

    adjustments: Dict[DecodeKey, int] = {}
    for key, di in graph.insns.items():
        if di.insn.mnem != 'TCS':
            continue
        arith = sole_pred(key)
        if arith is None:
            continue
        op = arith.insn
        if op.mnem == 'ADC':
            carry, sign = 'CLC', -1
        elif op.mnem == 'SBC':
            carry, sign = 'SEC', 1
        else:
            continue
        if op.mode != IMM or (op.m_flag & 1) or len(arith.successors) != 1:
            continue
        before = sole_pred(arith.key)
        if before is None or len(before.successors) != 1:
            continue
        first = sole_pred(before.key)
        if first is None or len(first.successors) != 1:
            continue
        if before.insn.mnem == carry:      # TSC; CLC; ADC #n; TCS
            proven = first.insn.mnem == 'TSC'
        elif before.insn.mnem == 'TSC':    # CLC; TSC; ADC #n; TCS
            proven = first.insn.mnem == carry
        else:
            proven = False
        if proven:
            adjustments[key] = sign * (op.operand & 0xFFFF)
    return adjustments


def _entry_stack_restore_tcs_keys(
    graph: 'FunctionDecodeGraph',
) -> Set[DecodeKey]:
    """Prove the narrow ``TSC; STA dp ... LDA dp; TCS`` restore idiom.

    DKC2's 3D background builder temporarily repurposes S as an arithmetic
    cursor, but saves the entry stack pointer in scratch RAM first and restores
    it immediately before RTS. Treating every TCS as permanently indeterminate
    hides that real callable exit and poisons its callers.

    This recognizer is deliberately strict: the save must be the function's
    first two instructions in M=0, the scratch location/mode must match, no
    call or D-register mutation may occur, and no other instruction may write
    that scratch location. Anything less remains unknown.
    """
    # A mutating `mod_hook` may rewrite the scratch slot or D between the save
    # and the restore: the saved S is not proven.
    if getattr(graph, 'mod_hook_barrier', False):
        return set()
    entry_di = graph.insns.get(graph.entry)
    if entry_di is None or entry_di.insn.mnem != 'TSC':
        return set()
    if len(entry_di.successors) != 1:
        return set()
    save_key = entry_di.successors[0]
    save_di = graph.insns.get(save_key)
    if save_di is None:
        return set()
    save = save_di.insn
    if (save.mnem != 'STA' or (save.m_flag & 1) != 0
            or save.mode == IMM):
        return set()
    scratch = save.operand & 0xFFFFFF
    scratch_mode = save.mode

    writers = {
        'STA', 'STX', 'STY', 'STZ', 'INC', 'DEC', 'ASL', 'LSR',
        'ROL', 'ROR', 'TRB', 'TSB',
    }
    for key, di in graph.insns.items():
        ins = di.insn
        if ins.mnem in ('JSR', 'JSL', 'PLD', 'TCD'):
            return set()
        if (ins.mnem in writers and ins.mode == scratch_mode
                and (ins.operand & 0xFFFFFF) == scratch
                and key != save_key):
            return set()

    predecessors: Dict[DecodeKey, Set[DecodeKey]] = defaultdict(set)
    for key, di in graph.insns.items():
        for succ in di.successors:
            if succ in graph.insns:
                predecessors[succ].add(key)

    restores: Set[DecodeKey] = set()
    for key, di in graph.insns.items():
        if di.insn.mnem != 'TCS':
            continue
        preds = predecessors.get(key, set())
        if len(preds) != 1:
            continue
        load = graph.insns[next(iter(preds))].insn
        if (load.mnem == 'LDA' and (load.m_flag & 1) == 0
                and load.mode == scratch_mode
                and (load.operand & 0xFFFFFF) == scratch):
            restores.add(key)
    return restores


def _return_frame_size(ins) -> Optional[int]:
    if ins.mnem == 'RTS':
        return 2
    if ins.mnem == 'RTL':
        return 3
    # RTI depends on emulation state, which this local analysis does not
    # model. Keep any unbalanced RTI conservative.
    return None


def _return_site_is_partial_nlr(graph: 'FunctionDecodeGraph', ins,
                                states_by_pc=None) -> bool:
    """Whether this site only performs a caller-crossing rewritten return.

    With local delta ``d`` and return-frame size ``f``, ``0 < d < f`` means
    the RTS/RTL consumes the remaining local bytes *and part of its caller's
    frame*. A negative delta has already discarded caller bytes, as in an
    overflow handler that pops two return frames and restores outer PHP/PHB.
    Neither path can resume the immediate compiled caller normally. Codegen
    routes this runtime shape through the rewritten-return interpreter bridge,
    so it is not a callable M/X exit fact.
    """
    frame = _return_frame_size(ins)
    if frame is None:
        return False
    states = (states_by_pc or _return_stack_delta_states(graph)).get(
        ins.addr & 0xFFFFFF, set())
    return bool(states) and all(
        state is not None and (state < 0 or 0 < state < frame)
        for state in states)


def _has_unproven_nonlocal_return(graph: 'FunctionDecodeGraph') -> bool:
    """Whether a return can enter an internal/synthetic stack frame.

    A positive delta at least as large as the return frame leaves S at or below
    the function-entry watermark after the pop. Control is still inside the
    routine's dynamic component, so its eventual callable M/X exit remains
    unknown until finite targets are modeled. ``None`` is equally unprovable.

    Smaller positive deltas are caller-crossing rewritten returns and are
    handled separately: they never resume this function's immediate caller.
    """
    states_by_pc = _return_stack_delta_states(graph)
    for di in graph.insns.values():
        ins = di.insn
        if not _is_function_return(ins):
            continue
        frame = _return_frame_size(ins)
        for state in states_by_pc.get(ins.addr & 0xFFFFFF, ()):
            if state is None or (state > 0 and (
                    frame is None or state >= frame)):
                return True
    return False


def analyze_function_exit_mx_modes(graph: 'FunctionDecodeGraph',
                                   callee_exit_mx: Optional[Dict] = None,
                                   callee_exit_mx_modes: Optional[Dict] = None,
                                   ) -> Optional[Set[Tuple[int, int]]]:
    """Return the concrete set of (m, x) states at function exits.

    Returns None when an exit goes through a dispatch terminator whose
    handler exit state is not available yet. A set with more than one
    element is intentionally preserved for callers that need to decode
    post-call bytes under every possible width state.

    A tail/dispatch target that itself has a proven multi-mode exit set
    contributes every element of that set — exit sets compose through
    tail chains the same way exact facts do.
    """
    if _has_unproven_nonlocal_return(graph):
        return None

    modes: Set[Tuple[int, int]] = set()
    return_states = _return_stack_delta_states(graph)

    for di in graph.insns.values():
        ins = di.insn
        if _is_function_return(ins):
            if _return_site_is_partial_nlr(graph, ins, return_states):
                continue
            modes.add((ins.m_flag & 1, ins.x_flag & 1))
            continue
        tail_keys = _direct_tail_exit_keys(graph, di)
        if tail_keys:
            for target, site_m, site_x in tail_keys:
                tail_modes = _lookup_exit_mx_mode_set(
                    callee_exit_mx, callee_exit_mx_modes,
                    target, site_m, site_x)
                if tail_modes is None:
                    return None
                modes.update(tail_modes)
            continue
        is_dispatch_term = (
            getattr(ins, 'dispatch_entries', None) is not None
            and len(di.successors) == 0
            and ins.mnem in ('JSL', 'JMP')
        )
        if is_dispatch_term:
            site_m = ins.m_flag & 1
            site_x = ins.x_flag & 1
            dispatcher_bank = (ins.addr >> 16) & 0xFF
            kind = getattr(ins, 'dispatch_kind', None)
            for entry in (ins.dispatch_entries or ()):
                if entry == 0:
                    continue
                if kind == 'long':
                    tgt_pc24 = entry & 0xFFFFFF
                else:
                    tgt_pc24 = (dispatcher_bank << 16) | (entry & 0xFFFF)
                handler_modes = _lookup_exit_mx_mode_set(
                    callee_exit_mx, callee_exit_mx_modes,
                    tgt_pc24, site_m, site_x)
                if handler_modes is None:
                    return None
                modes.update(handler_modes)

    for _site, target in graph.boundary_exits:
        tail_modes = _lookup_exit_mx_mode_set(
            callee_exit_mx, callee_exit_mx_modes,
            target.pc, target.m, target.x)
        if tail_modes is None:
            return None
        modes.update(tail_modes)

    if (graph.unresolved_indirects or graph.suppressed_indirect_calls
            or graph.unknown_callee_exit_sites):
        return None
    # Empty is a real fact: this closed graph has no architectural return
    # path. Keep it distinct from None, which means unresolved.
    return modes


def function_exit_mx_equation(
    graph: 'FunctionDecodeGraph',
) -> Tuple[Set[Tuple[int, int]], Set[Tuple[int, int, int]]]:
    """Return this graph's local exits and exact tail-exit dependencies.

    ``analyze_function_exit_mx_modes`` deliberately returns ``None`` when a
    tail/dispatch target is not proven yet.  That one-function interface
    cannot bootstrap a mutually recursive tail-dispatch component even when
    the component has real local RTS/RTL exits.  This companion exposes the
    same exit equation as ``local_modes U exits(dependency...)`` so the
    whole-program analyzer can solve closed SCCs without guessing a width.

    Direct calls are not represented here: callers with an unproven direct
    callee are truncated and recorded in ``unknown_callee_exit_sites``.  The
    caller must only publish this equation when that list is empty.
    """
    local_modes: Set[Tuple[int, int]] = set()
    dependencies: Set[Tuple[int, int, int]] = set()

    # Keep the public two-set equation shape while making an unbalanced return
    # unsolvable until its finite dispatch targets are modeled.  The sentinel
    # can never be a real 24-bit variant key, so the SCC solver treats it as an
    # unresolved outgoing dependency instead of publishing the RTS site's
    # transient M/X mode as a callable exit fact.
    if _has_unproven_nonlocal_return(graph):
        dependencies.add((0xFFFFFFFF, 0, 0))

    return_states = _return_stack_delta_states(graph)

    for di in graph.insns.values():
        ins = di.insn
        if _is_function_return(ins):
            if _return_site_is_partial_nlr(graph, ins, return_states):
                continue
            local_modes.add((ins.m_flag & 1, ins.x_flag & 1))
            continue
        tail_keys = _direct_tail_exit_keys(graph, di)
        if tail_keys:
            for target, site_m, site_x in tail_keys:
                dependencies.add((target & 0xFFFFFF,
                                  site_m & 1, site_x & 1))
            continue
        is_dispatch_term = (
            getattr(ins, 'dispatch_entries', None) is not None
            and len(di.successors) == 0
            and ins.mnem in ('JSL', 'JMP')
        )
        if not is_dispatch_term:
            continue
        site_m = ins.m_flag & 1
        site_x = ins.x_flag & 1
        dispatcher_bank = (ins.addr >> 16) & 0xFF
        kind = getattr(ins, 'dispatch_kind', None)
        for entry in (ins.dispatch_entries or ()):
            if entry == 0:
                continue
            target = ((entry & 0xFFFFFF) if kind == 'long'
                      else ((dispatcher_bank << 16) | (entry & 0xFFFF)))
            dependencies.add((target, site_m, site_x))

    for _site, target in graph.boundary_exits:
        dependencies.add((target.pc & 0xFFFFFF,
                          target.m & 1, target.x & 1))
    return local_modes, dependencies


def analyze_function_exit_mx(graph: 'FunctionDecodeGraph',
                             callee_exit_mx: Optional[Dict] = None,
                             ) -> 'Tuple[Optional[int], Optional[int]]':
    """Compute the (m, x) state at which a function returns to its caller.

    Walks every terminator in `graph` and takes the meet of the (m, x)
    state at which control leaves the function:

      - RTS/RTL/RTI: don't modify M/X, so each terminator's
        `(insn.m_flag, insn.x_flag)` IS the (m, x) at the moment of
        return.

      - JSL/JML dispatch terminator (`insn.dispatch_entries` populated
        and no fall-through successors): the dispatcher transfers
        control to a handler which RTLs back to OUR caller. The
        effective exit state at this terminator is whichever (m, x)
        the dispatched handler RTLs with. Requires `callee_exit_mx`
        to have an entry for each table target keyed by the dispatch
        site's (m, x); if any handler's exit is unknown we return
        `(None, None)` (retry on a later auto-router pass once more
        callees converge).

        Soundness note: the JSL dispatch helper itself runs in a
        canonical state (e.g. SMW's `$00:86FA` runs with the
        dispatcher's `(m, x)` and forwards without restoring P), so
        the handler is entered with the dispatch SITE's (m, x). Each
        handler's `callee_exit_mx[(target, site_m, site_x)]` IS the
        handler's RTL (m, x), which becomes our function's effective
        exit.

    If all return paths exit with the same (m, x), returns that pair.
    If any two return paths disagree, the corresponding component is
    `None` (ambiguous — the caller's decoder should fall back to its
    pre-call assumption rather than commit to a wrong width).

    Functions with no terminators (e.g. infinite loops, table-only)
    return `(None, None)` — no callable resume state to propagate.
    """
    if _has_unproven_nonlocal_return(graph):
        return (None, None)

    return_states = _return_stack_delta_states(graph)
    exit_m: Optional[int] = None
    exit_x: Optional[int] = None
    have_any = False
    m_ambig = False
    x_ambig = False

    def _accumulate(em: int, ex: int) -> None:
        nonlocal exit_m, exit_x, have_any, m_ambig, x_ambig
        if not have_any:
            exit_m, exit_x = em, ex
            have_any = True
            return
        if not m_ambig and exit_m != em:
            m_ambig = True
        if not x_ambig and exit_x != ex:
            x_ambig = True

    for di in graph.insns.values():
        ins = di.insn
        if _is_function_return(ins):
            if _return_site_is_partial_nlr(graph, ins, return_states):
                continue
            _accumulate(ins.m_flag & 1, ins.x_flag & 1)
            continue
        tail_keys = _direct_tail_exit_keys(graph, di)
        if tail_keys:
            for target, site_m, site_x in tail_keys:
                tail_exit = _lookup_exit_mx(
                    callee_exit_mx, target, site_m, site_x)
                if tail_exit is None:
                    return (None, None)
                _accumulate(tail_exit[0] & 1, tail_exit[1] & 1)
            continue
        # Dispatch terminator: JSL/JML with no successors and a
        # populated dispatch table. The function transfers control to
        # a handler that eventually RTLs back to our caller.
        is_dispatch_term = (
            getattr(ins, 'dispatch_entries', None) is not None
            and len(di.successors) == 0
            and ins.mnem in ('JSL', 'JMP')  # JMP here means JML (length 4)
        )
        if is_dispatch_term:
            if callee_exit_mx is None:
                # No callee-exit info → can't propagate handler exits.
                # Return ambiguous; auto-router will skip this entry
                # variant entirely, which is the safe default.
                return (None, None)
            site_m = ins.m_flag & 1
            site_x = ins.x_flag & 1
            dispatcher_bank = (ins.addr >> 16) & 0xFF
            kind = getattr(ins, 'dispatch_kind', None)
            for entry in (ins.dispatch_entries or ()):
                # Padding entries (0) are recorded by the decoder for
                # short and long tables; skip them.
                if entry == 0:
                    continue
                if kind == 'long':
                    tgt_pc24 = entry & 0xFFFFFF
                else:
                    # short: 16-bit target in dispatcher's bank.
                    tgt_pc24 = (dispatcher_bank << 16) | (entry & 0xFFFF)
                key = (tgt_pc24, site_m, site_x)
                handler_exit = callee_exit_mx.get(key)
                if handler_exit is None:
                    # Handler's exit at this site-(m, x) not yet known.
                    # Defer — a later auto-router iteration may resolve
                    # the chain. Stay ambiguous for now.
                    return (None, None)
                _accumulate(handler_exit[0] & 1, handler_exit[1] & 1)
            continue

    for _site, target in graph.boundary_exits:
        tail_exit = _lookup_exit_mx(
            callee_exit_mx, target.pc, target.m, target.x)
        if tail_exit is None:
            return (None, None)
        _accumulate(tail_exit[0] & 1, tail_exit[1] & 1)

    if m_ambig:
        exit_m = None
    if x_ambig:
        exit_x = None
    if not have_any:
        return (None, None)
    return (exit_m, exit_x)


def _apply_constant_z_fold(graph: FunctionDecodeGraph,
                           live_operand_sites: Optional[set] = None,
                           barrier_sites: Optional[set] = None) -> None:
    """Decoder post-pass: rewrite BEQ/BNE successors to a single live
    edge when the same-block predecessor is an immediate LDA/LDX/LDY
    that makes Z statically known.

    Narrow scope (deliberate — see project_constant_z_fold spec):
        * Predecessor must be LDA/LDX/LDY in IMM addressing mode.
        * Predecessor's only successor must be this branch (no other
          edge can land on the load between it and the branch).
        * Branch must have exactly ONE predecessor (the load) and
          exactly TWO successors (fall + jump from _labeled_successors).
        * Op width follows m for LDA, x for LDX/LDY (entry mode of
          the load, which is what the decoder used to read its bytes).
        * Only Z-flag branches (BEQ/BNE). N/V/C are explicitly out of
          scope for this initial fold; SEP/REP/PLP/ALU are out too.

    On match:
        * graph.insns[branch_key].successors becomes [live_edge_only].
        * insn.const_z_fold_unconditional is set so lowering emits a
          `Goto` IR op (single successor) rather than a `CondBranch`
          (two-successor flag test).
        * insn.const_z_fold_dead_pc24 records the pruned target for
          the build report.
        * Reachability is recomputed from graph.entry; insns reachable
          ONLY through the pruned edge are removed from graph.insns
          (and therefore from cfg block construction + codegen). Their
          unresolvable-goto markers, if any, vanish along with them —
          that is the point of the fold.
        * graph.const_z_folds gets a record for the build report.
    """
    if not graph.insns:
        return

    # Build predecessors map.
    preds: Dict[DecodeKey, set] = {}
    for k, di in graph.insns.items():
        for s in di.successors:
            preds.setdefault(s, set()).add(k)

    # Apply folds. Iterate over a snapshot of keys because we mutate
    # graph.insns mid-loop.
    for k in list(graph.insns.keys()):
        di = graph.insns.get(k)
        if di is None:
            continue
        insn = di.insn
        if insn.mnem not in ('BEQ', 'BNE'):
            continue
        # A `mod_hook` at the branch runs between the load and the branch and
        # may change Z; a `mod_hook_target` branch is also entered from the
        # hook. Either way the load's Z is not the branch's Z.
        if barrier_sites and (insn.addr & 0xFFFFFF) in barrier_sites:
            continue
        my_preds = preds.get(k, set())
        if len(my_preds) != 1:
            continue
        pred_key = next(iter(my_preds))
        pred_di = graph.insns.get(pred_key)
        if pred_di is None:
            continue
        pred_insn = pred_di.insn
        if pred_insn.mnem not in ('LDA', 'LDX', 'LDY'):
            continue
        if pred_insn.mode != IMM:
            continue
        # A `live_operand` immediate is read from the ROM image at run time,
        # so the bytes decoded here say nothing about Z when the branch runs.
        if (live_operand_sites
                and (pred_insn.addr & 0xFFFFFF) in live_operand_sites):
            continue
        if len(pred_di.successors) != 1 or pred_di.successors[0] != k:
            continue
        if len(di.successors) != 2:
            # Already pruned (defensive — shouldn't reach this branch).
            continue

        # Compute Z from the masked immediate. LDA uses m-width;
        # LDX/LDY use x-width. Use the LOAD's entry flags (the mode
        # under which decode_insn read its operand bytes).
        if pred_insn.mnem == 'LDA':
            width_bits = 8 if pred_insn.m_flag == 1 else 16
        else:
            width_bits = 8 if pred_insn.x_flag == 1 else 16
        mask = (1 << width_bits) - 1
        masked = pred_insn.operand & mask
        z = 1 if masked == 0 else 0

        # successors order from _labeled_successors for cond branch:
        # [(fall, 'fall'), (jump, 'jump')].
        fall_succ, jump_succ = di.successors[0], di.successors[1]
        if insn.mnem == 'BEQ':
            taken = (z == 1)
        else:  # BNE
            taken = (z == 0)
        live = jump_succ if taken else fall_succ
        dead = fall_succ if taken else jump_succ

        # Rewrite successors to single live edge.
        graph.insns[k] = DecodedInsn(key=k, insn=insn, successors=[live])
        insn.const_z_fold_unconditional = True
        insn.const_z_fold_dead_pc24 = dead.pc & 0xFFFFFF
        insn.const_z_fold_taken = taken

        # Build a context-rich record for the report.
        graph.const_z_folds.append(ConstZFold(
            branch_pc24=insn.addr & 0xFFFFFF,
            prev_pc24=pred_insn.addr & 0xFFFFFF,
            branch_mnem=insn.mnem,
            prev_mnem=pred_insn.mnem,
            prev_imm=masked,
            width_bits=width_bits,
            z_value=z,
            taken_kind='jump' if taken else 'fall',
            live_pc24=live.pc & 0xFFFFFF,
            dead_pc24=dead.pc & 0xFFFFFF,
            func_entry_pc24=graph.entry.pc & 0xFFFFFF,
            entry_m=graph.entry.m & 1,
            entry_x=graph.entry.x & 1,
        ))

    # Reachability prune. Walk from entry; drop any insn no longer
    # reachable. Without this the dead-path insns linger in graph.insns
    # and cfg.build picks them up as orphan blocks (carrying any
    # unresolvable-goto markers they accumulated).
    reachable: set = set()
    work = [graph.entry]
    while work:
        cur = work.pop()
        if cur in reachable:
            continue
        if cur not in graph.insns:
            continue
        reachable.add(cur)
        for s in graph.insns[cur].successors:
            work.append(s)
    for k in list(graph.insns.keys()):
        if k not in reachable:
            del graph.insns[k]
