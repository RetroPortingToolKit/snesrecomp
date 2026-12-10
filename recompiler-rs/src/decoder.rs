//! 65816 function decoder (port of `recompiler/v2/decoder.py`).
//!
//! Decodes a function starting at (bank, start) with an entry (m, x) state into
//! a `FunctionDecodeGraph` — a worklist walk over `DecodeKey`s where the same PC
//! reached under divergent (m, x) produces multiple keyed instances.
//!
//! Unlike the Python, decode-affecting inputs are bundled in one immutable
//! `DecodeEnv` threaded by `&` (no process-global registries). The dependency-
//! keyed decode cache is a Phase 5 concern; correctness lives in the uncached
//! walk.

mod pointer_recovery;

use std::collections::{BTreeMap, BTreeSet, HashMap, HashSet};
use std::sync::atomic::{AtomicU64, Ordering};
use std::sync::{Arc, Mutex};

use crate::insn::{decode_insn, Insn, Mode};
use crate::rom::{
    addr_in_reloc_region, addr_to_rom_offset, execution_mirror_bank, is_rom_address, RelocRegion,
    RomMapping,
};

pub const PHP_STACK_MAX_DEPTH: usize = 8;

/// Mnemonics with no fall-through successor.
pub fn is_terminator(mnem: &str) -> bool {
    matches!(mnem, "RTS" | "RTL" | "RTI" | "STP" | "WAI" | "BRK")
}

/// Conditional-branch mnemonics.
pub fn is_cond_branch(mnem: &str) -> bool {
    matches!(
        mnem,
        "BPL" | "BMI" | "BVC" | "BVS" | "BCC" | "BCS" | "BNE" | "BEQ"
    )
}

/// 24-bit address from (bank, pc).
#[inline]
pub fn addr24(bank: u32, pc: u32) -> u32 {
    ((bank & 0xFF) << 16) | (pc & 0xFFFF)
}

/// Identifies a decoded instruction by 24-bit address + entry M/X + PHP/PLP
/// stack history. Two keys are equal iff (pc, m, x, p_stack) all match.
#[derive(Debug, Clone, PartialEq, Eq, Hash, PartialOrd, Ord)]
pub struct DecodeKey {
    pub pc: u32, // 24-bit ((bank << 16) | local_pc)
    pub m: u8,
    pub x: u8,
    pub p_stack: Vec<(u8, u8)>, // PHP-pushed (m, x) LIFO
}

impl DecodeKey {
    pub fn new(pc: u32, m: u8, x: u8) -> Self {
        DecodeKey {
            pc,
            m,
            x,
            p_stack: Vec::new(),
        }
    }
    pub fn with_stack(pc: u32, m: u8, x: u8, p_stack: Vec<(u8, u8)>) -> Self {
        DecodeKey { pc, m, x, p_stack }
    }
}

/// One instruction decoded at one specific (pc, m, x) entry state.
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct DecodedInsn {
    pub key: DecodeKey,
    pub insn: Insn, // m_flag/x_flag set to entry m/x
    pub successors: Vec<DecodeKey>,
}

/// JSR (abs,X) site whose fall-through edge was severed (no cfg dispatch table).
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct SuppressedIndirectCall {
    pub site_pc24: u32,
    pub table_base: u32,
    pub function_entry_pc24: u32,
    pub entry_m: u8,
    pub entry_x: u8,
}

/// Dispatch-table entry the decoder refused because the target lands in a
/// cfg `data_region`.
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct DispatchTargetSuppressed {
    pub site_pc24: u32,
    pub target_pc24: u32,
    pub reason: String, // 'data_region' (extensible)
    pub table_index: u32,
}

/// Indirect JMP/JML/JSR whose static target list could not be recovered.
/// v2_regen hard-fails on any non-empty list (no-stub policy).
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct UnresolvedIndirect {
    pub site_pc24: u32,
    pub mnem: String, // 'JMP' | 'JML' | 'JSR'
    pub mode: Mode,
    pub operand: u32,
    pub function_entry_pc24: u32,
    pub entry_m: u8,
    pub entry_x: u8,
}

/// BEQ/BNE rewritten to an unconditional Goto by the constant-Z fold pass.
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct ConstZFold {
    pub branch_pc24: u32,
    pub prev_pc24: u32,
    pub branch_mnem: String,
    pub prev_mnem: String,
    pub prev_imm: u32,
    pub width_bits: u8,
    pub z_value: u8,
    pub taken_kind: String, // 'jump' | 'fall'
    pub live_pc24: u32,
    pub dead_pc24: u32,
    pub func_entry_pc24: u32,
    pub entry_m: u8,
    pub entry_x: u8,
}

/// Output of `decode_function` for one function entry. `insns` preserves
/// insertion order (the Python used an insertion-ordered dict); lookup is via
/// the `index` side-map.
#[derive(Debug, Clone, Default, PartialEq, Eq)]
pub struct FunctionDecodeGraph {
    pub entry: Option<DecodeKey>,
    pub authority_conflict: bool,
    /// Where each authority conflict was found: (instruction pc24, decode m,
    /// decode x, predecessor pc or -1 for the entry). Diagnostic only; reported in the node reasons
    /// so a poisoned variant names its first contradicting decode.
    pub authority_conflict_sites: Vec<(u32, u8, u8, i64)>,
    pub rom_mapping: RomMapping,
    insns_vec: Vec<DecodedInsn>,
    index: HashMap<DecodeKey, usize>,
    pub suppressed_indirect_calls: Vec<SuppressedIndirectCall>,
    pub const_z_folds: Vec<ConstZFold>,
    pub dispatch_targets_suppressed: Vec<DispatchTargetSuppressed>,
    pub unresolved_indirects: Vec<UnresolvedIndirect>,
    /// PCs explicitly declared as data that are reached by real control flow.
    /// Their bytes are retained for exact execution but BRK/COP-shaped data
    /// does not structurally poison the surrounding function.
    pub data_region_exec_pcs: HashSet<u32>,
    /// Control flow intentionally stopped at a declared function boundary.
    /// The predecessor site and outside target form a tail-exit dependency.
    pub boundary_exits: Vec<(u32, DecodeKey)>,
    /// Direct call sites whose continuation was deliberately truncated
    /// because no architectural callee exit-(M,X) fact was available.
    pub unknown_callee_exit_sites: Vec<(u32, u32, u8, u8)>,
    /// The whole-program solver marks variants whose exit fact changed after
    /// publication.  They remain reachable but are never eligible for AOT.
    pub unstable_exit_fact: bool,
    /// A cfg `mod_hook` / `mod_hook_target` PC is decoded in this function, so
    /// whole-function value idioms (the TSC/TCS entry-stack restore) are not
    /// proven. Port of the Python graph's `mod_hook_barrier`.
    pub mod_hook_barrier: bool,
}

impl FunctionDecodeGraph {
    pub fn new(entry: DecodeKey) -> Self {
        FunctionDecodeGraph {
            entry: Some(entry),
            ..Default::default()
        }
    }

    /// Insert or replace a decoded insn, preserving first-insertion order.
    pub fn insert(&mut self, di: DecodedInsn) {
        if let Some(&i) = self.index.get(&di.key) {
            self.insns_vec[i] = di;
        } else {
            let i = self.insns_vec.len();
            self.index.insert(di.key.clone(), i);
            self.insns_vec.push(di);
        }
    }

    pub fn get(&self, key: &DecodeKey) -> Option<&DecodedInsn> {
        self.index.get(key).map(|&i| &self.insns_vec[i])
    }

    pub fn contains(&self, key: &DecodeKey) -> bool {
        self.index.contains_key(key)
    }

    /// All decoded insns in insertion order.
    pub fn insns(&self) -> &[DecodedInsn] {
        &self.insns_vec
    }

    pub fn len(&self) -> usize {
        self.insns_vec.len()
    }

    pub fn is_empty(&self) -> bool {
        self.insns_vec.is_empty()
    }

    /// All DecodeKeys at this 24-bit PC (across entry mode states).
    pub fn keys_at_pc(&self, pc24: u32) -> Vec<DecodeKey> {
        self.insns_vec
            .iter()
            .filter(|d| d.key.pc == pc24)
            .map(|d| d.key.clone())
            .collect()
    }
}

/// Immutable bundle of decode-affecting inputs, threaded by `&` (replaces the
/// Python kwargs + process-global registries). Borrowed maps so the orchestrator
/// can build them once and share across all decodes.
#[derive(Debug, Clone, Default)]
pub struct DecodeEnv<'a> {
    pub rom_mapping: RomMapping,
    pub rom_image_size: Option<usize>,
    /// Per-function decode budget. `None` preserves the public default.
    pub max_insns: Option<usize>,
    pub dispatch_helpers: Option<&'a HashMap<u32, String>>, // target_pc24 -> 'short'|'long'
    pub indirect_call_tables: Option<&'a HashMap<u32, IndirectCallTable>>,
    pub indirect_dispatch: Option<&'a HashMap<u32, IndirectDispatchSite>>,
    pub hle_dispatch: Option<&'a HashMap<u32, String>>,
    pub authority_bytes: Option<&'a HashMap<u32, Vec<u8>>>,
    pub authority_data: Option<&'a HashMap<u32, Vec<bool>>>,
    pub data_regions: Option<&'a [(u32, u32, u32)]>, // (bank, start, end_excl)
    pub callee_exit_mx: Option<&'a HashMap<(u32, u8, u8), (u8, u8)>>,
    pub callee_exit_mx_modes: Option<&'a HashMap<(u32, u8, u8), Vec<(u8, u8)>>>,
    pub sibling_entry_pcs: Option<&'a std::collections::BTreeSet<u32>>,
    /// 16-bit PCs in this bank replaced by a host implementation (cfg
    /// `hle_func` / `hle_spc_upload`). Never decoded into another function:
    /// every non-entry edge onto one is a boundary exit (tail transfer).
    pub hle_entry_pcs: Option<&'a std::collections::BTreeSet<u32>>,
    pub reloc_regions: Option<&'a [RelocRegion]>,
    pub callee_inline_skip: Option<&'a HashMap<u32, i32>>,
    /// cfg `func ... stack_args:N` (24-bit target, mirrors included): bytes the
    /// callee removes from the caller's stack on return. See Insn::callee_stack_args.
    pub callee_stack_args: Option<&'a HashMap<u32, u8>>,
    pub inline_dispatch_loop_pcs: Option<&'a std::collections::BTreeSet<u32>>,
    pub terminal_jsr_sites: Option<&'a std::collections::BTreeSet<u32>>,
    /// cfg `live_operand` sites (24-bit): immediates read from the ROM image
    /// at run time, so the constant-Z fold must not use their decoded bytes.
    pub live_operand_sites: Option<&'a std::collections::BTreeSet<u32>>,
    /// cfg `mod_hook` sites (24-bit, mirrors included): a mutating host
    /// callback may run before the instruction, so no value fact crosses it.
    pub mod_hook_sites: Option<&'a std::collections::BTreeSet<u32>>,
    /// cfg `mod_hook_target` PCs (24-bit, mirrors included): entered from a
    /// hook redirect as well as their graph predecessors (a hidden join).
    pub mod_hook_target_sites: Option<&'a std::collections::BTreeSet<u32>>,
    /// `brk_rti` sites (24-bit, mirrors included): BRK falls through.
    pub brk_rti_sites: Option<&'a std::collections::BTreeSet<u32>>,
    /// Folded-in process-global the Python decode path read (set_global_inline_skip).
    pub global_inline_skip: Option<&'a HashMap<u32, i32>>,
    /// LLE-first analysis must not guess that a callee preserves M/X.  Stop
    /// the caller graph at an unknown direct call until a later fixed-point
    /// round supplies an exact or multi-mode exit fact.
    pub stop_on_unknown_callee_exit: bool,
    /// Probe decodes only (with `stop_on_unknown_callee_exit` false). The
    /// exit widths discovered so far for each callee whose exit is not yet
    /// proven: the code after such a call is decoded for exactly these widths,
    /// and not at all for a callee with none yet. This is the tabulation
    /// algorithm's summary-edge rule (Reps, Horwitz, Sagiv, POPL 1995): a
    /// return site is reached only through exits already found, and each new
    /// exit is fed back on the next round. `None` keeps the older probe
    /// behaviour (assume the callee returns in the width it was entered with).
    pub callee_exit_discovered: Option<&'a HashMap<(u32, u8, u8), Vec<(u8, u8)>>>,
    /// cfg `longjmp_slot` addresses (16-bit absolute).
    pub longjmp_slots: Option<&'a HashSet<u32>>,
    /// Record every unknown callee exit the decode assumed through in
    /// `unknown_callee_exit_sites`, even when not stopping at it, so the
    /// analyzer can list each assumption the probe made.
    pub record_unknown_callee_exits: bool,
}

/// Exit widths a probe decode may continue with after an unproven call:
/// `None` without a discovered-exit map, else the discovered set (possibly
/// empty, meaning no return has been found yet).
fn discovered_callee_exits(
    env: &DecodeEnv,
    mapping: RomMapping,
    target: u32,
    m: u8,
    x: u8,
) -> Option<Vec<(u8, u8)>> {
    let discovered = env.callee_exit_discovered?;
    let found = discovered.get(&(target, m & 1, x & 1)).or_else(|| {
        execution_mirror_bank(mapping, (target >> 16) & 0xFF)
            .and_then(|_| discovered.get(&(target ^ 0x800000, m & 1, x & 1)))
    });
    Some(found.cloned().unwrap_or_default())
}

/// `indirect_call_tables` value shape: {'base': int, 'count': int, 'kind': str}.
#[derive(Debug, Clone)]
pub struct IndirectCallTable {
    pub base: u32,
    pub count: u32,
    pub kind: String,
}

/// `indirect_dispatch` resolved-site value shape: count + idx_reg + table_bases.
#[derive(Debug, Clone)]
pub struct IndirectDispatchSite {
    pub count: u32,
    pub idx_reg: char,         // 'X' | 'Y'
    pub table_bases: Vec<u32>, // 0..3 entries
    pub ptr_call: bool,
    pub return_pc: Option<u32>,
    pub frame_size: Option<u8>,
    pub pointer_match: bool,
    pub popped_call_frame: bool,
    pub rts_stack: bool,
    pub targets: Vec<u32>,
}

/// Compute (m, x, p_stack) AFTER executing `insn`, given entry state. REP/SEP
/// clear/set M/X per the operand bitmask; PHP pushes the current (m, x); PLP
/// pops and restores it. Other M/X-affecting ops keep the current state.
pub fn post_state(
    insn: &Insn,
    in_m: u8,
    in_x: u8,
    in_p_stack: &[(u8, u8)],
) -> (u8, u8, Vec<(u8, u8)>) {
    let mnem = insn.mnem;
    match mnem {
        "REP" => {
            let m = if insn.operand & 0x20 != 0 { 0 } else { in_m };
            let x = if insn.operand & 0x10 != 0 { 0 } else { in_x };
            (m, x, in_p_stack.to_vec())
        }
        "SEP" => {
            let m = if insn.operand & 0x20 != 0 { 1 } else { in_m };
            let x = if insn.operand & 0x10 != 0 { 1 } else { in_x };
            (m, x, in_p_stack.to_vec())
        }
        "PHP" => {
            if in_p_stack.len() < PHP_STACK_MAX_DEPTH {
                let mut s = in_p_stack.to_vec();
                s.push((in_m, in_x));
                (in_m, in_x, s)
            } else {
                (in_m, in_x, in_p_stack.to_vec())
            }
        }
        "PLP" => {
            if let Some(&(pm, px)) = in_p_stack.last() {
                (pm, px, in_p_stack[..in_p_stack.len() - 1].to_vec())
            } else {
                (in_m, in_x, in_p_stack.to_vec())
            }
        }
        _ => (in_m, in_x, in_p_stack.to_vec()),
    }
}

/// Back-compat: (m, x) without p_stack tracking.
pub fn post_mx(insn: &Insn, in_m: u8, in_x: u8) -> (u8, u8) {
    let (m, x, _) = post_state(insn, in_m, in_x, &[]);
    (m, x)
}

// ── Reloc-aware byte fetch ────────────────────────────────────────────────

/// `addr_to_rom_offset` with the Python AssertionError mapped to `None`: a
/// non-reloc address outside $8000-$FFFF has no LoROM offset.
fn try_rom_offset(
    mapping: RomMapping,
    bank: u32,
    pc16: u32,
    reloc: &[RelocRegion],
) -> Option<usize> {
    if addr_in_reloc_region(bank, pc16, reloc).is_some() {
        return Some(addr_to_rom_offset(mapping, bank, pc16, reloc));
    }
    let a = pc16 & 0xFFFF;
    if is_rom_address(mapping, bank, a) {
        Some(addr_to_rom_offset(mapping, bank, a, reloc))
    } else {
        None
    }
}

// ── Padding / data-region gating ──────────────────────────────────────────

/// True iff the dispatch-table target's bytes look like unmapped ROM padding
/// (all $FF) or cleared region (all $00). Port of `_dispatch_target_is_padding`.
fn dispatch_target_is_padding(
    rom: &[u8],
    mapping: RomMapping,
    bank: u32,
    pc16: u32,
    reloc: &[RelocRegion],
) -> bool {
    const WINDOW: usize = 16;
    let off = match try_rom_offset(mapping, bank, pc16, reloc) {
        Some(o) => o,
        None => return true,
    };
    if !crate::source_reads::available(rom, off + WINDOW) {
        return true;
    }
    let blob = crate::source_reads::slice(rom, off..off + WINDOW);
    if blob.iter().all(|&b| b == 0xFF) {
        return true;
    }
    if blob.iter().all(|&b| b == 0x00) {
        return true;
    }
    false
}

/// True iff (bank, pc16) is inside any cfg `data_region`. Port of
/// `_addr_in_data_regions`.
fn addr_in_data_regions(data_regions: Option<&[(u32, u32, u32)]>, bank: u32, pc16: u32) -> bool {
    let dr = match data_regions {
        Some(d) if !d.is_empty() => d,
        _ => return false,
    };
    let pc16 = pc16 & 0xFFFF;
    let bank = bank & 0xFF;
    for &(b, s, e) in dr {
        if (b & 0xFF) != bank {
            continue;
        }
        if (s & 0xFFFF) <= pc16 && pc16 < (e & 0xFFFF) {
            return true;
        }
    }
    false
}

/// The cfg `data_region` (bank, start, end_excl) covering (bank, pc16), or
/// None. First match in declaration order; region fields compared as
/// declared, like `_data_region_containing`.
fn data_region_containing(
    data_regions: Option<&[(u32, u32, u32)]>,
    bank: u32,
    pc16: u32,
) -> Option<(u32, u32, u32)> {
    let pc16 = pc16 & 0xFFFF;
    data_regions?
        .iter()
        .copied()
        .find(|&(b, s, e)| b == bank && s <= pc16 && pc16 < e)
}

/// The cfg `data_region` that STARTS exactly at (bank, pc16), or None. First
/// match in declaration order. Port of `_data_region_starting_at`.
fn data_region_starting_at(
    data_regions: Option<&[(u32, u32, u32)]>,
    bank: u32,
    pc16: u32,
) -> Option<(u32, u32, u32)> {
    let pc16 = pc16 & 0xFFFF;
    data_regions?
        .iter()
        .copied()
        .find(|&(b, s, _)| b == bank && s == pc16)
}

/// Byte boundary of an inline (JSL/JML dispatch-helper) table declared by a
/// cfg `data_region` that begins exactly at the table and spans a whole
/// number of entries; the smallest such end wins. Port of the Python
/// decoder's `table_end`.
fn declared_inline_table_end(
    data_regions: Option<&[(u32, u32, u32)]>,
    bank: u32,
    tbl_pc: u32,
    entry_size: u32,
) -> Option<u32> {
    data_regions?
        .iter()
        .filter(|&&(b, s, e)| b == bank && s == tbl_pc && e > s && (e - s) % entry_size == 0)
        .map(|&(_, _, e)| e)
        .min()
}

// ── Auto-recovery for indirect dispatch ───────────────────────────────────

/// Resolved indirect-dispatch authorisation (cfg directive or auto-recovered).
struct Auth {
    count: u32,
    idx_reg: char,
    table_bases: Vec<u32>,
    ptr_call: bool,
    return_pc: Option<u32>,
    frame_size: Option<u8>,
    pointer_match: bool,
    popped_call_frame: bool,
    targets: Vec<u32>,
    local_goto: bool,
}

fn is_long_dispatch(insn: &Insn, table_bases: &[u32]) -> bool {
    // Opcode $DC is the three-byte `JML [abs]` form: instruction length is
    // not the target width. Parallel tables with an explicit bank plane and
    // ordinary four-byte JML/JSL encodings are long for the same reason.
    insn.opcode == 0xDC || insn.length == 4 || table_bases.len() == 3
}

/// Walk the dispatch table for a `JMP/JML/JSR (abs,X)`. Port of
/// `_autorecover_indirect_xtable`.
fn autorecover_indirect_xtable(
    rom: &[u8],
    mapping: RomMapping,
    bank: u32,
    insn: &Insn,
    data_regions: Option<&[(u32, u32, u32)]>,
    reloc: &[RelocRegion],
    func_start: u32,
) -> Option<Vec<u32>> {
    let base = insn.operand & 0xFFFF;
    let entry_size: u32 = if is_long_dispatch(insn, &[]) { 3 } else { 2 };
    let max_entries = 256usize;
    // The operand is the address the index is added to, not necessarily
    // entry 0. Where the cfg `data_region` overlay proves the table starts
    // after the operand byte (Yoshi's Island `JSR ($DE84,X)` with its table
    // at $DE85), align the walk to the region; and bound it by the region's
    // end, since an entry past a declared data span is code bytes read as a
    // pointer. Port of the Python `index_bias` / `region_end` logic; the bias
    // itself only matters to codegen, the aligned targets matter here.
    let mut index_bias = 0u32;
    let mut region_end: Option<u32> = None;
    if let Some(region) = data_region_containing(data_regions, bank, base) {
        region_end = Some(region.2);
    } else {
        for delta in 1..entry_size {
            if let Some(region) =
                data_region_starting_at(data_regions, bank, (base + delta) & 0xFFFF)
            {
                index_bias = delta;
                region_end = Some(region.2);
                break;
            }
        }
    }
    let mut entries: Vec<u32> = Vec::new();
    let mut tbl_pc = (base + index_bias) & 0xFFFF;
    let mut nulls_in_a_row = 0;
    let code_boundary: Option<u32> = if base < (func_start & 0xFFFF) {
        Some(func_start & 0xFFFF)
    } else {
        None
    };
    let mut inbank_handler_pcs: Vec<u32> = Vec::new();
    while entries.len() < max_entries {
        if tbl_pc + entry_size - 1 > 0xFFFF {
            break;
        }
        if let Some(cb) = code_boundary {
            if tbl_pc >= cb {
                break;
            }
        }
        if let Some(re) = region_end {
            if tbl_pc + entry_size > re {
                break;
            }
        }
        if inbank_handler_pcs.iter().any(|&h| tbl_pc >= h) {
            break;
        }
        let off = match try_rom_offset(mapping, bank, tbl_pc & 0xFFFF, reloc) {
            Some(o) => o,
            None => break,
        };
        if !crate::source_reads::available(rom, off + (entry_size as usize)) {
            break;
        }
        let addr16 = crate::source_reads::byte(rom, off) as u32
            | ((crate::source_reads::byte(rom, off + 1) as u32) << 8);
        let (eb, full) = if entry_size == 3 {
            let eb = crate::source_reads::byte(rom, off + 2) as u32;
            (eb, (eb << 16) | addr16)
        } else {
            (bank, (bank << 16) | addr16)
        };
        if addr16 == 0 && (entry_size == 2 || eb == 0) {
            nulls_in_a_row += 1;
            if nulls_in_a_row >= 2 {
                if entries.last() == Some(&0) {
                    entries.pop();
                }
                break;
            }
            entries.push(0);
            tbl_pc += entry_size;
            continue;
        }
        nulls_in_a_row = 0;
        if addr16 < 0x8000 {
            break;
        }
        if addr_in_data_regions(data_regions, eb, addr16) {
            break;
        }
        if dispatch_target_is_padding(rom, mapping, eb, addr16, reloc) {
            break;
        }
        entries.push(full);
        if eb == bank && base <= addr16 && addr16 <= 0xFFFF {
            inbank_handler_pcs.push(addr16);
        }
        tbl_pc += entry_size;
    }
    if entries.is_empty() {
        None
    } else {
        Some(entries)
    }
}

/// Recover the same-function stride runway used by Duff-style computed JMPs.
/// Port of Python's `_autorecover_local_stride_runway`.
fn autorecover_local_stride_runway(
    rom: &[u8],
    mapping: RomMapping,
    bank: u32,
    func_start: u32,
    site_pc: u32,
    insn: &Insn,
    end: Option<u32>,
    data_regions: Option<&[(u32, u32, u32)]>,
    reloc: &[RelocRegion],
    barriers: &[Option<&std::collections::BTreeSet<u32>>],
) -> Option<Vec<u32>> {
    if insn.mnem != "JMP" || insn.mode != Mode::Indir || insn.length != 3 {
        return None;
    }
    let dp = insn.operand & 0xFFFF;
    if dp > 0xFF {
        return None;
    }
    let read8 = |pc: u32| -> Option<u8> {
        if !(0x8000..=0xFFFF).contains(&pc) {
            return None;
        }
        let offset = try_rom_offset(mapping, bank, pc, reloc)?;
        crate::source_reads::get_byte(rom, offset).copied()
    };

    let site_pc = site_pc & 0xFFFF;
    let pattern_start = site_pc.checked_sub(17)?;
    if pattern_start < 0x8000 {
        return None;
    }
    let expected = [
        (0, 0x4A),
        (1, 0x85),
        (2, dp as u8),
        (3, 0x4A),
        (4, 0x65),
        (5, dp as u8),
        (6, 0x18),
        (7, 0x69),
        (10, 0x85),
        (11, dp as u8),
        (12, 0xA9),
        (15, 0xE2),
        (16, 0x30),
        (17, 0x6C),
        (18, dp as u8),
        (19, 0x00),
    ];
    if expected
        .iter()
        .any(|&(relative, byte)| read8(pattern_start + relative) != Some(byte))
    {
        return None;
    }
    // The pointer is computed by the pattern's own instructions. A `mod_hook`
    // (or a redirect into the pattern) after its first instruction may change
    // A, D or the slot before the JMP reads it: no target universe is proven.
    if ((pattern_start + 1)..=site_pc).any(|pc16| {
        let pc24 = ((bank & 0xFF) << 16) | pc16;
        barriers
            .iter()
            .any(|b| b.is_some_and(|s| s.contains(&pc24)))
    }) {
        return None;
    }

    let base = read8(pattern_start + 8)? as u32 | ((read8(pattern_start + 9)? as u32) << 8);
    let start = func_start & 0xFFFF;
    if !(0x8000..=0xFFFF).contains(&base)
        || base < start
        || end.is_some_and(|limit| base >= (limit & 0xFFFF))
        || addr_in_data_regions(data_regions, bank, base)
        || dispatch_target_is_padding(rom, mapping, bank, base, reloc)
    {
        return None;
    }

    let mut entries = Vec::new();
    let mut first_store_addr = None;
    for index in 0..4096u32 {
        let target = base + index * 3;
        if target + 2 > 0xFFFF
            || end.is_some_and(|limit| target >= (limit & 0xFFFF))
            || addr_in_data_regions(data_regions, bank, target)
        {
            break;
        }
        let Some(opcode) = read8(target) else {
            break;
        };
        let Some(lo) = read8(target + 1) else {
            break;
        };
        let Some(hi) = read8(target + 2) else {
            break;
        };
        if opcode != 0x8D {
            break;
        }
        let store_addr = lo as u32 | ((hi as u32) << 8);
        match first_store_addr {
            None => first_store_addr = Some(store_addr),
            Some(first) if store_addr != ((first + index * 4) & 0xFFFF) => break,
            _ => {}
        }
        entries.push((bank << 16) | target);
    }
    (entries.len() >= 4).then_some(entries)
}

/// Walk back from func start to find the LDA/STA pairs that compose a DP
/// dispatch pointer. Port of `_autorecover_indirect_dp`.
/// Read N dispatch targets from ROM per an `Auth`. Port of
/// `_resolve_indirect_dispatch_targets`.
fn resolve_indirect_dispatch_targets(
    rom: &[u8],
    mapping: RomMapping,
    bank: u32,
    insn: &Insn,
    count: u32,
    bases: &[u32],
    targets: &[u32],
    reloc: &[RelocRegion],
) -> Option<Vec<u32>> {
    if !targets.is_empty() {
        if targets.len() != count as usize {
            return None;
        }
        return targets
            .iter()
            .copied()
            .map(|target| {
                if target > 0xFFFFFF {
                    None
                } else if target == 0 {
                    // Preserve an explicit null slot instead of turning it
                    // into bank:$0000; every downstream consumer skips zero.
                    Some(0)
                } else if mapping == RomMapping::HiRom && !is_long_dispatch(insn, bases) {
                    // A copied physical contract may name its authored bank;
                    // a near transfer still executes in this bank's PB.
                    Some((bank << 16) | (target & 0xFFFF))
                } else if target > 0xFFFF {
                    Some(target)
                } else {
                    Some((bank << 16) | target)
                }
            })
            .collect();
    }
    if bases.len() >= 2 {
        let lo_base = bases[0] & 0xFFFF;
        let hi_base = bases[1] & 0xFFFF;
        let bk_base = if bases.len() == 3 {
            Some(bases[2] & 0xFFFF)
        } else {
            None
        };
        let mut entries = Vec::new();
        for i in 0..count {
            let lo_off = try_rom_offset(mapping, bank, (lo_base + i) & 0xFFFF, reloc)?;
            let hi_off = try_rom_offset(mapping, bank, (hi_base + i) & 0xFFFF, reloc)?;
            if !crate::source_reads::available(rom, lo_off.max(hi_off) + 1) {
                return None;
            }
            let lo = crate::source_reads::byte(rom, lo_off) as u32;
            let hi = crate::source_reads::byte(rom, hi_off) as u32;
            if let Some(bk) = bk_base {
                let bk_off = try_rom_offset(mapping, bank, (bk + i) & 0xFFFF, reloc)?;
                if !crate::source_reads::available(rom, bk_off + 1) {
                    return None;
                }
                let eb = crate::source_reads::byte(rom, bk_off) as u32;
                entries.push((eb << 16) | (hi << 8) | lo);
            } else {
                entries.push((bank << 16) | (hi << 8) | lo);
            }
        }
        return Some(entries);
    }

    let base = if !bases.is_empty() {
        bases[0] & 0xFFFF
    } else {
        insn.operand & 0xFFFF
    };
    let entry_size: u32 = if is_long_dispatch(insn, bases) { 3 } else { 2 };
    let mut entries = Vec::new();
    let mut tbl_pc = base;
    for _ in 0..count {
        if tbl_pc + entry_size - 1 > 0xFFFF {
            return None;
        }
        let off = try_rom_offset(mapping, bank, tbl_pc & 0xFFFF, reloc)?;
        if !crate::source_reads::available(rom, off + (entry_size as usize)) {
            return None;
        }
        let addr16 = crate::source_reads::byte(rom, off) as u32
            | ((crate::source_reads::byte(rom, off + 1) as u32) << 8);
        if entry_size == 3 {
            let eb = crate::source_reads::byte(rom, off + 2) as u32;
            entries.push((eb << 16) | addr16);
        } else {
            entries.push((bank << 16) | addr16);
        }
        tbl_pc += entry_size;
    }
    Some(entries)
}

// ── Successor labelling ───────────────────────────────────────────────────

/// Return the hardware RTS destination for `PEA <ret-1>; JMP (ptr)`.
fn pea_ptrcall_return_pc(
    rom: &[u8],
    mapping: RomMapping,
    bank: u32,
    pc: u32,
    fallback_next: u32,
    reloc: &[RelocRegion],
) -> u32 {
    let prev_pc = pc.wrapping_sub(3) & 0xFFFF;
    let Some(off) = try_rom_offset(mapping, bank, prev_pc, reloc) else {
        return fallback_next & 0xFFFF;
    };
    if !crate::source_reads::available(rom, off + 3) || crate::source_reads::byte(rom, off) != 0xF4
    {
        return fallback_next & 0xFFFF;
    }
    let pea_operand = crate::source_reads::byte(rom, off + 1) as u32
        | ((crate::source_reads::byte(rom, off + 2) as u32) << 8);
    (pea_operand + 1) & 0xFFFF
}

/// Compute (DecodeKey, edge_kind) successor tuples for one decoded insn. Port of
/// `_labeled_successors`.
fn labeled_successors(
    insn: &Insn,
    key: &DecodeKey,
    bank: u32,
    env: &DecodeEnv,
    _rom: &[u8],
    unknown_callee_exit_sites: &mut Vec<(u32, u32, u8, u8)>,
) -> Vec<(DecodeKey, &'static str)> {
    let mapping = env.rom_mapping;
    let (post_m, post_x, post_p_stack) = post_state(insn, key.m, key.x, &key.p_stack);
    let pc = insn.addr & 0xFFFF;
    let next_pc = (pc + insn.length as u32) & 0xFFFF;
    let mnem = insn.mnem;

    if mnem == "BRK"
        && env
            .brk_rti_sites
            .is_some_and(|s| s.contains(&(insn.addr & 0xFFFFFF)))
    {
        // brk_rti: the round trip through a bare RTI returns past the
        // signature byte with P restored -- widths and PHP stack unchanged.
        return vec![(
            DecodeKey::with_stack(addr24(bank, next_pc), key.m, key.x, key.p_stack.clone()),
            "fall",
        )];
    }
    if is_terminator(mnem) {
        return vec![];
    }
    if mnem == "BRA" || mnem == "BRL" {
        return vec![(
            DecodeKey::with_stack(addr24(bank, insn.operand), post_m, post_x, post_p_stack),
            "jump",
        )];
    }
    if is_cond_branch(mnem) {
        return vec![
            (
                DecodeKey::with_stack(addr24(bank, next_pc), post_m, post_x, post_p_stack.clone()),
                "fall",
            ),
            (
                DecodeKey::with_stack(addr24(bank, insn.operand), post_m, post_x, post_p_stack),
                "jump",
            ),
        ];
    }
    if mnem == "JMP" {
        if insn.mode == Mode::Abs {
            return vec![(
                DecodeKey::with_stack(addr24(bank, insn.operand), post_m, post_x, post_p_stack),
                "jump",
            )];
        }
        if insn.mode == Mode::Long {
            // JML is a cross-routine tail transfer even when its explicit
            // bank byte happens to equal the current bank. The program
            // analyzer records a direct-tail demand; importing the target
            // body here would merge two ABI/exit domains.
            return vec![];
        }
        return vec![];
    }

    if mnem == "JSR" || mnem == "JSL" {
        if insn.terminal_jsr {
            return vec![];
        }
        let (mut ret_m, mut ret_x) = (post_m, post_x);
        let target_pc24: Option<u32> =
            if mnem == "JSR" && insn.length == 3 && insn.mode != Mode::IndirX {
                Some(addr24(bank, insn.operand & 0xFFFF))
            } else if mnem == "JSL" {
                Some(insn.operand & 0xFFFFFF)
            } else {
                None
            };
        let mut eff_next_pc = next_pc;
        let skip_map = env.callee_inline_skip.or(env.global_inline_skip);
        if let (Some(map), Some(tp)) = (skip_map, target_pc24) {
            crate::source_reads::fact("inline", tp, post_m, post_x);
            let mut skip = map.get(&tp).copied();
            if skip.is_none() {
                let tbank = (tp >> 16) & 0xFF;
                if execution_mirror_bank(mapping, tbank).is_some() {
                    skip = map.get(&(tp ^ 0x800000)).copied();
                }
            }
            if let Some(s) = skip {
                if s != 0 {
                    eff_next_pc = (((next_pc as i64) + s as i64) & 0xFFFF) as u32;
                }
            }
        }
        let mut callee_exit_known = false;
        if let Some(cem) = env.callee_exit_mx {
            if let Some(tp) = target_pc24 {
                crate::source_reads::fact("exit", tp, post_m, post_x);
                let mut hit = cem.get(&(tp, post_m, post_x)).copied();
                if hit.is_none() {
                    let tbank = (tp >> 16) & 0xFF;
                    if execution_mirror_bank(mapping, tbank).is_some() {
                        hit = cem.get(&(tp ^ 0x800000, post_m, post_x)).copied();
                    }
                }
                if let Some((em, ex)) = hit {
                    ret_m = em & 1;
                    ret_x = ex & 1;
                    callee_exit_known = true;
                }
            }
        }
        if let (Some(tp), Some(cmm)) = (target_pc24, env.callee_exit_mx_modes) {
            if !callee_exit_known {
                let mut mode_set: Option<Vec<(u8, u8)>> = cmm.get(&(tp, post_m, post_x)).cloned();
                if mode_set.is_none() {
                    let tbank = (tp >> 16) & 0xFF;
                    if execution_mirror_bank(mapping, tbank).is_some() {
                        mode_set = cmm.get(&(tp ^ 0x800000, post_m, post_x)).cloned();
                    }
                }
                if let Some(v) = mode_set {
                    let mut pairs: Vec<(u8, u8)> = v.iter().map(|&(m, x)| (m & 1, x & 1)).collect();
                    pairs.sort();
                    pairs.dedup();
                    if pairs.is_empty() {
                        // A proven empty exit set means the callee never
                        // resumes this call site. This is a terminal edge,
                        // not an unknown return width.
                        return vec![];
                    }
                    let mut succs = Vec::new();
                    for (em, ex) in pairs {
                        succs.push((
                            DecodeKey::with_stack(
                                addr24(bank, eff_next_pc),
                                em,
                                ex,
                                post_p_stack.clone(),
                            ),
                            "fall",
                        ));
                    }
                    if !succs.is_empty() {
                        return succs;
                    }
                }
            }
        }
        if !callee_exit_known {
            if let Some(target_pc24) = target_pc24 {
                if env.stop_on_unknown_callee_exit || env.record_unknown_callee_exits {
                    let item = (insn.addr & 0xFFFFFF, target_pc24, post_m & 1, post_x & 1);
                    if !unknown_callee_exit_sites.contains(&item) {
                        unknown_callee_exit_sites.push(item);
                    }
                }
                if env.stop_on_unknown_callee_exit {
                    return vec![];
                }
                if let Some(mut found) =
                    discovered_callee_exits(env, mapping, target_pc24, post_m, post_x)
                {
                    found.sort();
                    found.dedup();
                    return found
                        .into_iter()
                        .map(|(em, ex)| {
                            (
                                DecodeKey::with_stack(
                                    addr24(bank, eff_next_pc),
                                    em & 1,
                                    ex & 1,
                                    post_p_stack.clone(),
                                ),
                                "fall",
                            )
                        })
                        .collect();
                }
            }
        }
        return vec![(
            DecodeKey::with_stack(addr24(bank, eff_next_pc), ret_m, ret_x, post_p_stack),
            "fall",
        )];
    }

    vec![(
        DecodeKey::with_stack(addr24(bank, next_pc), post_m, post_x, post_p_stack),
        "fall",
    )]
}

// ── Main worklist walk ────────────────────────────────────────────────────

/// Decode a function starting at (bank, start) with entry (m, x) state. Port of
/// `_decode_function_uncached`.
pub fn decode_function(
    rom: &[u8],
    bank: u32,
    start: u32,
    entry_m: u8,
    entry_x: u8,
    end: Option<u32>,
    env: &DecodeEnv,
) -> FunctionDecodeGraph {
    // An RTS that pops a word this function pushed (PEA <cont-1> ... RTS, or
    // a cfg `rtsstack` PHA) is a local goto, not a return. Which RTSes do
    // that is a property of the decoded graph, so decode, solve the pushed
    // words, and decode again with those RTSes as gotos until the set is
    // stable. A set that keeps changing is abandoned: those RTSes stay
    // returns and the variant keeps its unproven-nonlocal-return dependency.
    let mut rts_gotos: HashMap<DecodeKey, Vec<u32>> = HashMap::new();
    let mut rts_rounds = 0usize;
    let mut rts_abandoned = false;
    loop {
        let graph = decode_function_pass(rom, bank, start, entry_m, entry_x, end, env, &rts_gotos);
        let mut changed = false;
        if !rts_abandoned {
            let found = rts_continuation_targets(&graph, env);
            if found != rts_gotos {
                rts_rounds += 1;
                if rts_rounds > RTS_GOTO_MAX_ROUNDS {
                    rts_abandoned = true;
                    rts_gotos.clear();
                } else {
                    rts_gotos = found;
                }
                changed = true;
            }
        }
        if !changed {
            return graph;
        }
    }
}

/// Re-decode rounds allowed for the pushed-continuation RTS set to settle.
const RTS_GOTO_MAX_ROUNDS: usize = 16;

#[allow(clippy::too_many_arguments)]
fn decode_function_pass(
    rom: &[u8],
    bank: u32,
    start: u32,
    entry_m: u8,
    entry_x: u8,
    end: Option<u32>,
    env: &DecodeEnv,
    rts_gotos: &HashMap<DecodeKey, Vec<u32>>,
) -> FunctionDecodeGraph {
    let mapping = env.rom_mapping;
    let reloc: &[RelocRegion] = env.reloc_regions.unwrap_or(&[]);
    let data_regions = env.data_regions;
    let max_insns = env.max_insns.unwrap_or(4096);

    let entry_m = entry_m & 1;
    let entry_x = entry_x & 1;
    let entry_key = DecodeKey::new(addr24(bank, start), entry_m, entry_x);
    let mut graph = FunctionDecodeGraph::new(entry_key.clone());
    graph.rom_mapping = mapping;

    let mut inline_loop_sites: HashSet<u32> = HashSet::new();
    if let Some(s) = env.inline_dispatch_loop_pcs {
        for &p in s {
            inline_loop_sites.insert(p & 0xFFFF);
        }
    }
    let mut inline_pcs: HashSet<u32> = HashSet::new();

    // (key, edge_kind, pred_pc). pred_pc = -1 for the entry seed.
    let mut worklist: Vec<(DecodeKey, &'static str, i64)> = vec![(entry_key, "entry", -1)];

    while let Some((key, edge_kind, pred_pc)) = worklist.pop() {
        if graph.len() >= max_insns {
            panic!(
                "v2 decoder exceeded max_insns={max_insns} at ${:06X}",
                addr24(bank, start)
            );
        }
        if graph.contains(&key) {
            continue;
        }
        let pc = key.pc & 0xFFFF;

        let pred_in_territory = pred_pc >= 0 && inline_pcs.contains(&((pred_pc as u32) & 0xFFFF));
        if pred_in_territory {
            inline_pcs.insert(pc);
        }

        // Boundary-crossing fall-through past end:.
        if let Some(end_v) = end {
            if pc >= end_v && edge_kind == "fall" && pred_pc >= 0 && (pred_pc as u32) < end_v {
                let boundary = (addr24(bank, pred_pc as u32), key.clone());
                if !graph.boundary_exits.contains(&boundary) {
                    graph.boundary_exits.push(boundary);
                }
                continue;
            }
        }
        // An HLE-replaced PC is never part of another function's body: every
        // edge onto it (jump, fall-through, local computed goto, imported
        // territory, inside an explicit end: range) is a tail transfer to its
        // host stub. Mirrors the Python decoder's identical gate.
        if let Some(hle) = env.hle_entry_pcs {
            if edge_kind != "entry" && pc != (start & 0xFFFF) && hle.contains(&pc) {
                let boundary = (addr24(bank, (pred_pc as u32) & 0xFFFF), key.clone());
                if !graph.boundary_exits.contains(&boundary) {
                    graph.boundary_exits.push(boundary);
                }
                continue;
            }
        }
        // Jump edge onto a named sibling function entry. Not while this path
        // holds a PHP the sibling will PLP: `PHP; SEP #$30; ...; BRA Common`
        // where Common ends `PLP; RTL` (Super Metroid's QueueSfxN_MaxK ->
        // QueueSfxN_Internal). Split there, the sibling pops a P it never
        // pushed and its exit width is unknowable; decoded through, the PLP
        // restores the tracked entry width exactly.
        if let Some(sib) = env.sibling_entry_pcs {
            if edge_kind == "jump"
                && sib.contains(&pc)
                && !pred_in_territory
                && key.p_stack.is_empty()
                && !pending_local_push(&graph, addr24(bank, pred_pc as u32))
            {
                let boundary = (addr24(bank, pred_pc as u32), key.clone());
                if !graph.boundary_exits.contains(&boundary) {
                    graph.boundary_exits.push(boundary);
                }
                continue;
            }
        }
        // Address-range gate.
        let in_reloc = addr_in_reloc_region(bank, pc, reloc).is_some();
        if !in_reloc && !is_rom_address(mapping, bank, pc) {
            continue;
        }
        let offset = match try_rom_offset(mapping, bank, pc, reloc) {
            Some(o) => o,
            None => continue,
        };
        if !crate::source_reads::available(rom, offset + 1)
            || (!in_reloc
                && env
                    .rom_image_size
                    .is_some_and(|size| !crate::source_reads::original_available(size, offset + 1)))
        {
            continue;
        }
        if addr_in_data_regions(data_regions, bank, pc) {
            graph.data_region_exec_pcs.insert(addr24(bank, pc));
        }

        // Every opcode is defined; decode_insn refuses only an instruction cut off by the end of the image or
        // running past $FFFF. Like an address outside ROM, it is left to the interpreter.
        let mut insn = match decode_insn(rom, offset, pc, bank, key.m, key.x) {
            Some(insn) => insn,
            None => continue,
        };
        // A conditional branch arm that enters authority-declared data at a
        // BRK byte executes that byte as a software interrupt: the
        // assertion-trap idiom `BPL +; db $00; +:` (Super Metroid
        // PrepareBitAccess). BRK is a terminator, so the trap ends this arm,
        // and like a cfg data region reached by control flow
        // (data_region_exec_pcs) it is executed exactly in the interpreter
        // rather than poisoning the function. Its signature byte is never an
        // instruction start of this path, so it may overlap the authority's
        // next instruction. Only a Bcc arm qualifies: the continuation of a
        // JSR/JSL that lands on data is the callee's inline arguments
        // (DecompressToMem's `JSL $80B0FF; dl src`), not a reachable BRK.
        // Entry at data, any other predecessor or opcode, and a decode that
        // runs from a code start into data remain authority conflicts.
        let pred_is_cond_branch = pred_pc >= 0
            && try_rom_offset(mapping, bank, (pred_pc as u32) & 0xFFFF, reloc)
                .and_then(|o| crate::source_reads::get_byte(rom, o).copied())
                .is_some_and(|op| {
                    matches!(op, 0x10 | 0x30 | 0x50 | 0x70 | 0x90 | 0xB0 | 0xD0 | 0xF0)
                });
        let authority_data_trap = pred_is_cond_branch
            && insn.mnem == "BRK"
            && env
                .authority_data
                .and_then(|data| data.get(&bank))
                .is_some_and(|mask| mask[pc as usize]);
        if authority_data_trap {
            graph.data_region_exec_pcs.insert(addr24(bank, pc));
        } else if env
            .authority_data
            .and_then(|data| data.get(&bank))
            .is_some_and(|mask| {
                (pc..(pc + insn.length as u32).min(0x10000)).any(|p| mask[p as usize])
            })
        {
            graph.authority_conflict = true;
            graph
                .authority_conflict_sites
                .push((addr24(bank, pc), key.m, key.x, pred_pc));
            continue;
        }
        if let Some(authority) = env.authority_bytes.filter(|_| !authority_data_trap) {
            let size = insn.length as usize;
            if authority.get(&key.pc).is_some_and(|raw| {
                raw.len() != size
                    || crate::source_reads::get_slice(rom, offset..offset + size)
                        != Some(raw.as_slice())
            }) || (1..size).any(|n| {
                authority
                    .get(&(key.pc + n as u32))
                    .is_some_and(|r| !r.is_empty())
            }) {
                graph.authority_conflict = true;
                graph
                    .authority_conflict_sites
                    .push((addr24(bank, pc), key.m, key.x, pred_pc));
                continue;
            }
        }
        insn.m_flag = key.m;
        insn.x_flag = key.x;
        if env
            .terminal_jsr_sites
            .is_some_and(|sites| sites.contains(&(insn.addr & 0xFFFFFF)))
        {
            assert!(
                insn.mnem == "JSR" && insn.mode != Mode::IndirX && insn.length == 3,
                "terminal_jsr at ${:06X} does not name a direct three-byte JSR",
                insn.addr & 0xFFFFFF
            );
            insn.terminal_jsr = true;
        }
        if let Some(args) = env.callee_stack_args {
            let target = if insn.mnem == "JSL" {
                Some(insn.operand & 0xFFFFFF)
            } else if insn.mnem == "JSR" && insn.length == 3 && insn.mode != Mode::IndirX {
                Some(addr24(bank, insn.operand & 0xFFFF))
            } else {
                None
            };
            if let Some(n) = target.and_then(|t| args.get(&t)) {
                insn.callee_stack_args = *n;
            }
        }

        // JSL/JML dispatch-helper table.
        let is_jsl_or_jml = insn.mnem == "JSL" || (insn.mnem == "JMP" && insn.length == 4);
        let helper_kind: Option<String> = if is_jsl_or_jml {
            if env.dispatch_helpers.is_some() {
                crate::source_reads::fact("helper", insn.operand, key.m, key.x);
            }
            env.dispatch_helpers
                .and_then(|m| m.get(&(insn.operand & 0xFFFFFF)).cloned())
        } else {
            None
        };
        if let Some(hk) = helper_kind {
            let entry_size: u32 = if hk == "long" { 3 } else { 2 };
            let mut entries: Vec<u32> = Vec::new();
            let mut tbl_pc = (pc + insn.length as u32) & 0xFFFF;
            // A data region beginning exactly at the inline table supplies
            // its byte boundary. An unused slot targeting data inside that
            // boundary is not the end of the table (SMW sprite $36 precedes
            // valid sprites $37..$C8). Keep its index/target, while the
            // normal data-region gate still prevents compiling that target as
            // code. Port of the Python decoder's `table_end`.
            let table_end = declared_inline_table_end(data_regions, bank, tbl_pc, entry_size);
            while entries.len() < 256 && tbl_pc + entry_size - 1 <= 0xFFFF {
                if let Some(te) = table_end {
                    if tbl_pc + entry_size > te {
                        break;
                    }
                }
                // Bound the inline dispatch table at the next declared function
                // entry. A sibling entry marks the start of the following
                // routine, so its bytes cannot also be table data; without this
                // bound the scan runs into that routine and misreads its opening
                // instructions as extra table entries (e.g. SMW
                // ProcessPlayerAnimation JSL ExecutePtr $00C595: 14 real entries
                // $C599..$C5B4, otherwise 2 more are read from
                // PlayerState0B_RescuedPeach $C5B5, corrupting the dispatch and
                // fabricating targets $DE9C/$9C13). This can only tighten the
                // scan; a spuriously short table simply routes uncovered indices
                // to the interpreter.
                if !entries.is_empty() {
                    if let Some(sib) = env.sibling_entry_pcs {
                        if sib.contains(&(tbl_pc & 0xFFFF)) {
                            break;
                        }
                    }
                }
                let tbl_off = match try_rom_offset(mapping, bank, tbl_pc, reloc) {
                    Some(o) => o,
                    None => break,
                };
                if !crate::source_reads::available(rom, tbl_off + (entry_size as usize)) {
                    break;
                }
                let lo = crate::source_reads::byte(rom, tbl_off) as u32;
                let hi = crate::source_reads::byte(rom, tbl_off + 1) as u32;
                let addr16 = lo | (hi << 8);
                if hk == "long" {
                    let eb = crate::source_reads::byte(rom, tbl_off + 2) as u32;
                    if addr16 == 0 && eb == 0 {
                        entries.push(0);
                        tbl_pc += entry_size;
                        continue;
                    }
                    if addr16 < 0x8000 && addr_in_reloc_region(eb, addr16, reloc).is_none() {
                        break;
                    }
                    let is_valid_lorom_bank = !(0x40..0x80).contains(&eb);
                    if !is_valid_lorom_bank {
                        break;
                    }
                    if dispatch_target_is_padding(rom, mapping, eb, addr16, reloc) {
                        break;
                    }
                    if addr_in_data_regions(data_regions, eb, addr16) {
                        graph
                            .dispatch_targets_suppressed
                            .push(DispatchTargetSuppressed {
                                site_pc24: (bank << 16) | pc,
                                target_pc24: (eb << 16) | addr16,
                                reason: "data_region".to_string(),
                                table_index: entries.len() as u32,
                            });
                        if table_end.is_none() {
                            break;
                        }
                    }
                    entries.push((eb << 16) | addr16);
                } else {
                    if addr16 == 0 {
                        entries.push(0);
                        tbl_pc += entry_size;
                        continue;
                    }
                    if addr16 < 0x8000 && addr_in_reloc_region(bank, addr16, reloc).is_none() {
                        break;
                    }
                    if dispatch_target_is_padding(rom, mapping, bank, addr16, reloc) {
                        break;
                    }
                    if addr_in_data_regions(data_regions, bank, addr16) {
                        graph
                            .dispatch_targets_suppressed
                            .push(DispatchTargetSuppressed {
                                site_pc24: (bank << 16) | pc,
                                target_pc24: (bank << 16) | addr16,
                                reason: "data_region".to_string(),
                                table_index: entries.len() as u32,
                            });
                        if table_end.is_none() {
                            break;
                        }
                    }
                    entries.push(addr16);
                }
                tbl_pc += entry_size;
            }
            if !entries.is_empty() {
                insn.dispatch_entries = Some(entries);
                insn.dispatch_kind = Some(hk);
                graph.insert(DecodedInsn {
                    key,
                    insn,
                    successors: vec![],
                });
                continue;
            }
        }

        // cfg/auto indirect_dispatch for JMP/JML indirect.
        if insn.mnem == "JMP" && (insn.mode == Mode::Indir || insn.mode == Mode::IndirX) {
            let site_pc24 = (bank << 16) | pc;
            let mut auth: Option<Auth> =
                env.indirect_dispatch
                    .and_then(|m| m.get(&site_pc24))
                    .map(|s| Auth {
                        count: s.count,
                        idx_reg: s.idx_reg,
                        table_bases: s.table_bases.clone(),
                        ptr_call: s.ptr_call,
                        return_pc: s.return_pc,
                        frame_size: s.frame_size,
                        pointer_match: s.pointer_match,
                        popped_call_frame: s.popped_call_frame,
                        targets: s.targets.clone(),
                        local_goto: false,
                    });
            if auth.is_none() && insn.mode == Mode::IndirX {
                if let Some(entries) = autorecover_indirect_xtable(
                    rom,
                    mapping,
                    bank,
                    &insn,
                    data_regions,
                    reloc,
                    start,
                ) {
                    auth = Some(Auth {
                        count: entries.len() as u32,
                        idx_reg: 'X',
                        table_bases: vec![],
                        ptr_call: false,
                        return_pc: None,
                        frame_size: None,
                        pointer_match: false,
                        popped_call_frame: false,
                        // Preserve tolerated null slots; re-reading only the
                        // count would turn raw $0000 into bank:$0000.
                        targets: entries,
                        local_goto: false,
                    });
                }
            }
            if auth.is_none() && insn.mode == Mode::Indir {
                let dp_op = insn.operand & 0xFFFF;
                if dp_op <= 0x00FF {
                    if let Some(targets) = pointer_recovery::recover(
                        rom,
                        mapping,
                        &graph,
                        &key,
                        dp_op,
                        insn.opcode == 0xDC,
                        data_regions,
                        reloc,
                        env.mod_hook_sites,
                        env.mod_hook_target_sites,
                    ) {
                        auth = Some(Auth {
                            count: targets.len() as u32,
                            idx_reg: 'X',
                            table_bases: vec![],
                            ptr_call: false,
                            return_pc: None,
                            frame_size: None,
                            pointer_match: true,
                            popped_call_frame: false,
                            targets,
                            local_goto: false,
                        });
                    }
                }
            }
            if auth.is_none() && insn.mode == Mode::Indir && (insn.operand & 0xFFFF) >= 0x8000 {
                let tbl_pc = insn.operand & 0xFFFF;
                let need = if is_long_dispatch(&insn, &[]) {
                    3usize
                } else {
                    2usize
                };
                let rom_ok = match try_rom_offset(mapping, bank, tbl_pc, reloc) {
                    Some(tbl_off) => crate::source_reads::available(rom, tbl_off + need),
                    None => false,
                };
                if rom_ok {
                    let tbl_off = try_rom_offset(mapping, bank, tbl_pc, reloc).unwrap();
                    let tgt16 = crate::source_reads::byte(rom, tbl_off) as u32
                        | ((crate::source_reads::byte(rom, tbl_off + 1) as u32) << 8);
                    // A 24-bit `JML [abs]` pointer names its own bank; gate
                    // the target where it actually lives (as the Python
                    // decoder does), not in the site's bank.
                    let tgt_bank = if need == 3 {
                        crate::source_reads::byte(rom, tbl_off + 2) as u32
                    } else {
                        bank
                    };
                    if tgt16 >= 0x8000
                        && !addr_in_data_regions(data_regions, tgt_bank, tgt16)
                        && !dispatch_target_is_padding(rom, mapping, tgt_bank, tgt16, reloc)
                    {
                        auth = Some(Auth {
                            count: 1,
                            idx_reg: 'X',
                            table_bases: vec![tbl_pc],
                            ptr_call: false,
                            return_pc: None,
                            frame_size: None,
                            pointer_match: false,
                            popped_call_frame: false,
                            targets: vec![],
                            local_goto: false,
                        });
                    }
                }
            }
            if auth.is_none() && insn.mode == Mode::Indir {
                if let Some(entries) = autorecover_local_stride_runway(
                    rom,
                    mapping,
                    bank,
                    start,
                    pc,
                    &insn,
                    end,
                    data_regions,
                    reloc,
                    &[env.mod_hook_sites, env.mod_hook_target_sites],
                ) {
                    auth = Some(Auth {
                        count: entries.len() as u32,
                        idx_reg: 'X',
                        table_bases: vec![insn.operand & 0xFFFF],
                        ptr_call: false,
                        return_pc: None,
                        frame_size: None,
                        pointer_match: false,
                        popped_call_frame: false,
                        targets: entries,
                        local_goto: true,
                    });
                }
            }
            if let Some(auth) = auth {
                if let Some(entries) = resolve_indirect_dispatch_targets(
                    rom,
                    mapping,
                    bank,
                    &insn,
                    auth.count,
                    &auth.table_bases,
                    &auth.targets,
                    reloc,
                ) {
                    insn.dispatch_entries = Some(entries.clone());
                    insn.dispatch_kind = Some(
                        if is_long_dispatch(&insn, &auth.table_bases) {
                            "long"
                        } else {
                            "short"
                        }
                        .to_string(),
                    );
                    insn.dispatch_idx_reg = Some(auth.idx_reg);
                    insn.dispatch_table_bases = if auth.pointer_match || auth.ptr_call {
                        vec![insn.operand & 0xFFFF]
                    } else {
                        auth.table_bases.clone()
                    };
                    insn.dispatch_local_goto = auth.local_goto;
                    insn.dispatch_call = auth.ptr_call;
                    insn.dispatch_pointer_match = auth.pointer_match;
                    insn.dispatch_popped_call_frame = auth.popped_call_frame;
                    if auth.ptr_call {
                        insn.dispatch_consumed_stack_bytes = auth.frame_size.unwrap_or_else(|| {
                            if is_long_dispatch(&insn, &auth.table_bases) {
                                3
                            } else {
                                2
                            }
                        });
                    }
                    if inline_loop_sites.contains(&pc) {
                        insn.inline_dispatch_loop = true;
                        inline_pcs.insert(pc);
                    }
                    let site_m = insn.m_flag & 1;
                    let site_x = insn.x_flag & 1;
                    let mut extra_succs: Vec<(DecodeKey, &'static str)> = Vec::new();
                    // Ptrcall handlers are separate call demands. Importing
                    // their RTSes contaminates this routine's exit widths.
                    if !auth.ptr_call {
                        for &e in &entries {
                            if e == 0 {
                                continue;
                            }
                            let eb = (e >> 16) & 0xFF;
                            let e16 = e & 0xFFFF;
                            if eb == bank
                                && ((0x8000..=0xFFFF).contains(&e16)
                                    || addr_in_reloc_region(eb, e16, reloc).is_some())
                            {
                                extra_succs.push((
                                    DecodeKey::new(addr24(eb, e16), site_m, site_x),
                                    "jump",
                                ));
                            }
                        }
                    }
                    let succ: Vec<DecodeKey> = if auth.ptr_call {
                        let next_pc = auth.return_pc.unwrap_or_else(|| {
                            pea_ptrcall_return_pc(
                                rom,
                                mapping,
                                bank,
                                pc,
                                (pc + insn.length as u32) & 0xFFFF,
                                reloc,
                            )
                        }) & 0xFFFF;
                        let mut return_modes = HashSet::new();
                        let mut missing_targets = Vec::new();
                        for &entry in &entries {
                            if entry == 0 {
                                continue;
                            }
                            let target = if insn.dispatch_kind.as_deref() == Some("long") {
                                entry & 0xFFFFFF
                            } else {
                                addr24(bank, entry & 0xFFFF)
                            };
                            match lookup_exit_mx_modes(
                                mapping,
                                env.callee_exit_mx,
                                env.callee_exit_mx_modes,
                                target,
                                site_m,
                                site_x,
                            ) {
                                Some(modes) => return_modes.extend(modes),
                                None => missing_targets.push(target),
                            }
                        }
                        if !missing_targets.is_empty()
                            && (env.stop_on_unknown_callee_exit || env.record_unknown_callee_exits)
                        {
                            for &target in &missing_targets {
                                let item = (insn.addr & 0xFFFFFF, target, site_m, site_x);
                                if !graph.unknown_callee_exit_sites.contains(&item) {
                                    graph.unknown_callee_exit_sites.push(item);
                                }
                            }
                        }
                        if missing_targets.is_empty() || !env.stop_on_unknown_callee_exit {
                            for &target in &missing_targets {
                                match discovered_callee_exits(env, mapping, target, site_m, site_x)
                                {
                                    Some(found) => return_modes.extend(found),
                                    None => {
                                        return_modes.insert((site_m, site_x));
                                    }
                                }
                            }
                            if return_modes.is_empty() && env.callee_exit_discovered.is_none() {
                                return_modes.insert((site_m, site_x));
                            }
                            let mut modes: Vec<_> = return_modes.into_iter().collect();
                            modes.sort();
                            for (m, x) in modes {
                                extra_succs.push((
                                    DecodeKey::with_stack(
                                        addr24(bank, next_pc),
                                        m,
                                        x,
                                        key.p_stack.clone(),
                                    ),
                                    "fall",
                                ));
                            }
                        }
                        extra_succs.iter().map(|(next, _)| next.clone()).collect()
                    } else {
                        extra_succs.iter().map(|(k, _)| k.clone()).collect()
                    };
                    graph.insert(DecodedInsn {
                        key,
                        insn,
                        successors: succ,
                    });
                    for (s, sk) in extra_succs {
                        if !graph.contains(&s) {
                            worklist.push((s, sk, pc as i64));
                        }
                    }
                    continue;
                }
            }
        }

        // Unresolved indirect JMP/JML (or hle_dispatch-claimed).
        if insn.mnem == "JMP" && (insn.mode == Mode::Indir || insn.mode == Mode::IndirX) {
            let mnem_s = insn.mnem.to_string();
            let mode = insn.mode;
            let operand = insn.operand & 0xFFFFFF;
            let (km, kx) = (key.m, key.x);
            graph.insert(DecodedInsn {
                key,
                insn,
                successors: vec![],
            });
            if let Some(hd) = env.hle_dispatch {
                if hd.contains_key(&pc) {
                    continue;
                }
            }
            graph.unresolved_indirects.push(UnresolvedIndirect {
                site_pc24: (bank << 16) | pc,
                mnem: mnem_s,
                mode,
                operand,
                function_entry_pc24: addr24(bank, start),
                entry_m: km,
                entry_x: kx,
            });
            continue;
        }

        // RTS that pops a word this function pushed (see decode_function):
        // a value-matched local goto to popped+1. Widths and the PHP stack
        // carry over unchanged; the two popped bytes leave the local frame.
        if insn.mnem == "RTS" {
            if let Some(targets) = rts_gotos.get(&key) {
                insn.dispatch_entries = Some(targets.clone());
                insn.dispatch_kind = Some("short".to_string());
                insn.dispatch_idx_reg = Some('X');
                insn.dispatch_terminal = true;
                insn.dispatch_local_goto = true;
                insn.dispatch_rts_pop = true;
                let successors: Vec<DecodeKey> = targets
                    .iter()
                    .map(|&target| DecodeKey::with_stack(target, key.m, key.x, key.p_stack.clone()))
                    .collect();
                graph.insert(DecodedInsn {
                    key: key.clone(),
                    insn,
                    successors: successors.clone(),
                });
                for successor in successors {
                    if !graph.contains(&successor) {
                        worklist.push((successor, "dispatch", pc as i64));
                    }
                }
                continue;
            }
        }

        // Explicit PEI;RTS internal computed transfer. DKC2 stores a
        // return-address-minus-one in DP, PEI pushes it, and the following
        // RTS jumps to one of the finite cfg targets. This is a same-function
        // goto: it creates no whole-program call demand and preserves M/X.
        if insn.mnem == "PEI" {
            let site_pc24 = (bank << 16) | pc;
            if let Some(site) = env
                .indirect_dispatch
                .and_then(|m| m.get(&site_pc24))
                .filter(|site| site.rts_stack)
            {
                if let Some(entries) = resolve_indirect_dispatch_targets(
                    rom,
                    mapping,
                    bank,
                    &insn,
                    site.count,
                    &site.table_bases,
                    &site.targets,
                    reloc,
                ) {
                    insn.dispatch_entries = Some(entries.clone());
                    insn.dispatch_kind = Some("short".to_string());
                    insn.dispatch_idx_reg = Some('X');
                    insn.dispatch_terminal = true;
                    insn.dispatch_local_goto = true;
                    insn.dispatch_stack_pointer = true;
                    let site_m = insn.m_flag & 1;
                    let site_x = insn.x_flag & 1;
                    let mut labeled_succ = Vec::new();
                    for &entry in &entries {
                        if entry == 0 {
                            continue;
                        }
                        let eb = (entry >> 16) & 0xFF;
                        let e16 = entry & 0xFFFF;
                        if eb == bank
                            && ((0x8000..=0xFFFF).contains(&e16)
                                || addr_in_reloc_region(eb, e16, reloc).is_some())
                        {
                            labeled_succ.push((
                                DecodeKey::new(addr24(eb, e16), site_m, site_x),
                                "dispatch",
                            ));
                        }
                    }
                    let successors = labeled_succ.iter().map(|(key, _)| key.clone()).collect();
                    graph.insert(DecodedInsn {
                        key,
                        insn,
                        successors,
                    });
                    for (successor, kind) in labeled_succ {
                        if !graph.contains(&successor) {
                            worklist.push((successor, kind, pc as i64));
                        }
                    }
                    continue;
                }
            }
        }

        // cfg indirect_dispatch for RTS-stack PHA dispatchers. An `rtsstack`
        // PHA is not one: it only names the values the PHA pushes, which the
        // pushed-word solver (stack_state_dataflow) reads.
        if insn.mnem == "TCS" && (key.m & 1) == 0 && pc >= 3 {
            let lda = try_rom_offset(mapping, bank, pc - 3, reloc)
                .and_then(|o| rom.get(o..o + 3))
                .filter(|b| b[0] == 0xAD)
                .map(|b| u32::from(b[1]) | (u32::from(b[2]) << 8));
            insn.longjmp_restore =
                lda.is_some_and(|slot| env.longjmp_slots.is_some_and(|s| s.contains(&slot)));
        }
        if insn.mnem == "PHA" {
            if let Some(site) = env
                .indirect_dispatch
                .and_then(|m| m.get(&((bank << 16) | pc)))
                .filter(|site| site.rts_stack)
            {
                insn.rts_push_targets = site.targets.clone();
            }
        }
        if insn.mnem == "PHA" {
            let site_pc24 = (bank << 16) | pc;
            if let Some(site) = env
                .indirect_dispatch
                .and_then(|m| m.get(&site_pc24))
                .filter(|site| !site.rts_stack)
            {
                if let Some(entries) = resolve_indirect_dispatch_targets(
                    rom,
                    mapping,
                    bank,
                    &insn,
                    site.count,
                    &site.table_bases,
                    &site.targets,
                    reloc,
                ) {
                    insn.dispatch_entries = Some(entries.clone());
                    insn.dispatch_kind = Some(
                        if is_long_dispatch(&insn, &site.table_bases) {
                            "long"
                        } else {
                            "short"
                        }
                        .to_string(),
                    );
                    insn.dispatch_idx_reg = Some(site.idx_reg);
                    insn.dispatch_table_bases = site.table_bases.clone();
                    insn.dispatch_terminal = true;
                    let mut labeled_succ: Vec<(DecodeKey, &'static str)> = Vec::new();
                    for &e in &entries {
                        if e == 0 {
                            continue;
                        }
                        let eb = (e >> 16) & 0xFF;
                        let e16 = e & 0xFFFF;
                        if eb == bank
                            && ((0x8000..=0xFFFF).contains(&e16)
                                || addr_in_reloc_region(eb, e16, reloc).is_some())
                        {
                            labeled_succ.push((DecodeKey::new(addr24(eb, e16), 1, 1), "jump"));
                        }
                    }
                    let succ: Vec<DecodeKey> =
                        labeled_succ.iter().map(|(k, _)| k.clone()).collect();
                    graph.insert(DecodedInsn {
                        key,
                        insn,
                        successors: succ,
                    });
                    for (s, sk) in labeled_succ {
                        if !graph.contains(&s) {
                            worklist.push((s, sk, pc as i64));
                        }
                    }
                    continue;
                }
            }
        }

        // cfg-required-dispatch-or-kill for JSR (abs,X).
        if insn.mnem == "JSR" && insn.mode == Mode::IndirX {
            let site_pc24 = (bank << 16) | pc;
            let mut ud_auth: Option<Auth> = env
                .indirect_dispatch
                .and_then(|m| m.get(&site_pc24))
                .map(|s| Auth {
                    count: s.count,
                    idx_reg: s.idx_reg,
                    table_bases: s.table_bases.clone(),
                    ptr_call: s.ptr_call,
                    return_pc: s.return_pc,
                    frame_size: s.frame_size,
                    pointer_match: s.pointer_match,
                    popped_call_frame: s.popped_call_frame,
                    targets: s.targets.clone(),
                    local_goto: false,
                });
            if ud_auth.is_none() {
                if let Some(entries) = autorecover_indirect_xtable(
                    rom,
                    mapping,
                    bank,
                    &insn,
                    data_regions,
                    reloc,
                    start,
                ) {
                    ud_auth = Some(Auth {
                        count: entries.len() as u32,
                        idx_reg: 'X',
                        table_bases: vec![],
                        ptr_call: false,
                        return_pc: None,
                        frame_size: None,
                        pointer_match: false,
                        popped_call_frame: false,
                        // Preserve tolerated null slots; re-reading only the
                        // count would turn raw $0000 into bank:$0000.
                        targets: entries,
                        local_goto: false,
                    });
                }
            }
            if let Some(ud) = &ud_auth {
                if let Some(entries) = resolve_indirect_dispatch_targets(
                    rom,
                    mapping,
                    bank,
                    &insn,
                    ud.count,
                    &ud.table_bases,
                    &ud.targets,
                    reloc,
                ) {
                    insn.dispatch_entries = Some(entries.clone());
                    insn.dispatch_kind = Some(
                        if is_long_dispatch(&insn, &ud.table_bases) {
                            "long"
                        } else {
                            "short"
                        }
                        .to_string(),
                    );
                    insn.dispatch_idx_reg = Some(ud.idx_reg);
                    insn.dispatch_call = true;
                    insn.dispatch_pointer_match = ud.ptr_call;
                    insn.dispatch_table_bases = if ud.ptr_call {
                        vec![insn.operand & 0xFFFF]
                    } else {
                        ud.table_bases.clone()
                    };
                    let site_m = insn.m_flag & 1;
                    let site_x = insn.x_flag & 1;
                    let kind = insn.dispatch_kind.as_deref();
                    let mut return_modes = HashSet::new();
                    let mut missing_targets = Vec::new();
                    for &e in &entries {
                        if e == 0 {
                            continue;
                        }
                        let target_pc24 = if kind == Some("long") {
                            e & 0xFFFFFF
                        } else {
                            addr24(bank, e & 0xFFFF)
                        };
                        match lookup_exit_mx_modes(
                            mapping,
                            env.callee_exit_mx,
                            env.callee_exit_mx_modes,
                            target_pc24,
                            site_m,
                            site_x,
                        ) {
                            Some(modes) => return_modes.extend(modes),
                            None => missing_targets.push(target_pc24),
                        }
                    }
                    if !missing_targets.is_empty()
                        && (env.stop_on_unknown_callee_exit || env.record_unknown_callee_exits)
                    {
                        for &target_pc24 in &missing_targets {
                            let item = (insn.addr & 0xFFFFFF, target_pc24, site_m, site_x);
                            if !graph.unknown_callee_exit_sites.contains(&item) {
                                graph.unknown_callee_exit_sites.push(item);
                            }
                        }
                    }
                    let labeled_succ = if !missing_targets.is_empty()
                        && env.stop_on_unknown_callee_exit
                    {
                        Vec::new()
                    } else {
                        for &target_pc24 in &missing_targets {
                            match discovered_callee_exits(env, mapping, target_pc24, site_m, site_x)
                            {
                                Some(found) => return_modes.extend(found),
                                None => {
                                    return_modes.insert((site_m, site_x));
                                }
                            }
                        }
                        if return_modes.is_empty() && env.callee_exit_discovered.is_none() {
                            return_modes.insert((site_m, site_x));
                        }
                        let mut modes: Vec<_> = return_modes.into_iter().collect();
                        modes.sort();
                        let return_pc = (pc + insn.length as u32) & 0xFFFF;
                        modes
                            .into_iter()
                            .map(|(m, x)| {
                                (
                                    DecodeKey::with_stack(
                                        addr24(bank, return_pc),
                                        m & 1,
                                        x & 1,
                                        key.p_stack.clone(),
                                    ),
                                    "fall",
                                )
                            })
                            .collect()
                    };
                    let succ: Vec<DecodeKey> = labeled_succ
                        .iter()
                        .map(|(successor, _)| successor.clone())
                        .collect();
                    graph.insert(DecodedInsn {
                        key,
                        insn,
                        successors: succ,
                    });
                    for (s, sk) in labeled_succ {
                        if !graph.contains(&s) {
                            worklist.push((s, sk, pc as i64));
                        }
                    }
                    continue;
                }
            }
            // Legacy indirect_call_tables.
            if let Some(auth) = env.indirect_call_tables.and_then(|m| m.get(&site_pc24)) {
                let base = auth.base & 0xFFFF;
                let count = auth.count;
                let kind = auth.kind.clone();
                let entry_size: u32 = if kind == "long" { 3 } else { 2 };
                let mut entries: Vec<u32> = Vec::new();
                let mut tbl_pc = base;
                for _ in 0..count {
                    if tbl_pc + entry_size - 1 > 0xFFFF {
                        break;
                    }
                    let tbl_off = match try_rom_offset(mapping, bank, tbl_pc, reloc) {
                        Some(o) => o,
                        None => break,
                    };
                    if !crate::source_reads::available(rom, tbl_off + (entry_size as usize)) {
                        break;
                    }
                    let addr16 = crate::source_reads::byte(rom, tbl_off) as u32
                        | ((crate::source_reads::byte(rom, tbl_off + 1) as u32) << 8);
                    if kind == "long" {
                        let eb = crate::source_reads::byte(rom, tbl_off + 2) as u32;
                        entries.push((eb << 16) | addr16);
                    } else {
                        entries.push(addr16);
                    }
                    tbl_pc += entry_size;
                }
                insn.dispatch_entries = Some(entries.clone());
                insn.dispatch_kind = Some(kind.clone());
                let mut labeled_succ = labeled_successors(
                    &insn,
                    &key,
                    bank,
                    env,
                    rom,
                    &mut graph.unknown_callee_exit_sites,
                );
                let site_m = insn.m_flag & 1;
                let site_x = insn.x_flag & 1;
                for &e in &entries {
                    let e16 = e & 0xFFFF;
                    let eb = if kind == "long" {
                        (e >> 16) & 0xFF
                    } else {
                        bank
                    };
                    if eb == bank && (0x8000..=0xFFFF).contains(&e16) {
                        labeled_succ
                            .push((DecodeKey::new(addr24(eb, e16), site_m, site_x), "jump"));
                    }
                }
                let succ: Vec<DecodeKey> = labeled_succ.iter().map(|(k, _)| k.clone()).collect();
                graph.insert(DecodedInsn {
                    key,
                    insn,
                    successors: succ,
                });
                for (s, sk) in labeled_succ {
                    if !graph.contains(&s) {
                        worklist.push((s, sk, pc as i64));
                    }
                }
                continue;
            }
            // A low-RAM operand is a runtime function-pointer slot, not a ROM
            // jump table. Preserve JSR fall-through and let the emitted
            // runtime dispatcher resolve the target. ROM/register-range
            // operands remain suppressed below as likely phantom decodes.
            if insn.operand & 0xFFFF < 0x2000 {
                insn.dispatch_runtime = true;
                insn.dispatch_idx_reg = Some('X');
                let labeled_succ = labeled_successors(
                    &insn,
                    &key,
                    bank,
                    env,
                    rom,
                    &mut graph.unknown_callee_exit_sites,
                );
                let succ = labeled_succ.iter().map(|(key, _)| key.clone()).collect();
                graph.insert(DecodedInsn {
                    key,
                    insn,
                    successors: succ,
                });
                for (successor, kind) in labeled_succ {
                    if !graph.contains(&successor) {
                        worklist.push((successor, kind, pc as i64));
                    }
                }
                continue;
            }
            // Unauthorised: drop fall-through; record for build report.
            let table_base = insn.operand & 0xFFFF;
            let (km, kx) = (key.m, key.x);
            graph.insert(DecodedInsn {
                key,
                insn,
                successors: vec![],
            });
            graph
                .suppressed_indirect_calls
                .push(SuppressedIndirectCall {
                    site_pc24,
                    table_base,
                    function_entry_pc24: addr24(bank, start),
                    entry_m: km,
                    entry_x: kx,
                });
            continue;
        }

        // Default: linear / branch / call successors.
        let labeled_succ = labeled_successors(
            &insn,
            &key,
            bank,
            env,
            rom,
            &mut graph.unknown_callee_exit_sites,
        );
        let succ: Vec<DecodeKey> = labeled_succ.iter().map(|(k, _)| k.clone()).collect();
        graph.insert(DecodedInsn {
            key,
            insn,
            successors: succ,
        });
        for (s, sk) in labeled_succ {
            if !graph.contains(&s) {
                worklist.push((s, sk, pc as i64));
            }
        }
    }

    dedupe_by_pcmx(&mut graph);
    apply_constant_z_fold(
        &mut graph,
        env.live_operand_sites,
        env.mod_hook_sites,
        env.mod_hook_target_sites,
    );
    graph.mod_hook_barrier = graph.insns().iter().any(|d| {
        let pc = d.key.pc & 0xFFFFFF;
        env.mod_hook_sites.is_some_and(|s| s.contains(&pc))
            || env.mod_hook_target_sites.is_some_and(|s| s.contains(&pc))
    });
    graph
}

/// Collapse DecodeKeys at the same (pc, m, x) — different p_stack — into one
/// canonical key. Port of `_dedupe_by_pcmx`.
fn dedupe_by_pcmx(graph: &mut FunctionDecodeGraph) {
    let mut canonical: HashMap<(u32, u8, u8), DecodeKey> = HashMap::new();
    let mut remap: HashMap<DecodeKey, DecodeKey> = HashMap::new();
    for di in graph.insns() {
        let pcmx = (di.key.pc, di.key.m, di.key.x);
        let ck = canonical
            .entry(pcmx)
            .or_insert_with(|| di.key.clone())
            .clone();
        remap.insert(di.key.clone(), ck);
    }

    let mut merged: Vec<DecodedInsn> = Vec::new();
    let mut merged_index: HashMap<DecodeKey, usize> = HashMap::new();
    let mut seen_succ: HashMap<DecodeKey, HashSet<DecodeKey>> = HashMap::new();
    for di in graph.insns() {
        let ck = remap[&di.key].clone();
        if let Some(&idx) = merged_index.get(&ck) {
            for s in &di.successors {
                let ms = remap.get(s).cloned().unwrap_or_else(|| s.clone());
                let set = seen_succ.get_mut(&ck).unwrap();
                if !set.contains(&ms) {
                    merged[idx].successors.push(ms.clone());
                    set.insert(ms);
                }
            }
        } else {
            let remapped_first: Vec<DecodeKey> = di
                .successors
                .iter()
                .map(|s| remap.get(s).cloned().unwrap_or_else(|| s.clone()))
                .collect();
            let set: HashSet<DecodeKey> = remapped_first.iter().cloned().collect();
            merged_index.insert(ck.clone(), merged.len());
            seen_succ.insert(ck.clone(), set);
            merged.push(DecodedInsn {
                key: ck.clone(),
                insn: di.insn.clone(),
                successors: remapped_first,
            });
        }
    }

    graph.insns_vec = merged;
    graph.index = graph
        .insns_vec
        .iter()
        .enumerate()
        .map(|(i, di)| (di.key.clone(), i))
        .collect();
    if let Some(e) = &graph.entry {
        if let Some(ck) = remap.get(e) {
            graph.entry = Some(ck.clone());
        }
    }
}

/// Constant-Z branch fold + reachability prune. Port of `_apply_constant_z_fold`.
fn apply_constant_z_fold(
    graph: &mut FunctionDecodeGraph,
    live_operand_sites: Option<&std::collections::BTreeSet<u32>>,
    mod_hook_sites: Option<&std::collections::BTreeSet<u32>>,
    mod_hook_target_sites: Option<&std::collections::BTreeSet<u32>>,
) {
    if graph.is_empty() {
        return;
    }

    let mut preds: HashMap<DecodeKey, HashSet<DecodeKey>> = HashMap::new();
    for di in graph.insns() {
        for s in &di.successors {
            preds.entry(s.clone()).or_default().insert(di.key.clone());
        }
    }

    let keys: Vec<DecodeKey> = graph.insns().iter().map(|d| d.key.clone()).collect();
    for k in keys {
        let di = match graph.get(&k) {
            Some(d) => d.clone(),
            None => continue,
        };
        let insn = &di.insn;
        if insn.mnem != "BEQ" && insn.mnem != "BNE" {
            continue;
        }
        // A `mod_hook` at the branch may change Z after the load; a
        // `mod_hook_target` branch is also entered from the hook.
        let branch_pc = insn.addr & 0xFFFFFF;
        if mod_hook_sites.is_some_and(|s| s.contains(&branch_pc))
            || mod_hook_target_sites.is_some_and(|s| s.contains(&branch_pc))
        {
            continue;
        }
        let my_preds = preds.get(&k).cloned().unwrap_or_default();
        if my_preds.len() != 1 {
            continue;
        }
        let pred_key = my_preds.iter().next().unwrap().clone();
        let pred_di = match graph.get(&pred_key) {
            Some(d) => d.clone(),
            None => continue,
        };
        let pred_insn = &pred_di.insn;
        if pred_insn.mnem != "LDA" && pred_insn.mnem != "LDX" && pred_insn.mnem != "LDY" {
            continue;
        }
        if pred_insn.mode != Mode::Imm {
            continue;
        }
        // A `live_operand` immediate is read from the ROM image at run time:
        // the decoded bytes say nothing about Z when the branch executes.
        if live_operand_sites.is_some_and(|s| s.contains(&(pred_insn.addr & 0xFFFFFF))) {
            continue;
        }
        if pred_di.successors.len() != 1 || pred_di.successors[0] != k {
            continue;
        }
        if di.successors.len() != 2 {
            continue;
        }

        let width_bits: u8 = if pred_insn.mnem == "LDA" {
            if pred_insn.m_flag == 1 {
                8
            } else {
                16
            }
        } else if pred_insn.x_flag == 1 {
            8
        } else {
            16
        };
        let mask: u32 = if width_bits == 16 { 0xFFFF } else { 0xFF };
        let masked = pred_insn.operand & mask;
        let z: u8 = if masked == 0 { 1 } else { 0 };

        let fall_succ = di.successors[0].clone();
        let jump_succ = di.successors[1].clone();
        let taken = if insn.mnem == "BEQ" { z == 1 } else { z == 0 };
        let live = if taken {
            jump_succ.clone()
        } else {
            fall_succ.clone()
        };
        let dead = if taken {
            fall_succ.clone()
        } else {
            jump_succ.clone()
        };

        let mut new_insn = insn.clone();
        new_insn.const_z_fold_unconditional = true;
        new_insn.const_z_fold_dead_pc24 = Some(dead.pc & 0xFFFFFF);
        let branch_pc24 = insn.addr & 0xFFFFFF;
        let prev_pc24 = pred_insn.addr & 0xFFFFFF;
        let branch_mnem = insn.mnem.to_string();
        let prev_mnem = pred_insn.mnem.to_string();
        if let Some(&idx) = graph.index.get(&k) {
            graph.insns_vec[idx] = DecodedInsn {
                key: k.clone(),
                insn: new_insn,
                successors: vec![live.clone()],
            };
        }

        let (entry_m, entry_x) = graph.entry.as_ref().map(|e| (e.m, e.x)).unwrap_or((0, 0));
        let func_entry_pc24 = graph.entry.as_ref().map(|e| e.pc & 0xFFFFFF).unwrap_or(0);
        graph.const_z_folds.push(ConstZFold {
            branch_pc24,
            prev_pc24,
            branch_mnem,
            prev_mnem,
            prev_imm: masked,
            width_bits,
            z_value: z,
            taken_kind: if taken { "jump" } else { "fall" }.to_string(),
            live_pc24: live.pc & 0xFFFFFF,
            dead_pc24: dead.pc & 0xFFFFFF,
            func_entry_pc24,
            entry_m,
            entry_x,
        });
    }

    // Reachability prune from entry.
    let mut reachable: HashSet<DecodeKey> = HashSet::new();
    let mut work: Vec<DecodeKey> = Vec::new();
    if let Some(e) = &graph.entry {
        work.push(e.clone());
    }
    while let Some(cur) = work.pop() {
        if reachable.contains(&cur) {
            continue;
        }
        if !graph.contains(&cur) {
            continue;
        }
        reachable.insert(cur.clone());
        if let Some(d) = graph.get(&cur) {
            for s in &d.successors {
                work.push(s.clone());
            }
        }
    }
    let kept: Vec<DecodedInsn> = graph
        .insns_vec
        .drain(..)
        .filter(|d| reachable.contains(&d.key))
        .collect();
    graph.insns_vec = kept;
    graph.index = graph
        .insns_vec
        .iter()
        .enumerate()
        .map(|(i, d)| (d.key.clone(), i))
        .collect();
}

fn direct_tail_exit_keys(graph: &FunctionDecodeGraph, di: &DecodedInsn) -> Vec<(u32, u8, u8)> {
    let ins = &di.insn;
    if !matches!(ins.mnem, "JMP" | "BRA" | "BRL") {
        return Vec::new();
    }
    let outside: Vec<_> = di
        .successors
        .iter()
        .filter(|successor| !graph.contains(successor))
        .map(|successor| (successor.pc & 0xFFFFFF, successor.m & 1, successor.x & 1))
        .collect();
    if !outside.is_empty() {
        return outside;
    }
    if ins.mnem == "JMP" && ins.length == 4 && ins.dispatch_entries.is_none() {
        return vec![(ins.operand & 0xFFFFFF, ins.m_flag & 1, ins.x_flag & 1)];
    }
    Vec::new()
}

/// Prove the narrow `TSC; STA scratch ... LDA scratch; TCS` entry-stack
/// restore idiom used by DKC2's 3D background builder.
fn entry_stack_restore_tcs_keys(graph: &FunctionDecodeGraph) -> HashSet<DecodeKey> {
    // A mutating `mod_hook` may rewrite the scratch slot or D between the
    // save and the restore: the saved S is not proven.
    if graph.mod_hook_barrier {
        return HashSet::new();
    }
    let Some(entry) = graph.entry.as_ref() else {
        return HashSet::new();
    };
    let Some(entry_di) = graph.get(entry) else {
        return HashSet::new();
    };
    if entry_di.insn.mnem != "TSC" || entry_di.successors.len() != 1 {
        return HashSet::new();
    }
    let save_key = &entry_di.successors[0];
    let Some(save_di) = graph.get(save_key) else {
        return HashSet::new();
    };
    let save = &save_di.insn;
    if save.mnem != "STA" || (save.m_flag & 1) != 0 || save.mode == Mode::Imm {
        return HashSet::new();
    }
    let scratch = save.operand & 0xFFFFFF;
    let scratch_mode = save.mode;
    let is_writer = |mnem: &str| {
        matches!(
            mnem,
            "STA"
                | "STX"
                | "STY"
                | "STZ"
                | "INC"
                | "DEC"
                | "ASL"
                | "LSR"
                | "ROL"
                | "ROR"
                | "TRB"
                | "TSB"
        )
    };
    for di in graph.insns() {
        let ins = &di.insn;
        if matches!(ins.mnem, "JSR" | "JSL" | "PLD" | "TCD") {
            return HashSet::new();
        }
        if is_writer(ins.mnem)
            && ins.mode == scratch_mode
            && (ins.operand & 0xFFFFFF) == scratch
            && &di.key != save_key
        {
            return HashSet::new();
        }
    }

    let mut predecessors: HashMap<DecodeKey, HashSet<DecodeKey>> = HashMap::new();
    for di in graph.insns() {
        for successor in &di.successors {
            if graph.contains(successor) {
                predecessors
                    .entry(successor.clone())
                    .or_default()
                    .insert(di.key.clone());
            }
        }
    }

    let mut restores = HashSet::new();
    for di in graph.insns() {
        if di.insn.mnem != "TCS" {
            continue;
        }
        let Some(preds) = predecessors.get(&di.key) else {
            continue;
        };
        if preds.len() != 1 {
            continue;
        }
        let Some(load_di) = graph.get(preds.iter().next().unwrap()) else {
            continue;
        };
        let load = &load_di.insn;
        if load.mnem == "LDA"
            && (load.m_flag & 1) == 0
            && load.mode == scratch_mode
            && (load.operand & 0xFFFFFF) == scratch
        {
            restores.insert(di.key.clone());
        }
    }
    restores
}

/// Prove the frame-discard idiom `TSC; CLC; ADC #n; TCS` (also with the CLC
/// before the TSC, and the `SEC; SBC #n` allocation form). The new S is the
/// old S plus or minus a constant, so the local stack delta moves by that
/// constant instead of becoming indeterminate. FFMQ drops pushed argument
/// blocks this way before PLD/PLP/RTS. Every link must be straight-line
/// (one predecessor), so nothing can change S or A inside the window.
fn stack_adjust_tcs_deltas(graph: &FunctionDecodeGraph) -> HashMap<DecodeKey, i32> {
    let mut predecessors: HashMap<DecodeKey, Vec<DecodeKey>> = HashMap::new();
    for di in graph.insns() {
        for successor in &di.successors {
            if graph.contains(successor) {
                predecessors
                    .entry(successor.clone())
                    .or_default()
                    .push(di.key.clone());
            }
        }
    }
    let sole_pred = |key: &DecodeKey| -> Option<&DecodedInsn> {
        match predecessors.get(key).map(|preds| preds.as_slice()) {
            Some([only]) => graph.get(only),
            _ => None,
        }
    };
    let mut adjustments = HashMap::new();
    for di in graph.insns() {
        if di.insn.mnem != "TCS" {
            continue;
        }
        let Some(arith) = sole_pred(&di.key) else {
            continue;
        };
        let op = &arith.insn;
        let (carry, sign) = match op.mnem {
            "ADC" => ("CLC", -1),
            "SBC" => ("SEC", 1),
            _ => continue,
        };
        if op.mode != Mode::Imm || (op.m_flag & 1) != 0 || arith.successors.len() != 1 {
            continue;
        }
        let Some(before) = sole_pred(&arith.key) else {
            continue;
        };
        let proven = match before.insn.mnem {
            // TSC; CLC; ADC #n; TCS
            m if m == carry => {
                before.successors.len() == 1
                    && sole_pred(&before.key)
                        .is_some_and(|tsc| tsc.insn.mnem == "TSC" && tsc.successors.len() == 1)
            }
            // CLC; TSC; ADC #n; TCS
            "TSC" => {
                before.successors.len() == 1
                    && sole_pred(&before.key)
                        .is_some_and(|flag| flag.insn.mnem == carry && flag.successors.len() == 1)
            }
            _ => false,
        };
        if proven {
            adjustments.insert(di.key.clone(), sign * (op.operand & 0xFFFF) as i32);
        }
    }
    adjustments
}

/// Local guest-stack deltas reaching each architectural return instruction.
/// `None` is an indeterminate height after TCS/TXS.
fn return_stack_delta_states(graph: &FunctionDecodeGraph) -> HashMap<u32, HashSet<Option<i32>>> {
    stack_delta_dataflow(graph).1
}

/// True when the instruction at `pc24` hands its successor a positive local
/// stack delta. A sibling jump with outstanding local pushes still belongs to
/// this frame (issue #323): the sibling's pulls consume this entry's pushes.
/// Uses the exit solver's stack model. Peer: `_pending_local_push` in
/// decoder.py.
fn pending_local_push(graph: &FunctionDecodeGraph, pc24: u32) -> bool {
    let (out_states, _) = stack_delta_dataflow(graph);
    out_states.iter().any(|(key, states)| {
        (key.pc & 0xFFFFFF) == pc24 && states.iter().any(|s| matches!(s, Some(n) if *n > 0))
    })
}

/// Per-key local stack deltas after each non-return instruction executes
/// (what its successors receive), and the deltas reaching each return.
#[allow(clippy::type_complexity)]
fn stack_delta_dataflow(
    graph: &FunctionDecodeGraph,
) -> (
    HashMap<DecodeKey, HashSet<Option<i32>>>,
    HashMap<u32, HashSet<Option<i32>>>,
) {
    // A mid-function `TSC; STA slot ... LDA slot; TCS` puts S back where it
    // was saved, so the TCS sets the local height to the saved height. That
    // holds only when the dataflow proves a single saved height and that DB
    // (or D) is unchanged between save and restore; see proven_stack_restores.
    proven_stack_restores(graph).1
}

/// DB value as seen by `db_holds_across_window`.
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
enum DbValue {
    /// The DB the save ran under.
    AtSave,
    Unknown,
}

/// Whether DB is provably the save's DB when the restore reads the slot.
/// Forward over the window from the save's STA: PHB records the current DB
/// at the byte it pushes, PLB takes back the byte it pops (unknown unless a
/// window PHB recorded it and nothing has pushed over it since), MVN/MVP
/// make DB unknown. Heights come from the stack dataflow; an instruction
/// with more than one height, or an unfollowable one, forgets every
/// recorded byte. Calls are trusted to leave DB alone, as the slot rule
/// already trusts them with the slot.
fn db_holds_across_window(
    graph: &FunctionDecodeGraph,
    c: &SavedStackRestore,
    out_states: &HashMap<DecodeKey, HashSet<Option<i32>>>,
    adjusting_tcs: &HashMap<DecodeKey, i32>,
) -> bool {
    type State = (DbValue, BTreeMap<i32, DbValue>);
    fn merge(into: &mut State, from: &State) -> bool {
        let before = into.clone();
        if into.0 != from.0 {
            into.0 = DbValue::Unknown;
        }
        into.1.retain(|h, v| from.1.get(h) == Some(v));
        *into != before
    }
    let single = |key: &DecodeKey| -> Option<i32> {
        let states = out_states.get(key)?;
        match states.iter().collect::<Vec<_>>().as_slice() {
            [Some(h)] => Some(*h),
            _ => None,
        }
    };
    let Some(store) = graph.get(&c.store) else {
        return false;
    };
    let mut in_states: HashMap<DecodeKey, State> = HashMap::new();
    let mut worklist = Vec::new();
    for successor in &store.successors {
        if c.window.contains(successor) || *successor == c.tcs {
            in_states.insert(successor.clone(), (DbValue::AtSave, BTreeMap::new()));
            worklist.push(successor.clone());
        }
    }
    while let Some(key) = worklist.pop() {
        if key == c.tcs {
            continue;
        }
        let Some(d) = graph.get(&key) else {
            continue;
        };
        let (mut db, mut bytes) = in_states[&key].clone();
        let ins = &d.insn;
        let out = single(&key);
        let delta = adjusting_tcs
            .get(&key)
            .copied()
            .or_else(|| local_stack_delta(ins));
        match (out, delta) {
            (Some(top), Some(delta)) => {
                if ins.mnem == "PLB" {
                    db = bytes.get(&(top + 1)).copied().unwrap_or(DbValue::Unknown);
                }
                bytes.retain(|&h, _| h <= top);
                if delta > 0 {
                    for h in top - delta + 1..=top {
                        bytes.remove(&h);
                    }
                    if ins.mnem == "PHB" {
                        bytes.insert(top, db);
                    }
                }
            }
            _ => {
                bytes.clear();
                if ins.mnem == "PLB" {
                    db = DbValue::Unknown;
                }
            }
        }
        if matches!(ins.mnem, "MVN" | "MVP") {
            db = DbValue::Unknown;
        }
        let state = (db, bytes);
        for successor in &d.successors {
            if !(c.window.contains(successor) || *successor == c.tcs) {
                continue;
            }
            match in_states.get_mut(successor) {
                Some(existing) => {
                    if merge(existing, &state) {
                        worklist.push(successor.clone());
                    }
                }
                None => {
                    in_states.insert(successor.clone(), state.clone());
                    worklist.push(successor.clone());
                }
            }
        }
    }
    in_states
        .get(&c.tcs)
        .is_some_and(|(db, _)| *db == DbValue::AtSave)
}

/// The saved-stack restores (`TSC; STA slot ... LDA slot; TCS`) the height
/// dataflow proves, each with the local height it restores, and the dataflow
/// solved under them.
///
/// A candidate is kept when the TSC sees exactly one height H and, for an
/// absolute slot whose window touches DB, DB is provably back at its save
/// value when the slot is read (db_holds_across_window): then the slot still
/// addresses the byte the save wrote. Heights come from the dataflow itself,
/// so solve, check, and solve again until the kept set is stable.
#[allow(clippy::type_complexity)]
fn proven_stack_restores(
    graph: &FunctionDecodeGraph,
) -> (
    HashMap<DecodeKey, i32>,
    (
        HashMap<DecodeKey, HashSet<Option<i32>>>,
        HashMap<u32, HashSet<Option<i32>>>,
    ),
) {
    let mut candidates = saved_stack_restore_candidates(graph);
    let mut restores: HashMap<DecodeKey, i32> = HashMap::new();
    for round in 0.. {
        let result = stack_delta_dataflow_with(graph, &restores);
        // A restore whose height keeps moving feeds back into its own save;
        // give up on all of them rather than pick one.
        if round > 8 {
            let empty = HashMap::new();
            let result = stack_delta_dataflow_with(graph, &empty);
            return (empty, result);
        }
        let single = |key: &DecodeKey| -> Option<i32> {
            let states = result.0.get(key)?;
            match states.iter().collect::<Vec<_>>().as_slice() {
                [Some(h)] => Some(*h),
                _ => None,
            }
        };
        let adjusting_tcs = stack_adjust_tcs_deltas(graph);
        let mut next: HashMap<DecodeKey, i32> = HashMap::new();
        candidates.retain(|c| {
            let Some(saved) = single(&c.tsc) else {
                return false;
            };
            let plbs_restore_db =
                !c.db_must_hold || db_holds_across_window(graph, c, &result.0, &adjusting_tcs);
            if plbs_restore_db {
                next.insert(c.tcs.clone(), saved);
            }
            plbs_restore_db
        });
        if next == restores {
            return (restores, result);
        }
        restores = next;
    }
    unreachable!()
}

/// One pushed 16-bit word: the values it may hold, or `None` when unknown.
type PushedWord = Option<BTreeSet<u16>>;
/// Words this function pushed and still holds, keyed by the local stack
/// height just after the push (the word occupies heights h-1 and h).
type PushedWords = BTreeMap<i32, PushedWord>;

/// RTSes that pop a word this function pushed, with the local-goto targets
/// (popped value + 1, in the RTS's bank).
///
/// A small value-set analysis over abstract stack locations (Balakrishnan &
/// Reps, "Analyzing Memory Accesses in x86 Executables", CC 2004), on top of
/// the height dataflow: each local height may hold a word whose possible
/// values are known. `PEA #imm` pushes `{imm}`; a PHA at a cfg `rtsstack`
/// site pushes its declared targets minus one; any other two-byte push is
/// unknown. Pulls and frame discards drop the words above the new height;
/// an unfollowable S rewrite drops everything; `STA d,S` / `STA (d,S),Y`
/// make every held word unknown. Calls are trusted to be stack-balanced and
/// to leave the caller's words alone, as everywhere else in this decoder.
/// An RTS qualifies only if every height reaching it is at least 2 and the
/// word on top is known on every path. Codegen matches the popped value at
/// run time and hands anything unlisted to the interpreter.
fn rts_continuation_targets(
    graph: &FunctionDecodeGraph,
    env: &DecodeEnv,
) -> HashMap<DecodeKey, Vec<u32>> {
    let mut out = HashMap::new();
    if graph.mod_hook_barrier || !graph.insns().iter().any(|d| d.insn.mnem == "RTS") {
        return out;
    }
    let (stack_restores, _) = proven_stack_restores(graph);
    let in_states = stack_state_dataflow(graph, &stack_restores).in_states;

    let mapping = graph.rom_mapping;
    let reloc: &[RelocRegion] = env.reloc_regions.unwrap_or(&[]);
    for di in graph.insns() {
        if di.insn.mnem != "RTS" {
            continue;
        }
        let Some(states) = in_states.get(&di.key) else {
            continue;
        };
        let bank = (di.insn.addr >> 16) & 0xFF;
        let mut targets: BTreeSet<u32> = BTreeSet::new();
        let resolved = !states.is_empty()
            && states.iter().all(|(height, words)| {
                let Some(h) = *height else {
                    return false;
                };
                let Some(Some(values)) = words.get(&h).filter(|_| h >= 2) else {
                    return false;
                };
                values.iter().all(|&value| {
                    let t16 = (value as u32).wrapping_add(1) & 0xFFFF;
                    let ok = (0x8000..=0xFFFF).contains(&t16) && is_rom_address(mapping, bank, t16)
                        || addr_in_reloc_region(bank, t16, reloc).is_some();
                    if ok {
                        targets.insert(addr24(bank, t16));
                    }
                    ok
                })
            });
        if resolved {
            out.insert(di.key.clone(), targets.into_iter().collect());
        }
    }
    out
}

/// Candidate `(TCS, TSC)` pairs for a stack pointer saved to a scratch slot
/// and restored from it later in the same function (FFMQ $00:BCEA/$00:BCFE
/// keeps S in $0105 across a call). The entry-save form is handled by
/// `entry_stack_restore_tcs_keys`. Nothing between the save and the restore
/// may write the slot or change the register its address depends on (DB for
/// absolute, D for direct page); calls are trusted to leave it alone, as
/// every call here is trusted to be stack-balanced. A PLB in the window is
/// recorded rather than refused: proven_stack_restores keeps the pair only
/// if each such PLB provably puts back the DB of the save.
struct SavedStackRestore {
    tcs: DecodeKey,
    tsc: DecodeKey,
    /// The save's STA.
    store: DecodeKey,
    /// Instructions strictly between the save's STA and the restore.
    window: HashSet<DecodeKey>,
    /// Absolute slot: DB must be proven back at its save value (PLB/MVN/MVP
    /// in the window). Direct-page slots refuse PLD/TCD outright.
    db_must_hold: bool,
}

fn saved_stack_restore_candidates(graph: &FunctionDecodeGraph) -> Vec<SavedStackRestore> {
    if graph.mod_hook_barrier {
        return Vec::new();
    }
    let mut predecessors: HashMap<DecodeKey, Vec<DecodeKey>> = HashMap::new();
    for di in graph.insns() {
        for successor in &di.successors {
            if graph.contains(successor) {
                predecessors
                    .entry(successor.clone())
                    .or_default()
                    .push(di.key.clone());
            }
        }
    }
    // (mode, slot) -> (TSC key, STA key); a slot saved twice is ambiguous.
    let mut saves: HashMap<(Mode, u32), Option<(DecodeKey, DecodeKey)>> = HashMap::new();
    for di in graph.insns() {
        if di.insn.mnem != "TSC" || Some(&di.key) == graph.entry.as_ref() {
            continue;
        }
        let [store_key] = di.successors.as_slice() else {
            continue;
        };
        let Some(store) = graph.get(store_key) else {
            continue;
        };
        let st = &store.insn;
        if st.mnem != "STA" || (st.m_flag & 1) != 0 || !matches!(st.mode, Mode::Abs | Mode::Dp) {
            continue;
        }
        let slot = (st.mode, st.operand & 0xFFFF);
        saves
            .entry(slot)
            .and_modify(|entry| *entry = None)
            .or_insert(Some((di.key.clone(), store_key.clone())));
    }
    let reach = |start: &DecodeKey, forward: bool| -> HashSet<DecodeKey> {
        let mut seen = HashSet::from([start.clone()]);
        let mut stack = vec![start.clone()];
        while let Some(key) = stack.pop() {
            let next: Vec<DecodeKey> = if forward {
                graph
                    .get(&key)
                    .map(|d| d.successors.clone())
                    .unwrap_or_default()
            } else {
                predecessors.get(&key).cloned().unwrap_or_default()
            };
            for k in next {
                if graph.contains(&k) && seen.insert(k.clone()) {
                    stack.push(k);
                }
            }
        }
        seen
    };
    let mut out = Vec::new();
    for di in graph.insns() {
        if di.insn.mnem != "TCS" {
            continue;
        }
        let Some([load_key]) = predecessors.get(&di.key).map(|p| p.as_slice()) else {
            continue;
        };
        let Some(load) = graph.get(load_key) else {
            continue;
        };
        let ld = &load.insn;
        if ld.mnem != "LDA" || (ld.m_flag & 1) != 0 {
            continue;
        }
        let slot = (ld.mode, ld.operand & 0xFFFF);
        let Some(Some((tsc, store))) = saves.get(&slot) else {
            continue;
        };
        let after_save = reach(store, true);
        let before_restore = reach(load_key, false);
        let window: HashSet<DecodeKey> = after_save
            .intersection(&before_restore)
            .filter(|key| *key != store)
            .cloned()
            .collect();
        let mut moves_db = false;
        let mut stack_relative_store = false;
        let clean = window.iter().filter_map(|key| graph.get(key)).all(|d| {
            let ins = &d.insn;
            let writes_slot = matches!(
                ins.mnem,
                "STA"
                    | "STX"
                    | "STY"
                    | "STZ"
                    | "INC"
                    | "DEC"
                    | "ASL"
                    | "LSR"
                    | "ROL"
                    | "ROR"
                    | "TRB"
                    | "TSB"
            ) && ins.mode == slot.0
                && (ins.operand & 0xFFFF) == slot.1;
            stack_relative_store |=
                ins.mnem == "STA" && matches!(ins.mode, Mode::Stk | Mode::StkIy);
            let moves_base = match slot.0 {
                Mode::Dp => matches!(ins.mnem, "PLD" | "TCD"),
                _ => {
                    moves_db |= matches!(ins.mnem, "PLB" | "MVN" | "MVP");
                    false
                }
            };
            !writes_slot && !moves_base
        });
        // A stack-relative store could rewrite a byte a PHB pushed.
        if clean && !(stack_relative_store && moves_db) {
            out.push(SavedStackRestore {
                tcs: di.key.clone(),
                tsc: tsc.clone(),
                store: store.clone(),
                window,
                db_must_hold: moves_db,
            });
        }
    }
    out
}

#[allow(clippy::type_complexity)]
fn stack_delta_dataflow_with(
    graph: &FunctionDecodeGraph,
    stack_restores: &HashMap<DecodeKey, i32>,
) -> (
    HashMap<DecodeKey, HashSet<Option<i32>>>,
    HashMap<u32, HashSet<Option<i32>>>,
) {
    let flow = stack_state_dataflow(graph, stack_restores);
    (flow.out_heights, flow.returns)
}

/// Result of `stack_state_dataflow`.
struct StackFlow {
    /// Local heights after each non-return instruction executes.
    out_heights: HashMap<DecodeKey, HashSet<Option<i32>>>,
    /// Heights reaching each architectural return, by pc.
    returns: HashMap<u32, HashSet<Option<i32>>>,
    /// Height -> held pushed words, reaching each instruction.
    in_states: HashMap<DecodeKey, BTreeMap<Option<i32>, PushedWords>>,
}

/// Local stack heights, and the words this function pushed and still holds
/// (a small value-set analysis over abstract stack locations: Balakrishnan &
/// Reps, "Analyzing Memory Accesses in x86 Executables", CC 2004).
///
/// `PEA #imm` pushes `{imm}`; a cfg `rtsstack` PHA pushes its declared
/// targets minus one; any other two-byte push is unknown. Pulls and frame
/// discards drop the words above the new height; an unfollowable S rewrite
/// drops everything; `STA d,S` / `STA (d,S),Y` make every held word unknown.
/// Calls are trusted to be stack-balanced and to leave the caller's words
/// alone, as everywhere else in this decoder. An RTS already resolved as a
/// local goto routes each state only to the targets its popped word can
/// select, as the emitted switch does: a state never reaches a continuation
/// its own stack could not have named.
fn stack_state_dataflow(
    graph: &FunctionDecodeGraph,
    stack_restores: &HashMap<DecodeKey, i32>,
) -> StackFlow {
    fn merge_words(into: &mut PushedWords, from: &PushedWords) -> bool {
        let mut changed = false;
        let heights: BTreeSet<i32> = into.keys().chain(from.keys()).copied().collect();
        for h in heights {
            let merged = match (into.get(&h), from.get(&h)) {
                (Some(Some(a)), Some(Some(b))) => Some(a.union(b).copied().collect()),
                _ => None,
            };
            if into.get(&h) != Some(&merged) {
                into.insert(h, merged);
                changed = true;
            }
        }
        changed
    }
    let mut flow = StackFlow {
        out_heights: HashMap::new(),
        returns: HashMap::new(),
        in_states: HashMap::new(),
    };
    let restoring_tcs = entry_stack_restore_tcs_keys(graph);
    let adjusting_tcs = stack_adjust_tcs_deltas(graph);
    let longjmps = longjmp_restore_keys(graph);
    let Some(entry) = graph.entry.as_ref() else {
        return flow;
    };
    flow.in_states.insert(
        entry.clone(),
        BTreeMap::from([(Some(0), PushedWords::new())]),
    );
    let mut worklist = vec![entry.clone()];
    while let Some(key) = worklist.pop() {
        let Some(di) = graph.get(&key) else {
            continue;
        };
        let states = flow.in_states.get(&key).cloned().unwrap_or_default();
        if states.is_empty() {
            continue;
        }
        let ins = &di.insn;
        if is_function_return(ins) {
            flow.returns
                .entry(ins.addr & 0xFFFFFF)
                .or_default()
                .extend(states.keys().copied());
            continue;
        }
        let delta = adjusting_tcs
            .get(&key)
            .copied()
            .or_else(|| local_stack_delta(ins));
        let pushed_value: PushedWord = match ins.mnem {
            "PEA" => Some(BTreeSet::from([(ins.operand & 0xFFFF) as u16])),
            "PHA" if !ins.rts_push_targets.is_empty() => Some(
                ins.rts_push_targets
                    .iter()
                    .map(|&t| ((t & 0xFFFF) as u16).wrapping_sub(1))
                    .collect(),
            ),
            _ => None,
        };
        let clobbers_stack = ins.mnem == "STA" && matches!(ins.mode, Mode::Stk | Mode::StkIy);
        // (state after this instruction, the word an RTS goto popped)
        let mut next: Vec<(Option<i32>, PushedWords, Option<BTreeSet<u16>>)> = Vec::new();
        for (height, words) in states {
            let mut popped = None;
            let (new_height, mut new_words) = if restoring_tcs.contains(&key) {
                (Some(0), PushedWords::new())
            } else if let Some(&saved) = stack_restores.get(&key) {
                let mut w = words.clone();
                w.retain(|&at, _| at <= saved);
                // Words between the saved height and here are discarded; a
                // path that reached the restore below the saved height has
                // lost what it would re-expose.
                if height.is_none_or(|h| h < saved) {
                    w.clear();
                }
                (Some(saved), w)
            } else if longjmps.contains(&key) {
                (Some(OUTER_FRAME_HEIGHT), PushedWords::new())
            } else {
                match (height, delta) {
                    (Some(h), Some(d)) => {
                        if ins.dispatch_rts_pop {
                            popped = words.get(&h).cloned().flatten();
                        }
                        let nh = (h + d).clamp(-64, 64);
                        let mut w = words.clone();
                        w.retain(|&at, _| at <= nh);
                        if d == 2 {
                            w.insert(nh, pushed_value.clone());
                        }
                        (Some(nh), w)
                    }
                    _ => (None, PushedWords::new()),
                }
            };
            if clobbers_stack {
                for word in new_words.values_mut() {
                    *word = None;
                }
            }
            flow.out_heights
                .entry(key.clone())
                .or_default()
                .insert(new_height);
            next.push((new_height, new_words, popped));
        }
        for successor in &di.successors {
            if !graph.contains(successor) {
                continue;
            }
            let selector = ((successor.pc & 0xFFFF) as u16).wrapping_sub(1);
            let target = flow.in_states.entry(successor.clone()).or_default();
            let mut changed = false;
            for (height, words, popped) in &next {
                if popped
                    .as_ref()
                    .is_some_and(|values| !values.contains(&selector))
                {
                    continue;
                }
                match target.get_mut(height) {
                    Some(existing) => changed |= merge_words(existing, words),
                    None => {
                        target.insert(*height, words.clone());
                        changed = true;
                    }
                }
            }
            if changed {
                worklist.push(successor.clone());
            }
        }
    }
    flow
}

/// Local height for S reloaded into an enclosing frame (a longjmp). It sits
/// at the clamp floor, so everything after it reads as an outer caller's
/// frame: its returns belong to that caller (return_site_is_partial_nlr),
/// exactly as for any return that has already consumed caller bytes.
const OUTER_FRAME_HEIGHT: i32 = -64;

/// TCS keys that reload a cfg `longjmp_slot` (sole predecessor the LDA the
/// decoder stamped them for). A proven local save/restore of the same slot
/// takes precedence (proven_stack_restores is consulted first).
fn longjmp_restore_keys(graph: &FunctionDecodeGraph) -> HashSet<DecodeKey> {
    let stamped: Vec<&DecodedInsn> = graph
        .insns()
        .iter()
        .filter(|d| d.insn.longjmp_restore)
        .collect();
    if stamped.is_empty() {
        return HashSet::new();
    }
    let mut predecessors: HashMap<&DecodeKey, Vec<&DecodedInsn>> = HashMap::new();
    for di in graph.insns() {
        for successor in &di.successors {
            predecessors.entry(successor).or_default().push(di);
        }
    }
    stamped
        .into_iter()
        .filter(|tcs| {
            let lda_pc = (tcs.insn.addr & 0xFFFFFF).wrapping_sub(3);
            predecessors.get(&tcs.key).is_some_and(|preds| {
                !preds.is_empty()
                    && preds.iter().all(|p| {
                        p.insn.mnem == "LDA"
                            && p.insn.mode == Mode::Abs
                            && (p.insn.addr & 0xFFFFFF) == lda_pc
                    })
            })
        })
        .map(|tcs| tcs.key.clone())
        .collect()
}

/// An architectural return from the function being summarized. An RTS the
/// decoder proved to pop this function's own pushed word is a local goto.
fn is_function_return(ins: &Insn) -> bool {
    matches!(ins.mnem, "RTS" | "RTL" | "RTI") && !ins.dispatch_rts_pop
}

/// Local guest-stack height change of one decoded instruction; `None` for an
/// S rewrite the dataflow cannot follow (TCS/TXS).
fn local_stack_delta(ins: &Insn) -> Option<i32> {
    if ins.dispatch_rts_pop {
        return Some(-2);
    }
    if ins.dispatch_consumed_stack_bytes != 0 {
        return Some(-(ins.dispatch_consumed_stack_bytes as i32));
    }
    if ins.callee_stack_args != 0 {
        return Some(-(ins.callee_stack_args as i32));
    }
    if ins.mnem == "PEI" && ins.dispatch_stack_pointer {
        return Some(0);
    }
    // The decoded PHA tail dispatcher consumes the synthetic PHA/RTS
    // pair and applies SEP #$30 before its successors. The handler sees
    // the inherited caller frame, with no additional local stack bytes.
    if ins.mnem == "PHA" && ins.dispatch_terminal && ins.dispatch_entries.is_some() {
        return Some(0);
    }
    match ins.mnem {
        "PEA" | "PEI" | "PER" | "PHD" => Some(2),
        "PHP" | "PHB" | "PHK" => Some(1),
        "PHA" => Some(if (ins.m_flag & 1) != 0 { 1 } else { 2 }),
        "PHX" | "PHY" => Some(if (ins.x_flag & 1) != 0 { 1 } else { 2 }),
        "PLD" => Some(-2),
        "PLP" | "PLB" => Some(-1),
        "PLA" => Some(if (ins.m_flag & 1) != 0 { -1 } else { -2 }),
        "PLX" | "PLY" => Some(if (ins.x_flag & 1) != 0 { -1 } else { -2 }),
        "TCS" | "TXS" => None,
        _ => Some(0),
    }
}

/// Deterministic structured diagnostic for the env-gated solver snapshot.
pub fn function_return_stack_delta_states(
    graph: &FunctionDecodeGraph,
) -> std::collections::BTreeMap<u32, Vec<Option<i32>>> {
    return_stack_delta_states(graph)
        .into_iter()
        .map(|(pc24, states)| {
            let mut states: Vec<_> = states.into_iter().collect();
            states.sort();
            (pc24, states)
        })
        .collect()
}

fn return_frame_size(ins: &Insn) -> Option<i32> {
    match ins.mnem {
        "RTS" => Some(2),
        "RTL" => Some(3),
        _ => None,
    }
}

// A negative delta has already consumed caller bytes. Its eventual return
// belongs to an outer caller, not to the function being summarized. The same
// exclusion applies to a positive partial frame rewritten by RTS/RTL.
fn return_site_is_partial_nlr(
    ins: &Insn,
    states_by_pc: &HashMap<u32, HashSet<Option<i32>>>,
) -> bool {
    let Some(frame) = return_frame_size(ins) else {
        return false;
    };
    let Some(states) = states_by_pc.get(&(ins.addr & 0xFFFFFF)) else {
        return false;
    };
    !states.is_empty()
        && states.iter().all(
            |state| matches!(state, Some(value) if *value < 0 || (*value > 0 && *value < frame)),
        )
}

/// Exit-equation dependency recorded when some RTS/RTL may pop a frame this
/// variant did not receive (an unproven nonlocal return). It names no callee:
/// it can never become known, so the variant's exit stays unsolved.
pub const NONLOCAL_RETURN_DEPENDENCY: (u32, u8, u8) = (0xFFFF_FFFF, 0, 0);

fn has_unproven_nonlocal_return(
    graph: &FunctionDecodeGraph,
    states_by_pc: &HashMap<u32, HashSet<Option<i32>>>,
) -> bool {
    for di in graph.insns() {
        let ins = &di.insn;
        if !is_function_return(ins) {
            continue;
        }
        let frame = return_frame_size(ins);
        for state in states_by_pc
            .get(&(ins.addr & 0xFFFFFF))
            .into_iter()
            .flatten()
        {
            match state {
                None => return true,
                Some(value) if *value > 0 && frame.is_none_or(|size| *value >= size) => {
                    return true;
                }
                _ => {}
            }
        }
    }
    false
}

/// Return this graph's local exits and exact tail/dispatch exit dependencies.
/// This equation form lets the whole-program analyzer prove a closed recursive
/// component without guessing that any callee preserves M/X.
pub fn function_exit_mx_equation(
    graph: &FunctionDecodeGraph,
) -> (HashSet<(u8, u8)>, HashSet<(u32, u8, u8)>) {
    let mut local_modes = HashSet::new();
    let mut dependencies = HashSet::new();
    let return_states = return_stack_delta_states(graph);
    if has_unproven_nonlocal_return(graph, &return_states) {
        dependencies.insert(NONLOCAL_RETURN_DEPENDENCY);
    }

    for di in graph.insns() {
        let ins = &di.insn;
        if is_function_return(ins) {
            if return_site_is_partial_nlr(ins, &return_states) {
                continue;
            }
            local_modes.insert((ins.m_flag & 1, ins.x_flag & 1));
            continue;
        }
        let tail_keys = direct_tail_exit_keys(graph, di);
        if !tail_keys.is_empty() {
            dependencies.extend(
                tail_keys
                    .into_iter()
                    .map(|(target, m, x)| (target & 0xFFFFFF, m & 1, x & 1)),
            );
            continue;
        }
        let is_dispatch_term = ins.dispatch_entries.is_some()
            && di.successors.is_empty()
            && matches!(ins.mnem, "JSL" | "JMP");
        if !is_dispatch_term {
            continue;
        }
        let site_m = ins.m_flag & 1;
        let site_x = ins.x_flag & 1;
        let dispatcher_bank = (ins.addr >> 16) & 0xFF;
        let kind = ins.dispatch_kind.as_deref();
        for &entry in ins.dispatch_entries.as_deref().unwrap_or(&[]) {
            if entry == 0 {
                continue;
            }
            let target = if kind == Some("long") {
                entry & 0xFFFFFF
            } else {
                (dispatcher_bank << 16) | (entry & 0xFFFF)
            };
            dependencies.insert((target, site_m, site_x));
        }
    }
    for (_, target) in &graph.boundary_exits {
        dependencies.insert((target.pc & 0xFFFFFF, target.m & 1, target.x & 1));
    }
    (local_modes, dependencies)
}

fn lookup_exit_mx(
    mapping: RomMapping,
    callee_exit_mx: Option<&HashMap<(u32, u8, u8), (u8, u8)>>,
    pc24: u32,
    m: u8,
    x: u8,
) -> Option<(u8, u8)> {
    let map = callee_exit_mx?;
    crate::source_reads::fact("exit", pc24, m, x);
    let key = (pc24 & 0xFFFFFF, m & 1, x & 1);
    map.get(&key).copied().or_else(|| {
        let bank = (pc24 >> 16) & 0xFF;
        if execution_mirror_bank(mapping, bank).is_some() {
            map.get(&((pc24 ^ 0x800000) & 0xFFFFFF, m & 1, x & 1))
                .copied()
        } else {
            None
        }
    })
}

fn lookup_exit_mx_modes(
    mapping: RomMapping,
    callee_exit_mx: Option<&HashMap<(u32, u8, u8), (u8, u8)>>,
    callee_exit_mx_modes: Option<&HashMap<(u32, u8, u8), Vec<(u8, u8)>>>,
    pc24: u32,
    m: u8,
    x: u8,
) -> Option<Vec<(u8, u8)>> {
    if let Some(exact) = lookup_exit_mx(mapping, callee_exit_mx, pc24, m, x) {
        return Some(vec![(exact.0 & 1, exact.1 & 1)]);
    }
    let map = callee_exit_mx_modes?;
    crate::source_reads::fact("exit", pc24, m, x);
    let key = (pc24 & 0xFFFFFF, m & 1, x & 1);
    let mut result = map.get(&key).cloned().or_else(|| {
        let bank = (pc24 >> 16) & 0xFF;
        if execution_mirror_bank(mapping, bank).is_some() {
            map.get(&((pc24 ^ 0x800000) & 0xFFFFFF, m & 1, x & 1))
                .cloned()
        } else {
            None
        }
    })?;
    result
        .iter_mut()
        .for_each(|pair| *pair = (pair.0 & 1, pair.1 & 1));
    result.sort();
    result.dedup();
    Some(result)
}

/// Exit (m, x) meet across a function's return paths; (None, None) if ambiguous.
/// Port of `analyze_function_exit_mx`.
pub fn analyze_function_exit_mx(
    graph: &FunctionDecodeGraph,
    callee_exit_mx: Option<&HashMap<(u32, u8, u8), (u8, u8)>>,
) -> (Option<u8>, Option<u8>) {
    let mapping = graph.rom_mapping;
    fn accumulate(
        em: u8,
        ex: u8,
        exit_m: &mut Option<u8>,
        exit_x: &mut Option<u8>,
        have_any: &mut bool,
        m_ambig: &mut bool,
        x_ambig: &mut bool,
    ) {
        if !*have_any {
            *exit_m = Some(em);
            *exit_x = Some(ex);
            *have_any = true;
            return;
        }
        if !*m_ambig && *exit_m != Some(em) {
            *m_ambig = true;
        }
        if !*x_ambig && *exit_x != Some(ex) {
            *x_ambig = true;
        }
    }

    let return_states = return_stack_delta_states(graph);
    if has_unproven_nonlocal_return(graph, &return_states) {
        return (None, None);
    }

    let mut exit_m: Option<u8> = None;
    let mut exit_x: Option<u8> = None;
    let mut have_any = false;
    let mut m_ambig = false;
    let mut x_ambig = false;

    for di in graph.insns() {
        let ins = &di.insn;
        if is_function_return(ins) {
            if return_site_is_partial_nlr(ins, &return_states) {
                continue;
            }
            accumulate(
                ins.m_flag & 1,
                ins.x_flag & 1,
                &mut exit_m,
                &mut exit_x,
                &mut have_any,
                &mut m_ambig,
                &mut x_ambig,
            );
            continue;
        }
        let tail_keys = direct_tail_exit_keys(graph, di);
        if !tail_keys.is_empty() {
            for (target, site_m, site_x) in tail_keys {
                let Some((em, ex)) =
                    lookup_exit_mx(mapping, callee_exit_mx, target, site_m, site_x)
                else {
                    return (None, None);
                };
                accumulate(
                    em & 1,
                    ex & 1,
                    &mut exit_m,
                    &mut exit_x,
                    &mut have_any,
                    &mut m_ambig,
                    &mut x_ambig,
                );
            }
            continue;
        }
        let is_dispatch_term = ins.dispatch_entries.is_some()
            && di.successors.is_empty()
            && (ins.mnem == "JSL" || ins.mnem == "JMP");
        if is_dispatch_term {
            let cem = match callee_exit_mx {
                Some(c) => c,
                None => return (None, None),
            };
            let site_m = ins.m_flag & 1;
            let site_x = ins.x_flag & 1;
            let dispatcher_bank = (ins.addr >> 16) & 0xFF;
            let kind = ins.dispatch_kind.as_deref();
            for &entry in ins.dispatch_entries.as_deref().unwrap_or(&[]) {
                if entry == 0 {
                    continue;
                }
                let tgt_pc24 = if kind == Some("long") {
                    entry & 0xFFFFFF
                } else {
                    (dispatcher_bank << 16) | (entry & 0xFFFF)
                };
                crate::source_reads::fact("exit", tgt_pc24, site_m, site_x);
                match cem.get(&(tgt_pc24, site_m, site_x)) {
                    None => return (None, None),
                    Some(&(hm, hx)) => accumulate(
                        hm & 1,
                        hx & 1,
                        &mut exit_m,
                        &mut exit_x,
                        &mut have_any,
                        &mut m_ambig,
                        &mut x_ambig,
                    ),
                }
            }
        }
    }

    for (_, target) in &graph.boundary_exits {
        let Some((em, ex)) = lookup_exit_mx(mapping, callee_exit_mx, target.pc, target.m, target.x)
        else {
            return (None, None);
        };
        accumulate(
            em & 1,
            ex & 1,
            &mut exit_m,
            &mut exit_x,
            &mut have_any,
            &mut m_ambig,
            &mut x_ambig,
        );
    }

    if m_ambig {
        exit_m = None;
    }
    if x_ambig {
        exit_x = None;
    }
    if !have_any {
        return (None, None);
    }
    (exit_m, exit_x)
}

/// Concrete set of (m, x) states at exits, or None. Port of
/// `analyze_function_exit_mx_modes`.
pub fn analyze_function_exit_mx_modes(
    graph: &FunctionDecodeGraph,
    callee_exit_mx: Option<&HashMap<(u32, u8, u8), (u8, u8)>>,
) -> Option<Vec<(u8, u8)>> {
    analyze_function_exit_mx_modes_with_sets(graph, callee_exit_mx, None)
}

/// Concrete exit states with exact and multi-mode callee facts composed
/// through direct tail chains and dispatch terminators.
pub fn analyze_function_exit_mx_modes_with_sets(
    graph: &FunctionDecodeGraph,
    callee_exit_mx: Option<&HashMap<(u32, u8, u8), (u8, u8)>>,
    callee_exit_mx_modes: Option<&HashMap<(u32, u8, u8), Vec<(u8, u8)>>>,
) -> Option<Vec<(u8, u8)>> {
    let mapping = graph.rom_mapping;
    let return_states = return_stack_delta_states(graph);
    if has_unproven_nonlocal_return(graph, &return_states) {
        return None;
    }
    let mut modes: HashSet<(u8, u8)> = HashSet::new();
    for di in graph.insns() {
        let ins = &di.insn;
        if is_function_return(ins) {
            if return_site_is_partial_nlr(ins, &return_states) {
                continue;
            }
            modes.insert((ins.m_flag & 1, ins.x_flag & 1));
            continue;
        }
        let tail_keys = direct_tail_exit_keys(graph, di);
        if !tail_keys.is_empty() {
            for (target, site_m, site_x) in tail_keys {
                modes.extend(lookup_exit_mx_modes(
                    mapping,
                    callee_exit_mx,
                    callee_exit_mx_modes,
                    target,
                    site_m,
                    site_x,
                )?);
            }
            continue;
        }
        let is_dispatch_term = ins.dispatch_entries.is_some()
            && di.successors.is_empty()
            && (ins.mnem == "JSL" || ins.mnem == "JMP");
        if is_dispatch_term {
            let site_m = ins.m_flag & 1;
            let site_x = ins.x_flag & 1;
            let dispatcher_bank = (ins.addr >> 16) & 0xFF;
            let kind = ins.dispatch_kind.as_deref();
            for &entry in ins.dispatch_entries.as_deref().unwrap_or(&[]) {
                if entry == 0 {
                    continue;
                }
                let tgt_pc24 = if kind == Some("long") {
                    entry & 0xFFFFFF
                } else {
                    (dispatcher_bank << 16) | (entry & 0xFFFF)
                };
                modes.extend(lookup_exit_mx_modes(
                    mapping,
                    callee_exit_mx,
                    callee_exit_mx_modes,
                    tgt_pc24,
                    site_m,
                    site_x,
                )?);
            }
        }
    }

    for (_, target) in &graph.boundary_exits {
        modes.extend(lookup_exit_mx_modes(
            mapping,
            callee_exit_mx,
            callee_exit_mx_modes,
            target.pc,
            target.m,
            target.x,
        )?);
    }
    if !graph.unresolved_indirects.is_empty()
        || !graph.suppressed_indirect_calls.is_empty()
        || !graph.unknown_callee_exit_sites.is_empty()
    {
        return None;
    }
    // Empty is a complete proof for a closed graph with no architectural
    // return path; None is reserved for unresolved dependencies.
    let mut v: Vec<(u8, u8)> = modes.into_iter().collect();
    v.sort();
    Some(v)
}

/// Classify a JSL-jump-table dispatch helper: Some("short"|"long") or None.
/// Port of `classify_dispatch_helper`.
pub fn classify_dispatch_helper(
    rom: &[u8],
    mapping: RomMapping,
    bank: u32,
    addr: u32,
) -> Option<&'static str> {
    classify_dispatch_helper_with_barrier(rom, mapping, bank, addr, None)
}

/// `classify_dispatch_helper` that refuses a classification whose scanned
/// instructions include a cfg `mod_hook` / `mod_hook_target` PC past the entry.
pub fn classify_dispatch_helper_with_barrier(
    rom: &[u8],
    mapping: RomMapping,
    bank: u32,
    addr: u32,
    barrier: Option<&std::collections::BTreeSet<u32>>,
) -> Option<&'static str> {
    let mut insns: Vec<Insn> = Vec::new();
    let mut pc = addr & 0xFFFF;
    let mut m = 1u8;
    let mut x = 1u8;
    let mut safety = 0;
    while safety < 256 {
        safety += 1;
        // cfg `mod_hook` / `mod_hook_target` past the entry: a host callback
        // (or a redirect) may change A, X, Y, D or memory mid-idiom.
        if pc != (addr & 0xFFFF)
            && barrier.is_some_and(|b| b.contains(&(((bank & 0xFF) << 16) | pc)))
        {
            return None;
        }
        if !is_rom_address(mapping, bank, pc) {
            return None;
        }
        let offset = rom_offset_opt(mapping, bank, pc)?;
        if !crate::source_reads::available(rom, offset + 1) {
            return None;
        }
        let ins = decode_insn(rom, offset, pc, bank, m, x)?;
        let mnem = ins.mnem;
        let length = ins.length;
        if mnem == "REP" {
            if ins.operand & 0x20 != 0 {
                m = 0;
            }
            if ins.operand & 0x10 != 0 {
                x = 0;
            }
        } else if mnem == "SEP" {
            if ins.operand & 0x20 != 0 {
                m = 1;
            }
            if ins.operand & 0x10 != 0 {
                x = 1;
            }
        }
        let stop = matches!(
            mnem,
            "RTS" | "RTL" | "RTI" | "BRA" | "BRL" | "JMP" | "JML" | "STP"
        );
        insns.push(ins);
        if stop {
            break;
        }
        pc = (pc + length as u32) & 0xFFFF;
    }

    if insns.is_empty() {
        return None;
    }
    if !insns.iter().any(|i| i.mnem == "PLA" || i.mnem == "PLY") {
        return None;
    }
    let last = insns.last().unwrap();
    if !(last.mnem == "JMP" && matches!(last.mode, Mode::Indir | Mode::IndirX | Mode::IndirL)) {
        return None;
    }
    let mut asl_seen = false;
    let mut has_adc = false;
    for ins in &insns {
        if !asl_seen {
            if ins.mnem == "ASL" && ins.mode == Mode::Acc {
                asl_seen = true;
            }
            continue;
        }
        if ins.mnem == "ADC" {
            has_adc = true;
        }
        if ins.mnem == "TAY" || ins.mnem == "TAX" {
            return Some(if has_adc { "long" } else { "short" });
        }
    }
    None
}

/// Detect a subroutine that advances its stacked return address past a fixed
/// number of inline argument bytes. Port of Python's
/// `detect_inline_arg_bytes`.
///
/// This deliberately recognizes narrow return-address adjustment idioms.
/// Instructions that clobber the tracked carrier register reset that carrier,
/// which keeps ordinary routines that merely inspect their return address from
/// being classified as inline-argument callees.
pub fn detect_inline_arg_bytes(
    rom: &[u8],
    mapping: RomMapping,
    bank: u32,
    addr: u32,
    entry_m: u8,
    entry_x: u8,
) -> Option<u8> {
    detect_inline_arg_bytes_with_barrier(rom, mapping, bank, addr, entry_m, entry_x, None)
}

/// `detect_inline_arg_bytes` that refuses a match whose scanned instructions
/// include a cfg `mod_hook` / `mod_hook_target` PC past the entry.
pub fn detect_inline_arg_bytes_with_barrier(
    rom: &[u8],
    mapping: RomMapping,
    bank: u32,
    addr: u32,
    entry_m: u8,
    entry_x: u8,
    barrier: Option<&std::collections::BTreeSet<u32>>,
) -> Option<u8> {
    fn preserves_a(opcode: u8) -> bool {
        matches!(
            opcode,
            0x85 | 0x8D
                | 0x8F
                | 0x95
                | 0x9D
                | 0x99
                | 0x92
                | 0x87
                | 0x97
                | 0x81
                | 0x91
                | 0x9C
                | 0x9E
                | 0x86
                | 0x8E
                | 0x96
                | 0x84
                | 0x8C
                | 0x94
                | 0x18
                | 0x38
                | 0xD8
                | 0xF8
                | 0x58
                | 0x78
                | 0xB8
                | 0xAA
                | 0xA8
                | 0xE8
                | 0xC8
                | 0xCA
                | 0x88
                | 0xA2
                | 0xA6
                | 0xB6
                | 0xAE
                | 0xBE
                | 0xA0
                | 0xA4
                | 0xB4
                | 0xAC
                | 0xBC
                | 0xE0
                | 0xE4
                | 0xEC
                | 0xC0
                | 0xC4
                | 0xCC
                | 0x48
                | 0xDA
                | 0x5A
                | 0x08
                | 0x8B
                | 0x4B
                | 0x0B
                | 0xEA
                | 0x42
        )
    }

    fn mutates_y(opcode: u8) -> bool {
        matches!(
            opcode,
            0x44 | 0x54 | 0xA0 | 0xA4 | 0xB4 | 0xAC | 0xBC | 0xC8 | 0x88 | 0x7A | 0xA8 | 0x9B
        )
    }

    fn mutates_x(opcode: u8) -> bool {
        matches!(
            opcode,
            0x44 | 0x54
                | 0xA2
                | 0xA6
                | 0xB6
                | 0xAE
                | 0xBE
                | 0xE8
                | 0xCA
                | 0xFA
                | 0xAA
                | 0xBA
                | 0xBB
        )
    }

    fn breaks_carrier_flow(opcode: u8) -> bool {
        matches!(
            opcode,
            0x00 | 0x02
                | 0x10
                | 0x20
                | 0x22
                | 0x30
                | 0x40
                | 0x4C
                | 0x50
                | 0x5C
                | 0x60
                | 0x6B
                | 0x70
                | 0x80
                | 0x82
                | 0x90
                | 0xB0
                | 0xD0
                | 0xDC
                | 0xF0
                | 0x6C
                | 0x7C
        )
    }

    fn return_mask(start: i32, size: u8) -> u8 {
        let end = start + i32::from(size);
        let mut mask = 0;
        if start <= 1 && 1 < end {
            mask |= 0b01;
        }
        if start <= 2 && 2 < end {
            mask |= 0b10;
        }
        mask
    }

    fn return_bytes_valid(valid: u8, start: i32, size: u8) -> bool {
        if start != 1 || !matches!(size, 1 | 2) {
            return false;
        }
        let mask = (1u8 << size) - 1;
        valid & mask == mask
    }

    fn invalidate_stack_write(
        valid: &mut u8,
        status_slots: &mut HashMap<i32, (u8, u8, Option<u8>)>,
        start: i32,
        size: u8,
    ) {
        *valid &= !return_mask(start, size);
        for pos in start..start + i32::from(size) {
            status_slots.remove(&pos);
        }
    }

    fn push_bytes(
        depth: &mut i32,
        valid: &mut u8,
        status_slots: &mut HashMap<i32, (u8, u8, Option<u8>)>,
        size: u8,
    ) -> i32 {
        *depth -= i32::from(size);
        let start = *depth + 1;
        invalidate_stack_write(valid, status_slots, start, size);
        start
    }

    let mut pc = addr & 0xFFFF;
    let mut m = entry_m & 1;
    let mut x = entry_x & 1;
    let mut stack_depth = 0i32;
    let mut return_valid = 0b11u8;
    let mut status_slots: HashMap<i32, (u8, u8, Option<u8>)> = HashMap::new();
    let mut a_slot: Option<u8> = None;
    let mut a_slot_size = 0u8;
    let mut a_pulled = false;
    let mut a_pulled_size = 0u8;
    let mut a_added = 0u32;
    let mut a_carry: Option<u8> = None;
    // Decimal flag: Some(0) binary, Some(1) BCD, None unknown. ADC #imm only
    // yields a usable constant in binary mode, so anything else stops the match.
    let mut decimal: Option<u8> = Some(0);
    let mut y_slot: Option<u8> = None;
    let mut y_slot_size = 0u8;
    let mut y_pulled = false;
    let mut y_pulled_size = 0u8;
    let mut y_added = 0u32;
    let mut x_pulled = false;
    let mut x_pulled_size = 0u8;
    let mut x_added = 0u32;

    for _ in 0..96 {
        // cfg `mod_hook` / `mod_hook_target` past the entry: a host callback
        // (or a redirect) may change A, X, Y, D or memory mid-idiom.
        if pc != (addr & 0xFFFF)
            && barrier.is_some_and(|b| b.contains(&(((bank & 0xFF) << 16) | pc)))
        {
            return None;
        }
        let offset = rom_offset_opt(mapping, bank, pc)?;
        if !crate::source_reads::available(rom, offset + 1) {
            return None;
        }
        let ins = decode_insn(rom, offset, pc, bank, m, x)?;
        if is_terminator(ins.mnem) {
            return None;
        }

        match ins.mnem {
            "REP" => {
                if ins.operand & 0x20 != 0 {
                    let changed = m != 0;
                    m = 0;
                    if changed {
                        a_slot = None;
                        a_slot_size = 0;
                        a_pulled = false;
                        a_pulled_size = 0;
                        a_added = 0;
                        a_carry = None;
                    }
                }
                if ins.operand & 0x10 != 0 {
                    let changed = x != 0;
                    x = 0;
                    if changed {
                        y_slot = None;
                        y_slot_size = 0;
                        y_pulled = false;
                        y_pulled_size = 0;
                        y_added = 0;
                        x_pulled = false;
                        x_pulled_size = 0;
                        x_added = 0;
                    }
                }
                if ins.operand & 0x01 != 0 && (a_slot.is_some() || a_pulled) {
                    a_carry = Some(0);
                }
                if ins.operand & 0x08 != 0 {
                    decimal = Some(0);
                }
            }
            "SEP" => {
                if ins.operand & 0x20 != 0 {
                    let changed = m != 1;
                    m = 1;
                    if changed {
                        a_slot = None;
                        a_slot_size = 0;
                        a_pulled = false;
                        a_pulled_size = 0;
                        a_added = 0;
                        a_carry = None;
                    }
                }
                if ins.operand & 0x10 != 0 {
                    let changed = x != 1;
                    x = 1;
                    if changed {
                        y_slot = None;
                        y_slot_size = 0;
                        y_pulled = false;
                        y_pulled_size = 0;
                        y_added = 0;
                        x_pulled = false;
                        x_pulled_size = 0;
                        x_added = 0;
                    }
                }
                if ins.operand & 0x01 != 0 && (a_slot.is_some() || a_pulled) {
                    a_carry = Some(1);
                }
                if ins.operand & 0x08 != 0 {
                    decimal = Some(1);
                }
            }
            "LDA" if ins.mode == Mode::Stk => {
                let slot = (ins.operand & 0xFF) as u8;
                let size = if m != 0 { 1 } else { 2 };
                let tracked = return_bytes_valid(return_valid, stack_depth + i32::from(slot), size);
                a_slot = tracked.then_some(slot);
                a_slot_size = if tracked { size } else { 0 };
                a_pulled = false;
                a_pulled_size = 0;
                a_added = 0;
                a_carry = None;
            }
            "PLA" => {
                let size = if m != 0 { 1 } else { 2 };
                a_slot = None;
                a_slot_size = 0;
                a_pulled = return_bytes_valid(return_valid, stack_depth + 1, size);
                a_pulled_size = if a_pulled { size } else { 0 };
                a_added = 0;
                a_carry = None;
                stack_depth += i32::from(size);
            }
            "TAY" => {
                let tracked = m == x && (a_slot.is_some() || a_pulled);
                y_slot = if tracked { a_slot } else { None };
                y_slot_size = if tracked { a_slot_size } else { 0 };
                y_pulled = tracked && a_pulled;
                y_pulled_size = if y_pulled { a_pulled_size } else { 0 };
                y_added = if tracked { a_added } else { 0 };
            }
            "TYA" => {
                let tracked = m == x && (y_slot.is_some() || y_pulled);
                a_slot = if tracked { y_slot } else { None };
                a_slot_size = if tracked { y_slot_size } else { 0 };
                a_pulled = tracked && y_pulled;
                a_pulled_size = if a_pulled { y_pulled_size } else { 0 };
                a_added = if tracked { y_added } else { 0 };
                a_carry = None;
            }
            "CLC" => {
                if a_slot.is_some() || a_pulled {
                    a_carry = Some(0);
                }
            }
            "SEC" => {
                if a_slot.is_some() || a_pulled {
                    a_carry = Some(1);
                }
            }
            "ADC" if ins.opcode == 0x69 && (a_slot.is_some() || a_pulled) => {
                if let (Some(carry), Some(0)) = (a_carry, decimal) {
                    let width_mask = if m != 0 { 0xFF } else { 0xFFFF };
                    a_added = (a_added + ins.operand + u32::from(carry)) & width_mask;
                } else {
                    a_slot = None;
                    a_slot_size = 0;
                    a_pulled = false;
                    a_pulled_size = 0;
                    a_added = 0;
                }
                a_carry = None;
            }
            "STA" if ins.opcode == 0x83 && ins.mode == Mode::Stk => {
                let slot = (ins.operand & 0xFF) as u8;
                let size = if m != 0 { 1 } else { 2 };
                let start = stack_depth + i32::from(slot);
                let writeback = a_slot == Some(slot) && a_slot_size == size && start == 1;
                let mask = return_mask(start, size);
                if writeback && a_added != 0 && (return_valid | mask) == 0b11 {
                    return u8::try_from(a_added).ok();
                }
                invalidate_stack_write(&mut return_valid, &mut status_slots, start, size);
                if writeback && a_added == 0 {
                    return_valid |= mask;
                }
            }
            "PHA" => {
                let size = if m != 0 { 1 } else { 2 };
                let start =
                    push_bytes(&mut stack_depth, &mut return_valid, &mut status_slots, size);
                if a_pulled && a_pulled_size == size && start == 1 {
                    if a_added != 0 {
                        if (return_valid | return_mask(start, size)) == 0b11 {
                            return u8::try_from(a_added).ok();
                        }
                    } else {
                        return_valid |= return_mask(start, size);
                    }
                }
            }
            "PLX" => {
                let size = if x != 0 { 1 } else { 2 };
                x_pulled = return_bytes_valid(return_valid, stack_depth + 1, size);
                x_pulled_size = if x_pulled { size } else { 0 };
                x_added = 0;
                stack_depth += i32::from(size);
            }
            "INX" if x_pulled => {
                x_added = (x_added + 1) & 0xFFFF;
            }
            "PHX" => {
                let size = if x != 0 { 1 } else { 2 };
                let start =
                    push_bytes(&mut stack_depth, &mut return_valid, &mut status_slots, size);
                if x_pulled && x_pulled_size == size && start == 1 {
                    if x_added != 0 {
                        if (return_valid | return_mask(start, size)) == 0b11 {
                            return Some((x_added & 0xFF) as u8);
                        }
                    } else {
                        return_valid |= return_mask(start, size);
                    }
                }
            }
            "PHY" => {
                push_bytes(
                    &mut stack_depth,
                    &mut return_valid,
                    &mut status_slots,
                    if x != 0 { 1 } else { 2 },
                );
            }
            "PHP" => {
                let start = push_bytes(&mut stack_depth, &mut return_valid, &mut status_slots, 1);
                status_slots.insert(start, (m, x, decimal));
            }
            "PHB" | "PHK" => {
                push_bytes(&mut stack_depth, &mut return_valid, &mut status_slots, 1);
            }
            "PHD" => {
                push_bytes(&mut stack_depth, &mut return_valid, &mut status_slots, 2);
            }
            "PEA" | "PEI" | "PER" => {
                push_bytes(&mut stack_depth, &mut return_valid, &mut status_slots, 2);
                a_slot = None;
                a_slot_size = 0;
                a_pulled = false;
                a_pulled_size = 0;
                a_added = 0;
                a_carry = None;
            }
            "PLY" => {
                stack_depth += if x != 0 { 1 } else { 2 };
                a_slot = None;
                a_slot_size = 0;
                a_pulled = false;
                a_pulled_size = 0;
                a_added = 0;
                a_carry = None;
                y_slot = None;
                y_slot_size = 0;
                y_pulled = false;
                y_pulled_size = 0;
                y_added = 0;
            }
            "PLB" => {
                stack_depth += 1;
                a_slot = None;
                a_slot_size = 0;
                a_pulled = false;
                a_pulled_size = 0;
                a_added = 0;
                a_carry = None;
            }
            "PLD" => {
                stack_depth += 2;
                a_slot = None;
                a_slot_size = 0;
                a_pulled = false;
                a_pulled_size = 0;
                a_added = 0;
                a_carry = None;
            }
            "PLP" => {
                let saved = status_slots.remove(&(stack_depth + 1))?;
                stack_depth += 1;
                // The pulled status byte carries D as well as M/X, so the
                // matching PHP records all three.
                (m, x, decimal) = saved;
                a_slot = None;
                a_slot_size = 0;
                a_pulled = false;
                a_pulled_size = 0;
                a_added = 0;
                a_carry = None;
                y_slot = None;
                y_slot_size = 0;
                y_pulled = false;
                y_pulled_size = 0;
                y_added = 0;
                x_pulled = false;
                x_pulled_size = 0;
                x_added = 0;
            }
            "TXS" | "TCS" | "XCE" => return None,
            _ if breaks_carrier_flow(ins.opcode) => {
                a_slot = None;
                a_slot_size = 0;
                a_pulled = false;
                a_pulled_size = 0;
                a_added = 0;
                a_carry = None;
                y_slot = None;
                y_slot_size = 0;
                y_pulled = false;
                y_pulled_size = 0;
                y_added = 0;
                x_pulled = false;
                x_pulled_size = 0;
                x_added = 0;
            }
            _ if preserves_a(ins.opcode) => {
                if matches!(ins.opcode, 0xE0 | 0xE4 | 0xEC | 0xC0 | 0xC4 | 0xCC) {
                    a_carry = None;
                } else if ins.opcode == 0xD8 {
                    decimal = Some(0);
                } else if ins.opcode == 0xF8 {
                    decimal = Some(1);
                }
                if mutates_y(ins.opcode) {
                    y_slot = None;
                    y_slot_size = 0;
                    y_pulled = false;
                    y_pulled_size = 0;
                    y_added = 0;
                }
                if mutates_x(ins.opcode) {
                    x_pulled = false;
                    x_pulled_size = 0;
                    x_added = 0;
                }
            }
            _ => {
                a_slot = None;
                a_slot_size = 0;
                a_pulled = false;
                a_pulled_size = 0;
                a_added = 0;
                a_carry = None;
                if mutates_y(ins.opcode) {
                    y_slot = None;
                    y_slot_size = 0;
                    y_pulled = false;
                    y_pulled_size = 0;
                    y_added = 0;
                }
                if mutates_x(ins.opcode) {
                    x_pulled = false;
                    x_pulled_size = 0;
                    x_added = 0;
                }
            }
        }
        pc = (pc + ins.length as u32) & 0xFFFF;
    }
    None
}

/// Active cartridge mapping returning `None` for addresses outside a ROM window.
fn rom_offset_opt(mapping: RomMapping, bank: u32, addr: u32) -> Option<usize> {
    is_rom_address(mapping, bank, addr).then(|| addr_to_rom_offset(mapping, bank, addr, &[]))
}

// ── Decode-dependency derivation (for the emit-output cache) ──────────────────
//
// `decode_function` is pure in (rom, bank, start, m, x, end, env). Across the
// orchestrator's ~6 auto-promote passes the same functions are re-decoded +
// re-EMITTED tens of times. The only env inputs that VARY across passes are
// `callee_exit_mx` / `callee_exit_mx_modes` (grow as routes are discovered) and
// `sibling_entry_pcs` (grows as a bank gains entries); the rest (data_regions,
// reloc, dispatch_helpers, inline_skip, indirect_dispatch, …) are fixed once.
//
// `compute_deps` extracts, from a decoded graph, the exact decode-varying inputs
// that graph consulted: every `callee_exit_mx`/`_modes` (key→value) pair (every
// JSR-len3 / JSL static call target at its call-site (m,x), plus the bank-mirror
// key — exactly the keys `labeled_successors` queries) and the set of imported
// successor PCs (for the sibling dependency). `decode_deps_match` then tests
// whether those recorded deps still hold under a later `env`; when they do,
// re-decoding would produce an identical graph. The EmitCache (in emit.rs) pairs
// this with a graph-derived EMIT-dependency set to memoize the emitted C text.
//
// SAFETY: the caller must keep the *fixed* env (everything except cem/cmm/sibling)
// constant for the cache's lifetime. The orchestrator builds the cache after
// autoroute (dispatch_helpers final) and uses it only on the emit path, which
// always passes that one consistent fixed env.

pub(crate) type CemKey = (u32, u8, u8);
pub(crate) type CemDep = (CemKey, Option<(u8, u8)>);
pub(crate) type CmmDep = (CemKey, Option<Vec<(u8, u8)>>);
type CacheBase = (u32, u32, u8, u8, Option<u32>, bool);

/// The exact `callee_exit_mx` / `_modes` keys `labeled_successors` queries (every
/// JSR-len3/JSL static call target at its call-site (m,x), plus the bank-mirror)
/// and the set of imported successor PCs (for the sibling dependency).
pub(crate) fn compute_deps(
    graph: &FunctionDecodeGraph,
    env: &DecodeEnv,
) -> (Vec<CemDep>, Vec<CmmDep>, Vec<u32>) {
    let mut cem_keys: Vec<CemKey> = Vec::new();
    let mut sib_pcs: Vec<u32> = Vec::new();
    for di in graph.insns() {
        let ins = &di.insn;
        let dispatch_targets: Vec<u32> = if ins.dispatch_call && ins.dispatch_entries.is_some() {
            let bank = (ins.addr >> 16) & 0xFF;
            ins.dispatch_entries
                .as_deref()
                .unwrap_or(&[])
                .iter()
                .copied()
                .filter(|entry| *entry != 0)
                .map(|entry| {
                    if ins.dispatch_kind.as_deref() == Some("long") {
                        entry & 0xFFFFFF
                    } else {
                        addr24(bank, entry & 0xFFFF)
                    }
                })
                .collect()
        } else {
            Vec::new()
        };
        let tp: Option<u32> = if ins.mnem == "JSR" && ins.length == 3 && ins.mode != Mode::IndirX {
            Some(addr24((ins.addr >> 16) & 0xFF, ins.operand & 0xFFFF))
        } else if ins.mnem == "JSL" {
            Some(ins.operand & 0xFFFFFF)
        } else {
            None
        };
        if let Some(tp) = tp {
            cem_keys.push((tp, ins.m_flag, ins.x_flag));
            let tbank = (tp >> 16) & 0xFF;
            if execution_mirror_bank(graph.rom_mapping, tbank).is_some() {
                cem_keys.push((tp ^ 0x800000, ins.m_flag, ins.x_flag));
            }
        }
        for tp in dispatch_targets {
            cem_keys.push((tp, ins.m_flag, ins.x_flag));
            let tbank = (tp >> 16) & 0xFF;
            if execution_mirror_bank(graph.rom_mapping, tbank).is_some() {
                cem_keys.push((tp ^ 0x800000, ins.m_flag, ins.x_flag));
            }
        }
        for s in &di.successors {
            sib_pcs.push(s.pc & 0xFFFF);
        }
    }
    cem_keys.sort_unstable();
    cem_keys.dedup();
    sib_pcs.sort_unstable();
    sib_pcs.dedup();
    let cem = env.callee_exit_mx;
    let cmm = env.callee_exit_mx_modes;
    let deps: Vec<CemDep> = cem_keys
        .iter()
        .map(|k| (*k, cem.and_then(|m| m.get(k)).copied()))
        .collect();
    let mdeps: Vec<CmmDep> = cem_keys
        .iter()
        .map(|k| (*k, cmm.and_then(|m| m.get(k)).cloned()))
        .collect();
    (deps, mdeps, sib_pcs)
}

/// True iff the recorded decode dependencies (the `compute_deps` output of a
/// previously-decoded graph) still hold under the current `env` — i.e. every
/// consulted `callee_exit_mx` / `_modes` key returns the same value and none of
/// the imported successor PCs has since become a sibling entry. When this holds,
/// re-decoding under `env` would produce an identical graph. Extracted from the
/// former `DecodeCache::get_or_decode` check so the emit-output cache can reuse it.
pub(crate) fn decode_deps_match(
    cem_deps: &[CemDep],
    cmm_deps: &[CmmDep],
    sib_deps: &[u32],
    env: &DecodeEnv,
) -> bool {
    let cem = env.callee_exit_mx;
    let cmm = env.callee_exit_mx_modes;
    let sib = env.sibling_entry_pcs;
    if !cem_deps
        .iter()
        .all(|(k, v)| cem.and_then(|m| m.get(k)).copied() == *v)
    {
        return false;
    }
    if !cmm_deps
        .iter()
        .all(|(k, v)| cmm.and_then(|m| m.get(k)).cloned() == *v)
    {
        return false;
    }
    match sib {
        None => true,
        Some(s) => !sib_deps.iter().any(|pc| s.contains(pc)),
    }
}

// ── Decode cache (for the exit-mx fixpoint + dispatch discovery) ──────────────
//
// `exit_mx_detect_and_route` runs a 12-iteration fixpoint over every named entry
// × 4 (m,x), re-decoding the same functions as `callee_exit_mx` evolves — and the
// orchestrator re-runs that whole pass once per auto-promote pass. That single
// function is ~95% of regen wall-clock. This cache memoizes those decodes,
// dependency-keyed on callee_exit_mx exactly like the EmitCache, so it stays
// correct as the fixpoint mutates callee_exit_mx (hits when a function's
// dependencies are stable across iterations/passes).
//
// SAFETY: as with the EmitCache, the FIXED env (dispatch_helpers, reloc,
// inline_skip) must be constant for the cache's lifetime. A given DecodeCache is
// therefore used by ONE caller-env profile (here: exit-mx's env) — never shared
// with the emit path, whose env differs.

#[derive(Default)]
pub struct DecodeCache {
    map: Mutex<HashMap<CacheBase, Vec<DecodeCacheEntry>>>,
    pub hits: AtomicU64,
    pub misses: AtomicU64,
}

struct DecodeCacheEntry {
    cem_deps: Vec<CemDep>,
    cmm_deps: Vec<CmmDep>,
    sib_deps: Vec<u32>,
    graph: Arc<FunctionDecodeGraph>,
}

impl DecodeCache {
    pub fn new() -> Self {
        Self::default()
    }

    /// Decode (bank,start,m,x,end) under `env`, reusing a cached graph when the
    /// recorded dependencies still hold.
    pub fn get_or_decode(
        &self,
        rom: &[u8],
        bank: u32,
        start: u32,
        m: u8,
        x: u8,
        end: Option<u32>,
        env: &DecodeEnv,
    ) -> Arc<FunctionDecodeGraph> {
        let m = m & 1;
        let x = x & 1;
        let base: CacheBase = (
            bank & 0xFF,
            start & 0xFFFF,
            m,
            x,
            end,
            env.callee_exit_mx.is_some(),
        );
        {
            let map = self.map.lock().unwrap();
            if let Some(bucket) = map.get(&base) {
                // Exit facts grow monotonically, so the newest dependency
                // snapshot is overwhelmingly the likely hit on the next
                // fixed-point round.
                for e in bucket.iter().rev() {
                    if decode_deps_match(&e.cem_deps, &e.cmm_deps, &e.sib_deps, env) {
                        self.hits.fetch_add(1, Ordering::Relaxed);
                        return e.graph.clone();
                    }
                }
            }
        }
        let g = Arc::new(decode_function(rom, bank, start, m, x, end, env));
        let (cem_deps, cmm_deps, sib_deps) = compute_deps(&g, env);
        self.misses.fetch_add(1, Ordering::Relaxed);
        self.map
            .lock()
            .unwrap()
            .entry(base)
            .or_default()
            .push(DecodeCacheEntry {
                cem_deps,
                cmm_deps,
                sib_deps,
                graph: g.clone(),
            });
        g
    }

    /// Sequential fast path for analysis.  It avoids taking the cache mutex
    /// 170k+ times while retaining the exact same dependency validation as
    /// `get_or_decode`.  Parallel emit continues to use the thread-safe API.
    pub fn get_or_decode_local(
        &mut self,
        rom: &[u8],
        bank: u32,
        start: u32,
        m: u8,
        x: u8,
        end: Option<u32>,
        env: &DecodeEnv,
    ) -> Arc<FunctionDecodeGraph> {
        let m = m & 1;
        let x = x & 1;
        let base: CacheBase = (
            bank & 0xFF,
            start & 0xFFFF,
            m,
            x,
            end,
            env.callee_exit_mx.is_some(),
        );
        {
            let map = self.map.get_mut().unwrap();
            if let Some(bucket) = map.get(&base) {
                for entry in bucket.iter().rev() {
                    if decode_deps_match(&entry.cem_deps, &entry.cmm_deps, &entry.sib_deps, env) {
                        self.hits.fetch_add(1, Ordering::Relaxed);
                        return entry.graph.clone();
                    }
                }
            }
        }
        let graph = Arc::new(decode_function(rom, bank, start, m, x, end, env));
        let (cem_deps, cmm_deps, sib_deps) = compute_deps(&graph, env);
        self.misses.fetch_add(1, Ordering::Relaxed);
        self.map
            .get_mut()
            .unwrap()
            .entry(base)
            .or_default()
            .push(DecodeCacheEntry {
                cem_deps,
                cmm_deps,
                sib_deps,
                graph: graph.clone(),
            });
        graph
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::insn::decode_insn;

    #[test]
    fn post_state_sep_rep() {
        // SEP #$30 sets both m and x.
        let data = [0xE2, 0x30];
        let i = decode_insn(&data, 0, 0x8000, 0, 0, 0).unwrap();
        let (m, x, _) = post_state(&i, 0, 0, &[]);
        assert_eq!((m, x), (1, 1));
        // REP #$20 clears m only.
        let data = [0xC2, 0x20];
        let i = decode_insn(&data, 0, 0x8000, 1, 1, 1).unwrap();
        let (m, x, _) = post_state(&i, 1, 1, &[]);
        assert_eq!((m, x), (0, 1));
    }

    /// Build a bank-0 ROM with `bytes` placed at local PC $8000.
    fn rom_at_8000(bytes: &[u8]) -> Vec<u8> {
        let mut rom = vec![0u8; 0x8000 + 0x200];
        rom[..bytes.len()].copy_from_slice(bytes);
        rom
    }

    #[test]
    fn detects_direct_inline_argument_adjustment() {
        let rom = rom_at_8000(&[
            0xC2, 0x30, // REP #$30
            0xA3, 0x01, // LDA $01,S
            0x18, // CLC
            0x69, 0x03, 0x00, // ADC #$0003
            0x83, 0x01, // STA $01,S
            0x6B, // RTL
        ]);
        assert_eq!(
            detect_inline_arg_bytes(&rom, RomMapping::LoRom, 0, 0x8000, 1, 1),
            Some(3)
        );
    }

    #[test]
    fn detects_y_carried_inline_argument_adjustment() {
        let rom = rom_at_8000(&[
            0x08, // PHP
            0x8B, // PHB
            0xC2, 0x30, // REP #$30
            0xA3, 0x04, // LDA $04,S
            0x48, // PHA
            0xAB, // PLB
            0xAB, // PLB
            0xA3, 0x03, // LDA $03,S
            0xA8, // TAY
            0xB9, 0x01, 0x00, // LDA $0001,Y
            0x29, 0xFF, 0x00, // AND #$00FF
            0xAA, // TAX
            0x98, // TYA
            0x18, // CLC
            0x69, 0x08, 0x00, // ADC #$0008
            0x83, 0x03, // STA $03,S
            0xAB, // PLB
            0x28, // PLP
            0x6B, // RTL
        ]);
        assert_eq!(
            detect_inline_arg_bytes(&rom, RomMapping::LoRom, 0, 0x8000, 1, 1),
            Some(8)
        );
    }

    #[test]
    fn detects_accumulator_pop_push_inline_argument_adjustment() {
        let rom = rom_at_8000(&[
            0xC2, 0x30, // REP #$30
            0x68, // PLA
            0xA8, // TAY
            0x18, // CLC
            0x69, 0x03, 0x00, // ADC #$0003
            0x48, // PHA
            0x60, // RTS
        ]);
        assert_eq!(
            detect_inline_arg_bytes(&rom, RomMapping::LoRom, 0, 0x8000, 1, 1),
            Some(3)
        );
    }

    #[test]
    fn rejects_accumulator_after_unadjusted_restore() {
        let rom = rom_at_8000(&[
            0xC2, 0x30, // REP #$30
            0x68, // PLA
            0x48, // PHA
            0x18, // CLC
            0x69, 0x03, 0x00, // ADC #$0003
            0x48, // PHA
            0x60, // RTS
        ]);
        assert_eq!(
            detect_inline_arg_bytes(&rom, RomMapping::LoRom, 0, 0x8000, 1, 1),
            None
        );
    }

    #[test]
    fn detects_x_pop_push_inline_argument_adjustment() {
        let rom = rom_at_8000(&[
            0xE2, 0x20, // SEP #$20
            0xC2, 0x10, // REP #$10
            0xFA, // PLX
            0x68, // PLA
            0x48, // PHA
            0xE8, // INX
            0xBD, 0x00, 0x00, // LDA $0000,X
            0xE8, // INX
            0xDA, // PHX
            0x6B, // RTL
        ]);
        assert_eq!(
            detect_inline_arg_bytes(&rom, RomMapping::LoRom, 0, 0x8000, 1, 1),
            Some(2)
        );
    }

    #[test]
    fn rejects_x_carrier_after_x_mutation() {
        let rom = rom_at_8000(&[
            0xC2, 0x10, // REP #$10
            0xFA, // PLX
            0xE8, // INX
            0xA2, 0x34, 0x12, // LDX #$1234
            0xDA, // PHX
            0x6B, // RTL
        ]);
        assert_eq!(
            detect_inline_arg_bytes(&rom, RomMapping::LoRom, 0, 0x8000, 1, 1),
            None
        );
    }

    #[test]
    fn rejects_x_carrier_across_subroutine_call() {
        let rom = rom_at_8000(&[
            0xC2, 0x10, // REP #$10
            0xFA, // PLX
            0xE8, // INX
            0x22, 0x34, 0x12, 0x00, // JSL $001234
            0xDA, // PHX
            0x6B, // RTL
        ]);
        assert_eq!(
            detect_inline_arg_bytes(&rom, RomMapping::LoRom, 0, 0x8000, 1, 1),
            None
        );
    }

    #[test]
    fn rejects_x_save_restore_as_inline_argument_adjustment() {
        let rom = rom_at_8000(&[
            0xC2, 0x10, // REP #$10
            0xDA, // PHX
            0x20, 0x00, 0x81, // JSR $8100
            0xFA, // PLX
            0xE8, // INX
            0xDA, // PHX
            0x20, 0x00, 0x81, // JSR $8100
            0xFA, // PLX
            0x60, // RTS
        ]);
        assert_eq!(
            detect_inline_arg_bytes(&rom, RomMapping::LoRom, 0, 0x8000, 1, 1),
            None
        );
    }

    #[test]
    fn rejects_a_save_restore_as_inline_argument_adjustment() {
        let rom = rom_at_8000(&[
            0xC2, 0x20, // REP #$20
            0x48, // PHA
            0x20, 0x00, 0x81, // JSR $8100
            0x68, // PLA
            0x18, // CLC
            0x69, 0x01, 0x00, // ADC #$0001
            0x48, // PHA
            0x20, 0x00, 0x81, // JSR $8100
            0x68, // PLA
            0x60, // RTS
        ]);
        assert_eq!(
            detect_inline_arg_bytes(&rom, RomMapping::LoRom, 0, 0x8000, 1, 1),
            None
        );
    }

    #[test]
    fn rejects_local_stack_slot_adjustment() {
        let rom = rom_at_8000(&[
            0xC2, 0x30, // REP #$30
            0xDA, // PHX
            0xA3, 0x01, // LDA $01,S
            0x18, // CLC
            0x69, 0x01, 0x00, // ADC #$0001
            0x83, 0x01, // STA $01,S
            0xFA, // PLX
            0x60, // RTS
        ]);
        assert_eq!(
            detect_inline_arg_bytes(&rom, RomMapping::LoRom, 0, 0x8000, 1, 1),
            None
        );
    }

    #[test]
    fn detects_return_slot_below_saved_register() {
        let rom = rom_at_8000(&[
            0xC2, 0x30, // REP #$30
            0xDA, // PHX
            0xA3, 0x03, // LDA $03,S
            0x18, // CLC
            0x69, 0x03, 0x00, // ADC #$0003
            0x83, 0x03, // STA $03,S
            0xFA, // PLX
            0x60, // RTS
        ]);
        assert_eq!(
            detect_inline_arg_bytes(&rom, RomMapping::LoRom, 0, 0x8000, 1, 1),
            Some(3)
        );
    }

    #[test]
    fn rejects_return_slot_overwritten_by_push() {
        let rom = rom_at_8000(&[
            0xC2, 0x30, // REP #$30
            0xFA, // PLX
            0x48, // PHA
            0xA3, 0x01, // LDA $01,S
            0x18, // CLC
            0x69, 0x01, 0x00, // ADC #$0001
            0x83, 0x01, // STA $01,S
            0x68, // PLA
            0xDA, // PHX
            0x60, // RTS
        ]);
        assert_eq!(
            detect_inline_arg_bytes(&rom, RomMapping::LoRom, 0, 0x8000, 1, 1),
            None
        );
    }

    #[test]
    fn rejects_return_slot_overwritten_by_stack_store() {
        let rom = rom_at_8000(&[
            0xC2, 0x30, // REP #$30
            0xA9, 0x34, 0x12, // LDA #$1234
            0x83, 0x01, // STA $01,S
            0x68, // PLA
            0x18, // CLC
            0x69, 0x01, 0x00, // ADC #$0001
            0x48, // PHA
            0x60, // RTS
        ]);
        assert_eq!(
            detect_inline_arg_bytes(&rom, RomMapping::LoRom, 0, 0x8000, 1, 1),
            None
        );
    }

    #[test]
    fn rejects_partially_overwritten_return_slot() {
        let rom = rom_at_8000(&[
            0xC2, 0x30, // REP #$30
            0xE2, 0x20, // SEP #$20
            0xA9, 0x12, // LDA #$12
            0x83, 0x01, // STA $01,S
            0xC2, 0x20, // REP #$20
            0x68, // PLA
            0x18, // CLC
            0x69, 0x01, 0x00, // ADC #$0001
            0x48, // PHA
            0x60, // RTS
        ]);
        assert_eq!(
            detect_inline_arg_bytes(&rom, RomMapping::LoRom, 0, 0x8000, 1, 1),
            None
        );
    }

    #[test]
    fn rejects_adjustment_with_other_return_byte_overwritten() {
        let rom = rom_at_8000(&[
            0xC2, 0x30, // REP #$30
            0xE2, 0x20, // SEP #$20
            0xA9, 0x12, // LDA #$12
            0x83, 0x02, // STA $02,S
            0x68, // PLA
            0x18, // CLC
            0x69, 0x01, // ADC #$01
            0x48, // PHA
            0x60, // RTS
        ]);
        assert_eq!(
            detect_inline_arg_bytes(&rom, RomMapping::LoRom, 0, 0x8000, 1, 1),
            None
        );
    }

    #[test]
    fn detects_return_adjustment_after_unmodified_restore() {
        let rom = rom_at_8000(&[
            0xC2, 0x30, // REP #$30
            0x68, // PLA
            0x48, // PHA
            0x68, // PLA
            0x18, // CLC
            0x69, 0x01, 0x00, // ADC #$0001
            0x48, // PHA
            0x60, // RTS
        ]);
        assert_eq!(
            detect_inline_arg_bytes(&rom, RomMapping::LoRom, 0, 0x8000, 1, 1),
            Some(1)
        );
    }

    #[test]
    fn detects_return_adjustment_after_balanced_php_plp() {
        let rom = rom_at_8000(&[
            0x08, // PHP
            0x78, // SEI
            0x28, // PLP
            0xC2, 0x30, // REP #$30
            0xFA, // PLX
            0xE8, // INX
            0xDA, // PHX
            0x60, // RTS
        ]);
        assert_eq!(
            detect_inline_arg_bytes(&rom, RomMapping::LoRom, 0, 0x8000, 1, 1),
            Some(1)
        );
    }

    #[test]
    fn rejects_unknown_plp_state() {
        let rom = rom_at_8000(&[
            0x28, // PLP
            0xC2, 0x30, // REP #$30
            0xFA, // PLX
            0xE8, // INX
            0xDA, // PHX
            0x60, // RTS
        ]);
        assert_eq!(
            detect_inline_arg_bytes(&rom, RomMapping::LoRom, 0, 0x8000, 1, 1),
            None
        );
    }

    #[test]
    fn rejects_plp_after_status_slot_overwrite() {
        let rom = rom_at_8000(&[
            0xC2, 0x30, // REP #$30
            0x08, // PHP
            0xAB, // PLB
            0x48, // PHA
            0xAB, // PLB
            0x28, // PLP
            0xFA, // PLX
            0xE8, // INX
            0xDA, // PHX
            0x60, // RTS
        ]);
        assert_eq!(
            detect_inline_arg_bytes(&rom, RomMapping::LoRom, 0, 0x8000, 1, 1),
            None
        );
    }

    #[test]
    fn rejects_adc_in_decimal_mode_after_sed() {
        let rom = rom_at_8000(&[
            0xC2, 0x30, // REP #$30
            0x68, // PLA
            0xF8, // SED
            0x18, // CLC
            0x69, 0x09, 0x00, // ADC #$0009 - BCD, not a byte count
            0x48, // PHA
            0x60, // RTS
        ]);
        assert_eq!(
            detect_inline_arg_bytes(&rom, RomMapping::LoRom, 0, 0x8000, 1, 1),
            None
        );
    }

    #[test]
    fn rejects_adc_in_decimal_mode_after_sep_08() {
        let rom = rom_at_8000(&[
            0xC2, 0x30, // REP #$30
            0x68, // PLA
            0xE2, 0x08, // SEP #$08 - sets D
            0x18, // CLC
            0x69, 0x09, 0x00, // ADC #$0009
            0x48, // PHA
            0x60, // RTS
        ]);
        assert_eq!(
            detect_inline_arg_bytes(&rom, RomMapping::LoRom, 0, 0x8000, 1, 1),
            None
        );
    }

    #[test]
    fn php_plp_restores_the_decimal_flag() {
        let rom = rom_at_8000(&[
            0xC2, 0x30, // REP #$30
            0x08, // PHP - records binary mode
            0xF8, // SED
            0x28, // PLP - back to binary
            0x68, // PLA
            0x18, // CLC
            0x69, 0x03, 0x00, // ADC #$0003
            0x48, // PHA
            0x60, // RTS
        ]);
        assert_eq!(
            detect_inline_arg_bytes(&rom, RomMapping::LoRom, 0, 0x8000, 1, 1),
            Some(3)
        );
    }

    #[test]
    fn accepts_adc_after_decimal_mode_is_cleared_again() {
        let rom = rom_at_8000(&[
            0xC2, 0x30, // REP #$30
            0x68, // PLA
            0xF8, // SED
            0xD8, // CLD - back to binary before the add
            0x18, // CLC
            0x69, 0x09, 0x00, // ADC #$0009
            0x48, // PHA
            0x60, // RTS
        ]);
        assert_eq!(
            detect_inline_arg_bytes(&rom, RomMapping::LoRom, 0, 0x8000, 1, 1),
            Some(9)
        );
    }

    #[test]
    fn rejects_xce_during_inline_argument_scan() {
        let rom = rom_at_8000(&[
            0xFB, // XCE
            0xC2, 0x30, // REP #$30
            0xFA, // PLX
            0xE8, // INX
            0xDA, // PHX
            0x60, // RTS
        ]);
        assert_eq!(
            detect_inline_arg_bytes(&rom, RomMapping::LoRom, 0, 0x8000, 1, 1),
            None
        );
    }

    #[test]
    fn rejects_y_carrier_after_y_mutation() {
        let rom = rom_at_8000(&[
            0xC2, 0x30, // REP #$30
            0xA3, 0x03, // LDA $03,S
            0xA8, // TAY
            0xC8, // INY
            0x98, // TYA
            0x18, // CLC
            0x69, 0x08, 0x00, // ADC #$0008
            0x83, 0x03, // STA $03,S
            0x6B, // RTL
        ]);
        assert_eq!(
            detect_inline_arg_bytes(&rom, RomMapping::LoRom, 0, 0x8000, 1, 1),
            None
        );
    }

    #[test]
    fn rejects_x_carrier_after_block_move() {
        for opcode in [0x44, 0x54] {
            let rom = rom_at_8000(&[
                0xC2, 0x10, // REP #$10
                0xFA, // PLX
                opcode, 0x00, 0x00, // MVP / MVN
                0xE8, // INX
                0xDA, // PHX
                0x60, // RTS
            ]);
            assert_eq!(
                detect_inline_arg_bytes(&rom, RomMapping::LoRom, 0, 0x8000, 1, 1),
                None
            );
        }
    }

    #[test]
    fn rejects_y_carrier_after_block_move() {
        for opcode in [0x44, 0x54] {
            let rom = rom_at_8000(&[
                0xC2, 0x30, // REP #$30
                0xA3, 0x01, // LDA $01,S
                0xA8, // TAY
                opcode, 0x00, 0x00, // MVP / MVN
                0x98, // TYA
                0x18, // CLC
                0x69, 0x01, 0x00, // ADC #$0001
                0x83, 0x01, // STA $01,S
                0x60, // RTS
            ]);
            assert_eq!(
                detect_inline_arg_bytes(&rom, RomMapping::LoRom, 0, 0x8000, 1, 1),
                None
            );
        }
    }

    #[test]
    fn detects_sec_adc_return_adjustment() {
        let rom = rom_at_8000(&[
            0xC2, 0x30, // REP #$30
            0x68, // PLA
            0x38, // SEC
            0x69, 0x01, 0x00, // ADC #$0001
            0x48, // PHA
            0x60, // RTS
        ]);
        assert_eq!(
            detect_inline_arg_bytes(&rom, RomMapping::LoRom, 0, 0x8000, 1, 1),
            Some(2)
        );
    }

    #[test]
    fn rejects_adc_with_unknown_carry() {
        let rom = rom_at_8000(&[
            0xC2, 0x30, // REP #$30
            0x68, // PLA
            0x69, 0x01, 0x00, // ADC #$0001
            0x48, // PHA
            0x60, // RTS
        ]);
        assert_eq!(
            detect_inline_arg_bytes(&rom, RomMapping::LoRom, 0, 0x8000, 1, 1),
            None
        );
    }

    #[test]
    fn detects_adjustment_after_known_zero_delta_restore() {
        let rom = rom_at_8000(&[
            0xC2, 0x30, // REP #$30
            0x68, // PLA
            0x18, // CLC
            0x69, 0x00, 0x00, // ADC #$0000
            0x48, // PHA
            0x68, // PLA
            0x18, // CLC
            0x69, 0x01, 0x00, // ADC #$0001
            0x48, // PHA
            0x60, // RTS
        ]);
        assert_eq!(
            detect_inline_arg_bytes(&rom, RomMapping::LoRom, 0, 0x8000, 1, 1),
            Some(1)
        );
    }

    #[test]
    fn eight_bit_adc_wrap_is_not_an_adjustment() {
        let rom = rom_at_8000(&[
            0xE2, 0x20, // SEP #$20
            0x68, // PLA
            0x38, // SEC
            0x69, 0xFF, // ADC #$FF
            0x48, // PHA
            0x60, // RTS
        ]);
        assert_eq!(
            detect_inline_arg_bytes(&rom, RomMapping::LoRom, 0, 0x8000, 1, 1),
            None
        );
    }

    #[test]
    fn rejects_adjustment_larger_than_result_type() {
        let rom = rom_at_8000(&[
            0xC2, 0x30, // REP #$30
            0x68, // PLA
            0x18, // CLC
            0x69, 0x00, 0x01, // ADC #$0100
            0x48, // PHA
            0x60, // RTS
        ]);
        assert_eq!(
            detect_inline_arg_bytes(&rom, RomMapping::LoRom, 0, 0x8000, 1, 1),
            None
        );
    }

    #[test]
    fn a_carrier_survives_local_push() {
        let rom = rom_at_8000(&[
            0xC2, 0x30, // REP #$30
            0xA3, 0x01, // LDA $01,S
            0x18, // CLC
            0x69, 0x03, 0x00, // ADC #$0003
            0x48, // PHA
            0xFA, // PLX
            0x83, 0x01, // STA $01,S
            0x60, // RTS
        ]);
        assert_eq!(
            detect_inline_arg_bytes(&rom, RomMapping::LoRom, 0, 0x8000, 1, 1),
            Some(3)
        );
    }

    #[test]
    fn x_carrier_survives_local_push() {
        let rom = rom_at_8000(&[
            0xC2, 0x30, // REP #$30
            0xFA, // PLX
            0xE8, // INX
            0x48, // PHA
            0xDA, // PHX
            0x7A, // PLY
            0x68, // PLA
            0xDA, // PHX
            0x60, // RTS
        ]);
        assert_eq!(
            detect_inline_arg_bytes(&rom, RomMapping::LoRom, 0, 0x8000, 1, 1),
            Some(1)
        );
    }

    #[test]
    fn y_carrier_survives_local_push() {
        let rom = rom_at_8000(&[
            0xC2, 0x30, // REP #$30
            0x68, // PLA
            0xA8, // TAY
            0x48, // PHA
            0x5A, // PHY
            0xFA, // PLX
            0x2B, // PLD
            0x98, // TYA
            0x18, // CLC
            0x69, 0x03, 0x00, // ADC #$0003
            0x48, // PHA
            0x60, // RTS
        ]);
        assert_eq!(
            detect_inline_arg_bytes(&rom, RomMapping::LoRom, 0, 0x8000, 1, 1),
            Some(3)
        );
    }

    fn k(pc: u32) -> DecodeKey {
        DecodeKey::new(addr24(0, pc), 1, 1)
    }

    #[test]
    fn linear_then_rts() {
        // LDA #$01 (m=1, 2 bytes) ; RTS
        let rom = rom_at_8000(&[0xA9, 0x01, 0x60]);
        let g = decode_function(&rom, 0, 0x8000, 1, 1, None, &DecodeEnv::default());
        assert_eq!(g.len(), 2);
        let lda = g.get(&k(0x8000)).unwrap();
        assert_eq!(lda.insn.mnem, "LDA");
        assert_eq!(lda.successors, vec![k(0x8002)]);
        let rts = g.get(&k(0x8002)).unwrap();
        assert_eq!(rts.insn.mnem, "RTS");
        assert!(rts.successors.is_empty());
    }

    #[test]
    fn brk_rti_site_falls_through() {
        // 8000 BRK #$00 / LDA #$01 / RTS
        let rom = rom_at_8000(&[0x00, 0x00, 0xA9, 0x01, 0x60]);
        let plain = decode_function(&rom, 0, 0x8000, 1, 1, None, &DecodeEnv::default());
        assert!(plain.get(&k(0x8002)).is_none());
        let sites = std::collections::BTreeSet::from([0x008000u32]);
        let env = DecodeEnv {
            brk_rti_sites: Some(&sites),
            ..DecodeEnv::default()
        };
        let graph = decode_function(&rom, 0, 0x8000, 1, 1, None, &env);
        assert!(graph.get(&k(0x8002)).is_some());
        assert!(graph.get(&k(0x8004)).is_some());
    }

    #[test]
    fn ptrcall_uses_pea_return_without_inlining_explicit_target() {
        // PEA $8008; JMP ($0010). The dispatched RTS resumes at $8009,
        // while $8010 is an independently discovered handler target.
        let mut bytes = vec![0u8; 0x12];
        bytes[0..6].copy_from_slice(&[0xF4, 0x08, 0x80, 0x6C, 0x10, 0x00]);
        bytes[9] = 0x60;
        bytes[0x10] = 0x60;
        let rom = rom_at_8000(&bytes);
        let dispatch = HashMap::from([(
            0x008003,
            IndirectDispatchSite {
                count: 1,
                idx_reg: 'X',
                table_bases: vec![],
                ptr_call: true,
                return_pc: None,
                frame_size: None,
                pointer_match: true,
                popped_call_frame: false,
                rts_stack: false,
                targets: vec![0x8010],
            },
        )]);
        let env = DecodeEnv {
            indirect_dispatch: Some(&dispatch),
            ..DecodeEnv::default()
        };
        let graph = decode_function(&rom, 0, 0x8000, 1, 1, None, &env);
        let jump = graph.get(&k(0x8003)).unwrap();
        assert_eq!(jump.insn.dispatch_entries, Some(vec![0x008010]));
        assert!(jump.insn.dispatch_call);
        assert!(jump.insn.dispatch_pointer_match);
        assert_eq!(jump.successors, vec![k(0x8009)]);
        assert!(graph.get(&k(0x8010)).is_none());
    }

    #[test]
    fn callee_stack_args_balance_a_pushed_argument() {
        // PHP ; PEA $8020 ; JSL $009000 ; PLP ; RTS -- the callee consumes
        // the PEA'd word (FFMQ's $00:97BE inline-table dispatcher). Without
        // `stack_args` the RTS looks two bytes deep: a pushed-address return.
        let rom = rom_at_8000(&[
            0x08, // PHP
            0xF4, 0x20, 0x80, // PEA $8020
            0x22, 0x00, 0x90, 0x00, // JSL $009000
            0x28, // PLP
            0x60, // RTS
        ]);
        let plain = decode_function(&rom, 0, 0x8000, 1, 1, None, &DecodeEnv::default());
        assert_eq!(
            function_return_stack_delta_states(&plain).get(&0x008009),
            Some(&vec![Some(2)])
        );
        let args = HashMap::from([(0x009000u32, 2u8)]);
        let env = DecodeEnv {
            callee_stack_args: Some(&args),
            ..DecodeEnv::default()
        };
        let graph = decode_function(&rom, 0, 0x8000, 1, 1, None, &env);
        let jsl = graph
            .insns()
            .iter()
            .find(|d| d.insn.addr & 0xFFFF == 0x8004)
            .unwrap();
        assert_eq!(jsl.insn.callee_stack_args, 2);
        assert_eq!(
            function_return_stack_delta_states(&graph).get(&0x008009),
            Some(&vec![Some(0)])
        );
    }

    #[test]
    fn tsc_adc_tcs_discards_a_known_frame() {
        // REP #$30 ; PHD ; PEA ; PEA ; <discard 4> ; PLD ; RTS -- FFMQ drops a
        // pushed argument block with TSC/CLC/ADC #n/TCS before returning.
        let frame = |discard: [u8; 2]| {
            let mut bytes = vec![
                0xC2, 0x30, // REP #$30
                0x0B, // PHD
                0xF4, 0x34, 0x12, // PEA $1234
                0xF4, 0x78, 0x56, // PEA $5678
            ];
            bytes.extend_from_slice(&discard); // TSC ; CLC (either order)
            bytes.extend_from_slice(&[
                0x69, 0x04, 0x00, // ADC #$0004
                0x1B, // TCS
                0x2B, // PLD
                0x60, // RTS at $8010
            ]);
            rom_at_8000(&bytes)
        };
        for (discard, expected) in [
            ([0x3B, 0x18], Some(0)), // TSC ; CLC
            ([0x18, 0x3B], Some(0)), // CLC ; TSC
            ([0x3B, 0xEA], None),    // TSC ; NOP -- carry unknown
        ] {
            let rom = frame(discard);
            let graph = decode_function(&rom, 0, 0x8000, 1, 1, None, &DecodeEnv::default());
            assert_eq!(
                function_return_stack_delta_states(&graph).get(&0x008010),
                Some(&vec![expected]),
                "discard bytes {discard:02X?}"
            );
        }
    }

    #[test]
    fn hle_pc_is_a_boundary_for_fall_through_and_in_range_jumps() {
        // $8000: NOP ; NOP falls into $8002 (hle). $8010: BRA $8002 from a
        // function whose explicit end: range covers the hle PC.
        let mut bytes = vec![0xEAu8; 0x14];
        bytes[2] = 0xA9; // $8002: LDA #$01 ; RTS (replaced bytes)
        bytes[3] = 0x01;
        bytes[4] = 0x60;
        bytes[0x10] = 0x80; // $8010: BRA $8002
        bytes[0x11] = 0xF0;
        let rom = rom_at_8000(&bytes);
        let hle = std::collections::BTreeSet::from([0x8002u32]);
        let env = DecodeEnv {
            hle_entry_pcs: Some(&hle),
            ..DecodeEnv::default()
        };
        let fall = decode_function(&rom, 0, 0x8000, 1, 1, None, &env);
        assert!(fall.get(&k(0x8002)).is_none());
        assert_eq!(fall.boundary_exits, vec![(0x008001, k(0x8002))]);
        let ranged = decode_function(&rom, 0, 0x8010, 1, 1, Some(0x8014), &env);
        assert!(ranged.get(&k(0x8002)).is_none());
        assert_eq!(ranged.boundary_exits, vec![(0x008010, k(0x8002))]);
        // The replaced routine's own decode (analysis of its ROM body) is
        // not cut at its own entry.
        let own = decode_function(&rom, 0, 0x8002, 1, 1, None, &env);
        assert!(own.get(&k(0x8002)).is_some());
        assert!(own.boundary_exits.is_empty());
        // Without the HLE declaration the bytes are imported, as before.
        let plain = decode_function(&rom, 0, 0x8000, 1, 1, None, &DecodeEnv::default());
        assert!(plain.get(&k(0x8002)).is_some());
    }

    #[test]
    fn ptrcall_explicit_return_overrides_non_adjacent_pea_detection() {
        let mut bytes = vec![0u8; 0x12];
        bytes[0..4].copy_from_slice(&[0xEA, 0x6C, 0x10, 0x00]);
        bytes[8] = 0x60;
        bytes[0x10] = 0x60;
        let rom = rom_at_8000(&bytes);
        let dispatch = HashMap::from([(
            0x008001,
            IndirectDispatchSite {
                count: 1,
                idx_reg: 'X',
                table_bases: vec![],
                ptr_call: true,
                return_pc: Some(0x8008),
                frame_size: Some(2),
                pointer_match: true,
                popped_call_frame: false,
                rts_stack: false,
                targets: vec![0x8010],
            },
        )]);
        let env = DecodeEnv {
            indirect_dispatch: Some(&dispatch),
            ..DecodeEnv::default()
        };
        let graph = decode_function(&rom, 0, 0x8000, 1, 1, None, &env);
        assert_eq!(graph.get(&k(0x8001)).unwrap().successors, vec![k(0x8008)]);
    }

    #[test]
    fn indirect_jsr_decode_cache_depends_on_each_handler_exit() {
        let mut bytes = vec![0u8; 0x12];
        bytes[0..3].copy_from_slice(&[0xFC, 0x10, 0x80]);
        bytes[3] = 0x60;
        bytes[0x10] = 0x60;
        let rom = rom_at_8000(&bytes);
        let dispatch = HashMap::from([(
            0x008000,
            IndirectDispatchSite {
                count: 1,
                idx_reg: 'X',
                table_bases: vec![],
                ptr_call: true,
                return_pc: None,
                frame_size: None,
                pointer_match: true,
                popped_call_frame: false,
                rts_stack: false,
                targets: vec![0x8010],
            },
        )]);
        let env = DecodeEnv {
            indirect_dispatch: Some(&dispatch),
            stop_on_unknown_callee_exit: true,
            ..DecodeEnv::default()
        };
        let graph = decode_function(&rom, 0, 0x8000, 1, 1, None, &env);
        let (exact, sets, _) = compute_deps(&graph, &env);
        assert!(exact.iter().any(|(key, _)| *key == (0x008010, 1, 1)));
        assert!(sets.iter().any(|(key, _)| *key == (0x008010, 1, 1)));
    }

    #[test]
    fn explicit_null_dispatch_target_stays_zero() {
        let rom = rom_at_8000(&[0xFC, 0x10, 0x80]);
        let insn = decode_insn(&rom, 0, 0x8000, 0, 1, 1).unwrap();
        assert_eq!(
            resolve_indirect_dispatch_targets(&rom, RomMapping::LoRom, 0, &insn, 1, &[], &[0], &[],),
            Some(vec![0])
        );
    }

    #[test]
    fn hirom_explicit_dispatch_uses_near_pb_and_preserves_long_banks() {
        for bank in [0, 0x40, 0x80, 0xc0] {
            for opcode in [0x6c, 0x7c, 0xfc, 0xdc] {
                let rom = rom_at_8000(&[opcode, 0x10, 0x80]);
                let insn = decode_insn(&rom, 0, 0x8000, bank, 1, 1).unwrap();
                let expected = if opcode == 0xdc {
                    vec![0, 0xc09010, 0xc19020]
                } else {
                    vec![0, (bank << 16) | 0x9010, (bank << 16) | 0x9020]
                };
                assert_eq!(
                    resolve_indirect_dispatch_targets(
                        &rom,
                        RomMapping::HiRom,
                        bank,
                        &insn,
                        3,
                        &[],
                        &[0, 0xc09010, 0xc19020],
                        &[],
                    ),
                    Some(expected),
                    "bank={bank:02x}, opcode={opcode:02x}"
                );
            }
        }
    }

    #[test]
    fn computed_pei_rts_is_not_a_callable_exit_mode() {
        let rom = rom_at_8000(&[
            0x8B, // PHB
            0x5A, // PHY (two bytes with X=0)
            0xE2, 0x20, // SEP #$20
            0xD4, 0x10, // PEI ($10)
            0x60, // computed RTS
        ]);
        let graph = decode_function(&rom, 0, 0x8000, 0, 0, None, &DecodeEnv::default());
        assert_eq!(analyze_function_exit_mx(&graph, None), (None, None));
        let (local, dependencies) = function_exit_mx_equation(&graph);
        assert_eq!(local, HashSet::from([(1, 0)]));
        assert!(dependencies.contains(&(0xFFFFFFFF, 0, 0)));
    }

    #[test]
    fn tsc_scratch_restore_proves_balanced_exit() {
        let rom = rom_at_8000(&[
            0x3B, // TSC
            0x85, 0x10, // STA $10
            0xA9, 0x34, 0x12, // LDA #$1234
            0x1B, // TCS (temporary)
            0xA5, 0x10, // LDA $10
            0x1B, // TCS (restore)
            0x60, // RTS
        ]);
        let graph = decode_function(&rom, 0, 0x8000, 0, 0, None, &DecodeEnv::default());
        assert_eq!(analyze_function_exit_mx(&graph, None), (Some(0), Some(0)));
    }

    #[test]
    fn clobbered_tsc_scratch_keeps_exit_unproven() {
        let rom = rom_at_8000(&[
            0x3B, // TSC
            0x85, 0x10, // STA $10
            0x64, 0x10, // STZ $10
            0xA5, 0x10, // LDA $10
            0x1B, // TCS
            0x60, // RTS
        ]);
        let graph = decode_function(&rom, 0, 0x8000, 0, 0, None, &DecodeEnv::default());
        assert_eq!(analyze_function_exit_mx(&graph, None), (None, None));
    }

    #[test]
    fn partial_frame_return_is_not_a_callable_exit() {
        let rom = rom_at_8000(&[
            0xD0, 0x01, // BNE $8003
            0x60, // balanced RTS
            0x8B, // PHB
            0x60, // consumes local byte and caller frame byte
        ]);
        let graph = decode_function(&rom, 0, 0x8000, 0, 0, None, &DecodeEnv::default());
        assert_eq!(analyze_function_exit_mx(&graph, None), (Some(0), Some(0)));
        let (local, dependencies) = function_exit_mx_equation(&graph);
        assert_eq!(local, HashSet::from([(0, 0)]));
        assert!(!dependencies.contains(&(0xFFFFFFFF, 0, 0)));
    }

    #[test]
    fn runtime_pointer_jsr_preserves_fallthrough() {
        // JSR ($0FA8,X) reads a runtime pointer from low RAM and returns to
        // the following RTS. It must not be treated as a phantom ROM table.
        let rom = rom_at_8000(&[0xFC, 0xA8, 0x0F, 0x60]);
        let graph = decode_function(&rom, 0, 0x8000, 1, 1, None, &DecodeEnv::default());
        let call = graph.get(&k(0x8000)).unwrap();
        assert!(call.insn.dispatch_runtime);
        assert_eq!(call.successors, vec![k(0x8003)]);
        assert!(graph.suppressed_indirect_calls.is_empty());
    }

    #[test]
    fn empty_callee_exit_set_makes_direct_call_terminal() {
        let rom = rom_at_8000(&[0x20, 0x00, 0x90, 0x00]);
        let exit_sets = HashMap::from([((0x009000, 1, 1), Vec::new())]);
        let env = DecodeEnv {
            callee_exit_mx_modes: Some(&exit_sets),
            stop_on_unknown_callee_exit: true,
            ..DecodeEnv::default()
        };
        let graph = decode_function(&rom, 0, 0x8000, 1, 1, None, &env);
        assert_eq!(graph.len(), 1);
        assert!(graph.unknown_callee_exit_sites.is_empty());
        assert!(graph.get(&k(0x8000)).unwrap().successors.is_empty());
    }

    #[test]
    fn declared_terminal_jsr_does_not_decode_fallthrough() {
        let rom = rom_at_8000(&[0x20, 0x00, 0x90, 0x00]);
        let sites = std::collections::BTreeSet::from([0x008000]);
        let env = DecodeEnv {
            terminal_jsr_sites: Some(&sites),
            stop_on_unknown_callee_exit: true,
            ..DecodeEnv::default()
        };
        let graph = decode_function(&rom, 0, 0x8000, 1, 1, None, &env);
        assert_eq!(graph.len(), 1);
        assert!(graph.unknown_callee_exit_sites.is_empty());
        let call = graph.get(&k(0x8000)).unwrap();
        assert!(call.insn.terminal_jsr);
        assert!(call.successors.is_empty());
    }

    #[test]
    fn recovers_local_stride_runway() {
        let mut rom = rom_at_8000(&[]);
        let pattern = [
            0x4A, 0x85, 0x12, 0x4A, 0x65, 0x12, 0x18, 0x69, 0x00, 0x90, 0x85, 0x12, 0xA9, 0x00,
            0x00, 0xE2, 0x30, 0x6C, 0x12, 0x00,
        ];
        rom[..pattern.len()].copy_from_slice(&pattern);
        for index in 0..4usize {
            let offset = 0x1000 + index * 3;
            let store = 0x2000 + index as u16 * 4;
            rom[offset..offset + 3].copy_from_slice(&[0x8D, store as u8, (store >> 8) as u8]);
        }
        let jump = decode_insn(&rom, 17, 0x8011, 0, 1, 1).unwrap();
        assert_eq!(
            autorecover_local_stride_runway(
                &rom,
                RomMapping::LoRom,
                0,
                0x8000,
                0x8011,
                &jump,
                None,
                None,
                &[],
                &[],
            ),
            Some(vec![0x009000, 0x009003, 0x009006, 0x009009])
        );
    }

    #[test]
    fn cond_branch_two_successors() {
        // BEQ ->$8005 (fall $8002) ; RTS@$8002 ; pad ; RTS@$8005
        let mut bytes = vec![0u8; 6];
        bytes[0] = 0xF0; // BEQ
        bytes[1] = 0x03; // target = $8002 + 3 = $8005
        bytes[2] = 0x60; // RTS @ $8002
        bytes[5] = 0x60; // RTS @ $8005
        let rom = rom_at_8000(&bytes);
        let g = decode_function(&rom, 0, 0x8000, 1, 1, None, &DecodeEnv::default());
        let beq = g.get(&k(0x8000)).unwrap();
        assert_eq!(beq.insn.mnem, "BEQ");
        // [fall, jump] order preserved.
        assert_eq!(beq.successors, vec![k(0x8002), k(0x8005)]);
        assert!(g.get(&k(0x8002)).unwrap().successors.is_empty());
        assert!(g.get(&k(0x8005)).unwrap().successors.is_empty());
        assert_eq!(g.len(), 3);
    }

    #[test]
    fn const_z_fold_prunes_dead_path() {
        // LDA #$00 (Z=1) ; BEQ ->$8006 ; RTS@$8004 (dead) ; RTS@$8006 (live)
        let mut bytes = vec![0u8; 7];
        bytes[0] = 0xA9; // LDA #imm (m=1)
        bytes[1] = 0x00; // imm 0 -> Z=1
        bytes[2] = 0xF0; // BEQ @ $8002
        bytes[3] = 0x02; // target = $8004 + 2 = $8006
        bytes[4] = 0x60; // RTS @ $8004 (fall, dead once folded)
        bytes[6] = 0x60; // RTS @ $8006 (jump, live)
        let rom = rom_at_8000(&bytes);
        let g = decode_function(&rom, 0, 0x8000, 1, 1, None, &DecodeEnv::default());
        let beq = g.get(&k(0x8002)).unwrap();
        // BEQ folded to single live edge ($8006).
        assert_eq!(beq.successors, vec![k(0x8006)]);
        assert!(beq.insn.const_z_fold_unconditional);
        // Dead fall-through ($8004) pruned by reachability.
        assert!(g.get(&k(0x8004)).is_none());
        assert!(g.get(&k(0x8006)).is_some());
        assert_eq!(g.const_z_folds.len(), 1);
    }

    #[test]
    fn const_z_fold_does_not_cross_a_mod_hook_or_target() {
        // LDA #$00 ; BEQ +2 ; RTS ; db 0 ; RTS -- a hook at the branch (or a
        // redirect target there) may change Z after the load.
        let mut bytes = vec![0u8; 7];
        bytes[..5].copy_from_slice(&[0xA9, 0x00, 0xF0, 0x02, 0x60]);
        bytes[6] = 0x60;
        let rom = rom_at_8000(&bytes);
        let branch = std::collections::BTreeSet::from([0x008002u32]);
        let load = std::collections::BTreeSet::from([0x008000u32]);
        for env in [
            DecodeEnv {
                mod_hook_sites: Some(&branch),
                ..DecodeEnv::default()
            },
            DecodeEnv {
                mod_hook_sites: Some(&load),
                mod_hook_target_sites: Some(&branch),
                ..DecodeEnv::default()
            },
        ] {
            let g = decode_function(&rom, 0, 0x8000, 1, 1, None, &env);
            assert!(g.const_z_folds.is_empty());
            assert!(g.get(&k(0x8004)).is_some() && g.get(&k(0x8006)).is_some());
            assert!(g.mod_hook_barrier);
        }
        // A hook at the load runs before it: the load still decides Z.
        let env = DecodeEnv {
            mod_hook_sites: Some(&load),
            ..DecodeEnv::default()
        };
        let g = decode_function(&rom, 0, 0x8000, 1, 1, None, &env);
        assert_eq!(g.const_z_folds.len(), 1);
    }

    #[test]
    fn const_z_fold_skips_a_live_operand() {
        // The same LDA #$00 ; BEQ, but the immediate is a cfg live_operand: the
        // host may edit it in the loaded image, so both paths must survive.
        let mut bytes = vec![0u8; 7];
        bytes[0] = 0xA9;
        bytes[1] = 0x00;
        bytes[2] = 0xF0;
        bytes[3] = 0x02;
        bytes[4] = 0x60;
        bytes[6] = 0x60;
        let rom = rom_at_8000(&bytes);
        let live = std::collections::BTreeSet::from([0x008000u32]);
        let env = DecodeEnv {
            live_operand_sites: Some(&live),
            ..DecodeEnv::default()
        };
        let g = decode_function(&rom, 0, 0x8000, 1, 1, None, &env);
        let beq = g.get(&k(0x8002)).unwrap();
        assert_eq!(beq.successors, vec![k(0x8004), k(0x8006)]);
        assert!(!beq.insn.const_z_fold_unconditional);
        assert!(g.get(&k(0x8004)).is_some() && g.get(&k(0x8006)).is_some());
        assert!(g.const_z_folds.is_empty());
    }

    #[test]
    fn jml_is_always_a_separate_tail_demand() {
        // Even a same-bank JML crosses the current routine boundary.
        let mut bytes = vec![0u8; 6];
        bytes[0] = 0x5C; // JMP long (JML)
        bytes[1] = 0x05;
        bytes[2] = 0x80;
        bytes[3] = 0x00; // bank 00
        bytes[5] = 0x60; // RTS @ $8005
        let rom = rom_at_8000(&bytes);
        let g = decode_function(&rom, 0, 0x8000, 1, 1, None, &DecodeEnv::default());
        let jml = g.get(&k(0x8000)).unwrap();
        assert!(jml.successors.is_empty());
        assert_eq!(g.len(), 1);

        // Cross-bank JML -> no static successor.
        let mut b2 = vec![0u8; 4];
        b2[0] = 0x5C;
        b2[1] = 0x00;
        b2[2] = 0x80;
        b2[3] = 0x07; // bank 07 != 00
        let rom2 = rom_at_8000(&b2);
        let g2 = decode_function(&rom2, 0, 0x8000, 1, 1, None, &DecodeEnv::default());
        assert!(g2.get(&k(0x8000)).unwrap().successors.is_empty());
        assert_eq!(g2.len(), 1);
    }

    #[test]
    fn indirect_long_jmp_uses_long_dispatch_width() {
        let rom = rom_at_8000(&[0xDC, 0x34, 0x12]);
        let insn = decode_insn(&rom, 0, 0x8000, 0, 1, 1).unwrap();
        assert_eq!(insn.length, 3);
        assert!(is_long_dispatch(&insn, &[]));
    }

    #[test]
    fn outer_caller_cleanup_does_not_contaminate_ordinary_exit() {
        let rom = rom_at_8000(&[
            0xD0, 0x01, 0x60, // BNE cleanup; ordinary RTS
            0xFA, 0xFA, // discard two JSR frames with 16-bit PLX
            0xC2, 0x20, 0xAB, 0x28, 0x60, // outer PHB/PHP cleanup + RTS
        ]);
        let graph = decode_function(&rom, 0, 0x8000, 1, 0, None, &DecodeEnv::default());
        assert_eq!(
            analyze_function_exit_mx_modes(&graph, None),
            Some(vec![(1, 0)])
        );
    }

    #[test]
    fn pure_outer_caller_return_has_no_ordinary_exit() {
        let rom = rom_at_8000(&[0xFA, 0xFA, 0xAB, 0x28, 0x60]);
        let graph = decode_function(&rom, 0, 0x8000, 1, 0, None, &DecodeEnv::default());
        assert_eq!(analyze_function_exit_mx_modes(&graph, None), Some(vec![]));
    }

    #[test]
    fn shared_return_site_preserves_its_normal_path() {
        let rom = rom_at_8000(&[0xD0, 0x01, 0xFA, 0x60]);
        let graph = decode_function(&rom, 0, 0x8000, 1, 0, None, &DecodeEnv::default());
        assert_eq!(
            analyze_function_exit_mx_modes(&graph, None),
            Some(vec![(1, 0)])
        );
    }

    #[test]
    fn php_plp_brackets_mx() {
        // PHP pushes (m,x); SEP changes them; PLP restores.
        let php = decode_insn(&[0x08], 0, 0x8000, 0, 1, 1).unwrap();
        let sep = decode_insn(&[0xE2, 0x30], 0, 0x8001, 0, 1, 1).unwrap();
        let plp = decode_insn(&[0x28], 0, 0x8003, 0, 1, 1).unwrap();
        let (m, x, s1) = post_state(&php, 0, 1, &[]);
        assert_eq!((m, x), (0, 1));
        assert_eq!(s1, vec![(0, 1)]);
        let (m, x, s2) = post_state(&sep, m, x, &s1);
        assert_eq!((m, x), (1, 1));
        assert_eq!(s2, vec![(0, 1)]); // SEP doesn't touch p_stack
        let (m, x, s3) = post_state(&plp, m, x, &s2);
        assert_eq!((m, x), (0, 1)); // restored
        assert!(s3.is_empty());
    }

    /// 32 KiB LoROM bank-0 image; `blobs` maps local PC ($8000+) to bytes.
    fn lorom_bank0(blobs: &[(u32, &[u8])]) -> Vec<u8> {
        let mut rom = vec![0u8; 0x8000];
        for &(pc, bytes) in blobs {
            let off = (pc - 0x8000) as usize;
            rom[off..off + bytes.len()].copy_from_slice(bytes);
        }
        rom
    }

    /// `JSL $00E000` followed by an inline table of `targets` at $8004.
    fn inline_table_rom(stride: usize, targets: &[u32]) -> Vec<u8> {
        let mut site = vec![0x22, 0x00, 0xE0, 0x00];
        for &t in targets {
            site.extend_from_slice(&t.to_le_bytes()[..stride]);
        }
        let data: Vec<u8> = (0u8..16).collect();
        lorom_bank0(&[
            (0x8000, &site),
            (0x9000, &[0x60]),
            (0x9100, &[0x60]),
            (0x9200, &[0x60]),
            (0x9C70, &data),
        ])
    }

    fn inline_dispatch(
        rom: &[u8],
        kind: &str,
        data_regions: &[(u32, u32, u32)],
    ) -> (Vec<u32>, Vec<DispatchTargetSuppressed>) {
        let helpers = HashMap::from([(0x00E000u32, kind.to_string())]);
        let env = DecodeEnv {
            dispatch_helpers: Some(&helpers),
            data_regions: Some(data_regions),
            ..DecodeEnv::default()
        };
        let graph = decode_function(rom, 0, 0x8000, 1, 1, None, &env);
        let jsl = graph.get(&k(0x8000)).unwrap();
        assert_eq!(jsl.insn.mnem, "JSL");
        (
            jsl.insn.dispatch_entries.clone().unwrap_or_default(),
            graph.dispatch_targets_suppressed.clone(),
        )
    }

    /// Mirror of tests/v2/test_decoder_data_region.py
    /// `test_declared_inline_table_keeps_valid_slots_after_unused_data_target`:
    /// an unused slot whose target is data does not end a table whose extent
    /// a `data_region` declares, and a plausible pointer just past that
    /// declared end is not read.
    #[test]
    fn declared_inline_table_keeps_valid_slots_after_unused_data_target() {
        for (kind, stride) in [("short", 2usize), ("long", 3usize)] {
            let targets = [0x9000, 0x9C70, 0x9100, 0x9200];
            let rom = inline_table_rom(stride, &targets);
            let regions = [(0, 0x8004, 0x8004 + 3 * stride as u32), (0, 0x9C60, 0x9C8E)];
            let (entries, suppressed) = inline_dispatch(&rom, kind, &regions);
            assert_eq!(entries, targets[..3].to_vec(), "{kind}");
            assert_eq!(suppressed.len(), 1, "{kind}");
            assert_eq!(suppressed[0].table_index, 1, "{kind}");
            assert_eq!(suppressed[0].target_pc24, 0x9C70, "{kind}");
            assert_eq!(suppressed[0].site_pc24, 0x8000, "{kind}");
            assert_eq!(suppressed[0].reason, "data_region", "{kind}");
        }
    }

    /// Without a declared table extent the first data-region target still
    /// terminates the table (`test_dispatch_table_stops_at_data_region_entry`),
    /// and a region that does not tile whole entries, does not start at the
    /// table, or lies in another bank is not a declaration.
    #[test]
    fn undeclared_inline_table_still_stops_at_data_target() {
        for (kind, stride) in [("short", 2usize), ("long", 3usize)] {
            let targets = [0x9000, 0x9C70, 0x9100, 0x9200];
            let rom = inline_table_rom(stride, &targets);
            let len = 3 * stride as u32;
            for table_region in [
                None,
                Some((0, 0x8004, 0x8004 + len + 1)),
                Some((0, 0x8005, 0x8005 + len)),
                Some((1, 0x8004, 0x8004 + len)),
            ] {
                let mut regions = vec![(0, 0x9C60, 0x9C8E)];
                regions.extend(table_region);
                let (entries, suppressed) = inline_dispatch(&rom, kind, &regions);
                assert_eq!(entries, vec![0x9000], "{kind} {table_region:?}");
                assert_eq!(suppressed.len(), 1, "{kind} {table_region:?}");
                assert_eq!(suppressed[0].table_index, 1);
            }
        }
    }

    /// The smallest whole-entry region starting at the table bounds it.
    #[test]
    fn declared_inline_table_end_takes_smallest_whole_entry_region() {
        let regions = [
            (0, 0x8004, 0x800A),
            (0, 0x8004, 0x8008),
            (0, 0x8004, 0x8009),
        ];
        assert_eq!(
            declared_inline_table_end(Some(&regions), 0, 0x8004, 2),
            Some(0x8008)
        );
        assert_eq!(
            declared_inline_table_end(Some(&regions), 0, 0x8004, 3),
            Some(0x800A)
        );
        assert_eq!(declared_inline_table_end(None, 0, 0x8004, 2), None);
        let rom = inline_table_rom(2, &[0x9000, 0x9100, 0x9200]);
        let (entries, _) = inline_dispatch(&rom, "short", &regions);
        assert_eq!(entries, vec![0x9000, 0x9100]);
    }

    /// Yoshi's Island `JSR ($800C,X)` whose table starts one byte past the
    /// operand (tests/v2/test_decoder_dispatch_table_alignment.py).
    fn yi_shaped_rom() -> Vec<u8> {
        let mut code = vec![
            0xAE, 0x0F, 0x0D, // $8005 LDX $0D0F
            0xFC, 0x0C, 0x80, // $8008 JSR ($800C,X)
            0xAB, // $800B PLB
            0x6B, // $800C RTL (the operand byte)
        ];
        code.extend_from_slice(&[0x93, 0x90, 0xA9, 0x90, 0xD0, 0x90]);
        let mut handler = vec![0xEAu8; 15];
        handler.push(0x60);
        lorom_bank0(&[
            (0x8005, &code),
            (0x9093, &handler),
            (0x90A9, &handler),
            (0x90D0, &handler),
            (0x936B, &handler),
            (0xA990, &handler),
            (0xD090, &handler),
        ])
    }

    fn yi_xtable(rom: &[u8], regions: Option<&[(u32, u32, u32)]>) -> Option<Vec<u32>> {
        let insn = decode_insn(rom, 0x0008, 0x8008, 0, 1, 1).unwrap();
        assert_eq!(insn.operand & 0xFFFF, 0x800C);
        autorecover_indirect_xtable(rom, RomMapping::LoRom, 0, &insn, regions, &[], 0x8005)
    }

    #[test]
    fn xtable_aligns_to_data_region_after_operand_byte() {
        let region = [(0u32, 0x800Du32, 0x8013u32)];
        assert_eq!(
            yi_xtable(&yi_shaped_rom(), Some(&region)),
            Some(vec![0x009093, 0x0090A9, 0x0090D0])
        );
        // Without the overlay the walk is one byte low and every decoy passes.
        let misaligned = yi_xtable(&yi_shaped_rom(), None).unwrap();
        assert!(misaligned.contains(&0x00936B), "{misaligned:X?}");
        assert!(!misaligned.contains(&0x009093), "{misaligned:X?}");
    }

    #[test]
    fn xtable_stops_at_declared_region_end() {
        let mut rom = yi_shaped_rom();
        rom[0x13] = 0xD0; // $8013/$8014 would read as a plausible $90D0
        rom[0x14] = 0x90;
        let region = [(0u32, 0x800Du32, 0x8013u32)];
        assert_eq!(yi_xtable(&rom, Some(&region)).map(|e| e.len()), Some(3));
    }

    #[test]
    fn xtable_at_operand_keeps_its_alignment() {
        let mut handler = vec![0xEAu8; 15];
        handler.push(0x60);
        let rom = lorom_bank0(&[
            (0x8000, &[0xFC, 0x00, 0x90]),
            (0x9000, &[0x00, 0x91, 0x10, 0x91]),
            (0x9100, &handler),
            (0x9110, &handler),
        ]);
        let insn = decode_insn(&rom, 0, 0x8000, 0, 1, 1).unwrap();
        let region = [(0u32, 0x9000u32, 0x9004u32)];
        for regions in [None, Some(&region[..])] {
            assert_eq!(
                autorecover_indirect_xtable(
                    &rom,
                    RomMapping::LoRom,
                    0,
                    &insn,
                    regions,
                    &[],
                    0x8000
                ),
                Some(vec![0x009100, 0x009110])
            );
        }
    }

    /// `JML [$9000]` reads a 24-bit pointer: the data-region gate applies in
    /// the pointer's own bank, as in the Python decoder.
    #[test]
    fn single_target_long_indirect_gates_in_target_bank() {
        let mut rom = lorom_bank0(&[(0x8000, &[0xDC, 0x00, 0x90]), (0x9000, &[0x00, 0xA0, 0x01])]);
        rom.resize(0x10000, 0);
        rom[0x8000 + 0x2000] = 0x60; // $01:A000 RTS
        let site_bank_region = [(0u32, 0xA000u32, 0xA001u32)];
        let env = DecodeEnv {
            data_regions: Some(&site_bank_region),
            ..DecodeEnv::default()
        };
        let graph = decode_function(&rom, 0, 0x8000, 1, 1, None, &env);
        assert_eq!(
            graph.get(&k(0x8000)).unwrap().insn.dispatch_entries,
            Some(vec![0x01A000])
        );
        let target_bank_region = [(1u32, 0xA000u32, 0xA001u32)];
        let env = DecodeEnv {
            data_regions: Some(&target_bank_region),
            ..DecodeEnv::default()
        };
        let graph = decode_function(&rom, 0, 0x8000, 1, 1, None, &env);
        assert!(graph
            .get(&k(0x8000))
            .unwrap()
            .insn
            .dispatch_entries
            .is_none());
    }

    /// The one decoded instruction at 24-bit `pc24`.
    fn insn_at(graph: &FunctionDecodeGraph, pc24: u32) -> &DecodedInsn {
        let found: Vec<_> = graph
            .insns()
            .iter()
            .filter(|d| d.insn.addr & 0xFFFFFF == pc24)
            .collect();
        assert_eq!(found.len(), 1, "{pc24:06X}");
        found[0]
    }

    fn pea_continuation_rom() -> Vec<u8> {
        rom_at_8000(&[
            0xF4, 0x05, 0x80, // PEA $8005 ; continuation $8006
            0x60, // RTS ; local goto
            0x00, 0x00, // never executed
            0xC2, 0x20, // $8006: REP #$20
            0x60, // RTS ; the real return
        ])
    }

    #[test]
    fn pea_rts_is_a_local_goto() {
        let graph = decode_function(
            &pea_continuation_rom(),
            0,
            0x8000,
            1,
            1,
            None,
            &DecodeEnv::default(),
        );
        let goto = insn_at(&graph, 0x008003);
        assert!(goto.insn.dispatch_rts_pop);
        assert_eq!(goto.insn.dispatch_entries, Some(vec![0x008006]));
        assert_eq!(analyze_function_exit_mx(&graph, None), (Some(0), Some(1)));
        let (local_modes, dependencies) = function_exit_mx_equation(&graph);
        assert_eq!(local_modes, HashSet::from([(0, 1)]));
        assert!(!dependencies.contains(&NONLOCAL_RETURN_DEPENDENCY));
    }

    #[test]
    fn unknown_pushed_word_stays_an_unproven_return() {
        let rom = rom_at_8000(&[
            0xC2, 0x20, // REP #$20
            0xAD, 0x00, 0x02, // LDA $0200
            0x48, // PHA
            0x60, // RTS
        ]);
        let graph = decode_function(&rom, 0, 0x8000, 1, 1, None, &DecodeEnv::default());
        assert!(!insn_at(&graph, 0x008006).insn.dispatch_rts_pop);
        assert!(function_exit_mx_equation(&graph)
            .1
            .contains(&NONLOCAL_RETURN_DEPENDENCY));
    }

    #[test]
    fn rtsstack_pha_names_its_pushed_continuations() {
        let mut bytes = vec![0u8; 0x10];
        bytes[..9].copy_from_slice(&[
            0xC2, 0x20, // REP #$20
            0xAD, 0x00, 0x02, // LDA $0200 ; target-1, from RAM
            0x48, // PHA ; cfg rtsstack
            0xE2, 0x20, // SEP #$20
            0x60, // RTS
        ]);
        bytes[0x0C] = 0x60;
        bytes[0x0E] = 0x60;
        let rom = rom_at_8000(&bytes);
        let dispatch = HashMap::from([(
            0x008005,
            IndirectDispatchSite {
                count: 2,
                idx_reg: 'X',
                table_bases: vec![],
                ptr_call: false,
                return_pc: None,
                frame_size: None,
                pointer_match: false,
                popped_call_frame: false,
                rts_stack: true,
                targets: vec![0x00800C, 0x00800E],
            },
        )]);
        let env = DecodeEnv {
            indirect_dispatch: Some(&dispatch),
            ..DecodeEnv::default()
        };
        let graph = decode_function(&rom, 0, 0x8000, 1, 1, None, &env);
        assert_eq!(
            insn_at(&graph, 0x008005).insn.rts_push_targets,
            vec![0x00800C, 0x00800E]
        );
        let goto = insn_at(&graph, 0x008008);
        assert!(goto.insn.dispatch_rts_pop);
        assert_eq!(goto.insn.dispatch_entries, Some(vec![0x00800C, 0x00800E]));
        assert_eq!(analyze_function_exit_mx(&graph, None), (Some(1), Some(1)));
    }

    #[test]
    fn goto_routes_each_stack_only_to_its_own_target() {
        // Path A has an extra word under its continuation. Routing keeps it
        // away from $8019, so both final RTSes are balanced returns.
        let rom = rom_at_8000(&[
            0xC2, 0x30, // REP #$30
            0xAD, 0x00, 0x02, // LDA $0200
            0xF0, 0x08, // BEQ $800F
            0x48, // PHA ; path A: extra word
            0xF4, 0x15, 0x80, // PEA $8015 ; continuation $8016
            0x4C, 0x12, 0x80, // JMP $8012
            0x00, 0xF4, 0x18, 0x80, // $800F: PEA $8018 ; continuation $8019
            0x60, // $8012: RTS ; joined goto
            0x00, 0x00, 0x00, 0x68, // $8016: PLA
            0x60, // $8017: RTS
            0x00, 0x60, // $8019: RTS
        ]);
        let graph = decode_function(&rom, 0, 0x8000, 1, 1, None, &DecodeEnv::default());
        let goto = insn_at(&graph, 0x008012);
        assert!(goto.insn.dispatch_rts_pop);
        assert_eq!(goto.insn.dispatch_entries, Some(vec![0x008016, 0x008019]));
        let (local_modes, dependencies) = function_exit_mx_equation(&graph);
        assert_eq!(local_modes, HashSet::from([(0, 0)]));
        assert!(!dependencies.contains(&NONLOCAL_RETURN_DEPENDENCY));
    }

    #[test]
    fn saved_stack_restore_across_phb_plb() {
        let rom = rom_at_8000(&[
            0xC2, 0x20, // REP #$20
            0x3B, // TSC
            0x8D, 0x05, 0x01, // STA $0105
            0xF4, 0x00, 0x00, // PEA $0000
            0x8B, // PHB
            0xAB, // PLB ; puts back the byte its own PHB pushed
            0xAD, 0x05, 0x01, // LDA $0105
            0x1B, // TCS
            0x60, // RTS
        ]);
        let graph = decode_function(&rom, 0, 0x8000, 1, 1, None, &DecodeEnv::default());
        assert_eq!(analyze_function_exit_mx(&graph, None), (Some(0), Some(1)));
    }

    #[test]
    fn saved_stack_restore_refused_when_plb_changes_db() {
        let rom = rom_at_8000(&[
            0xC2, 0x20, // REP #$20
            0x3B, // TSC
            0x8D, 0x05, 0x01, // STA $0105
            0xF4, 0x00, 0x00, // PEA $0000
            0xAB, // PLB ; DB := a pushed constant byte
            0xAD, 0x05, 0x01, // LDA $0105
            0x1B, // TCS
            0x60, // RTS
        ]);
        let graph = decode_function(&rom, 0, 0x8000, 1, 1, None, &DecodeEnv::default());
        assert_eq!(analyze_function_exit_mx(&graph, None), (None, None));
    }

    #[test]
    fn longjmp_slot_tcs_returns_to_an_outer_frame() {
        let rom = rom_at_8000(&[
            0xC2, 0x20, // REP #$20
            0xAD, 0x05, 0x01, // LDA $0105 ; S saved by an enclosing frame
            0x1B, // TCS
            0x6B, // RTL
        ]);
        let plain = decode_function(&rom, 0, 0x8000, 1, 1, None, &DecodeEnv::default());
        assert!(function_exit_mx_equation(&plain)
            .1
            .contains(&NONLOCAL_RETURN_DEPENDENCY));
        let slots = HashSet::from([0x0105u32]);
        let env = DecodeEnv {
            longjmp_slots: Some(&slots),
            ..DecodeEnv::default()
        };
        let graph = decode_function(&rom, 0, 0x8000, 1, 1, None, &env);
        assert!(insn_at(&graph, 0x008005).insn.longjmp_restore);
        let (local_modes, dependencies) = function_exit_mx_equation(&graph);
        assert!(local_modes.is_empty());
        assert!(!dependencies.contains(&NONLOCAL_RETURN_DEPENDENCY));
    }
}
