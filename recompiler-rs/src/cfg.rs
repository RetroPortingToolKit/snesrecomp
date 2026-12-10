//! Parse a v1-format bank cfg file into a `BankCfg` (port of
//! `recompiler/v2/cfg_loader.py`).
//!
//! v2 ignores the v1 ABI-fiction directives (`sig:`, `ret_y`, `y_after:`, …);
//! every v2 function is `void f(CpuState *cpu)`. Unrecognized directives are
//! silently ignored (forward-compat); a handful of malformed directives are
//! hard errors, matching the Python `raise ValueError`.
//!
//! Ordering of map/set-backed directives uses `BTreeMap`/`BTreeSet` so output
//! is deterministic regardless of input order (the Python relied on dict
//! insertion order / nondeterministic set order).

use std::collections::{BTreeMap, BTreeSet};
use std::path::Path;

use crate::rom::RelocRegion;

/// A `func` emit entry. Mirrors the Python `BankEntry` (defined in emit_bank.py).
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct BankEntry {
    pub name: Option<String>,
    pub start: u32,       // 16-bit local PC
    pub end: Option<u32>, // exclusive end PC (None = run to terminator)
    pub entry_m: u8,      // entry M flag (0 or 1), default 1
    pub entry_x: u8,      // entry X flag (0 or 1), default 1
    pub tail_call_pc16: Option<u32>,
    pub entry_s_offset: i32, // stack adjustment at entry (tail-call imbalance)
    pub force_variants: Option<Vec<(u8, u8)>>, // extra (m,x) pairs to force-generate
    pub exit_mx: Option<(u8, u8)>, // callee-exit (m,x) override
    pub inline_skip: Option<i32>, // JSR-inline-param skip bytes
    pub stack_args: Option<u8>, // caller stack bytes the callee removes on return
    /// cfg `force_host_return:<hex>[,<hex>]` — RTS/RTL SITE addresses (parsed
    /// values, masked 24-bit; emit adds the bank) whose terminal host-returns NORMAL.
    pub force_host_return_sites: BTreeSet<u32>,
}

impl BankEntry {
    /// Construct with the Python defaults (entry_m=entry_x=1, rest empty).
    pub fn new(name: Option<String>, start: u32) -> Self {
        BankEntry {
            name,
            start,
            end: None,
            entry_m: 1,
            entry_x: 1,
            tail_call_pc16: None,
            entry_s_offset: 0,
            force_variants: None,
            exit_mx: None,
            inline_skip: None,
            stack_args: None,
            force_host_return_sites: BTreeSet::new(),
        }
    }
}

/// A `name <addr> <friendly>` line — cross-bank label / friendly name.
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct NameDecl {
    pub addr_24: u32, // bank << 16 | local pc
    pub name: String,
}

/// WRAM as the CPU addresses it: banks $7E/$7F, or $0000-$1FFF of a system
/// bank ($00-$3F, $80-$BF), which mirrors $7E:0000-$1FFF. A game that runs a
/// routine copied to low RAM usually calls it through the mirror (`JSL
/// $00:014F`), so the `ram_routine` must be declared at that address.
pub fn is_wram_pc24(pc24: u32) -> bool {
    let bank = (pc24 >> 16) & 0xFF;
    let addr = pc24 & 0xFFFF;
    bank == 0x7E || bank == 0x7F || ((bank & 0x40) == 0 && addr < 0x2000)
}

/// A `ram_routine <pc24> <MmXn> <hexbytes>` directive: a deterministic
/// runtime-generated routine resident in WRAM ($7E/$7F) whose captured bytes
/// are literally recompiled (LLE) as an AOT body. The bytes are appended to the
/// ROM image and reached via a synthetic reloc region so the standard decoder
/// path decodes them unchanged; runtime dispatch is guarded by a live byte-match
/// (see `g_ram_routine_guards`). Source of truth: tier2_coverage.json
/// ram_routines[] (deterministic, terminated entries only).
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct RamRoutine {
    pub pc24: u32,      // absolute 24-bit WRAM entry (see is_wram_pc24)
    pub entry_m: u8,    // entry M flag to emit + gate on
    pub entry_x: u8,    // entry X flag to emit + gate on
    pub bytes: Vec<u8>, // captured snapshot (length = routine length)
}

/// An `indirect_dispatch` directive (authorises static recovery of an indirect
/// JMP/JML/JSR's target list).
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct IndirectDispatch {
    pub site_pc16: u32,
    pub count: u32,
    pub idx_reg: char,         // 'X' or 'Y'
    pub table_bases: Vec<u32>, // 0..3 entries (see cfg_loader doc)
    /// Pointer-sourced call (`PEA <ret>; JMP (ptr)` / `JSR (ptr)`).
    pub ptr_call: bool,
    /// Explicit local continuation for a ptrcall whose PEA frame was built
    /// outside the dispatcher routine.
    pub return_pc: Option<u32>,
    /// Number of guest-stack bytes consumed by the selected handler.
    pub frame_size: Option<u8>,
    /// Match an explicit runtime pointer value rather than indexing a ROM
    /// table. True for ptrcall/ptrtail/ptrtail_popcall.
    pub pointer_match: bool,
    /// The dispatcher consumed the two-byte JSR frame before tail transfer.
    pub popped_call_frame: bool,
    /// PEI/PHA + RTS internal computed transfer, not a whole-program call.
    pub rts_stack: bool,
    /// Explicit 16- or 24-bit targets for a pointer-sourced call.
    pub targets: Vec<u32>,
}

/// Parsed bank cfg. Field names mirror the Python `BankCfg` dataclass.
#[derive(Debug, Clone, Default)]
pub struct BankCfg {
    pub bank: i32, // -1 until a `bank = NN` line is seen
    pub includes: Vec<String>,
    pub entries: Vec<BankEntry>,
    pub names: Vec<NameDecl>,
    pub symbols: Vec<NameDecl>,
    /// Exact 24-bit executable function boundaries which must remain LLE.
    pub force_lle: BTreeSet<u32>,
    pub exclude_ranges: Vec<(u32, u32)>,
    pub authority_insns: BTreeMap<u32, Vec<u8>>,
    pub authority_data: Vec<(u32, u32)>,
    pub data_regions: Vec<(u32, u32, u32)>, // (bank, start, end)
    pub reloc_regions: Vec<RelocRegion>,
    pub ram_routines: Vec<RamRoutine>,
    pub exit_mx_at: Vec<(u8, u32, u8, u8)>, // (bank, addr16, m, x)
    pub exit_mx_at_per_variant: Vec<(u8, u32, u8, u8, u8, u8)>,
    /// `exit_mx_set` directives: (bank, addr16, entry_m, entry_x, exit widths).
    /// Declares that a callee entered at one variant returns in MORE THAN ONE
    /// width depending on the path taken -- which neither `exit_mx_at` (one
    /// width, broadcast to every variant) nor `exit_mx_at_per_variant` (one
    /// width per variant) can express. Feeds `callee_exit_mx_modes`, which the
    /// decoder already forks the post-call continuation on.
    pub exit_mx_set: Vec<(u8, u32, u8, u8, Vec<(u8, u8)>)>,
    /// `longjmp_slot <abs16>`: an absolute slot that only ever holds a stack
    /// pointer saved by `TSC; STA slot` in an enclosing frame. A TCS that
    /// reloads it in a function that did not save it leaves for that frame.
    pub longjmp_slots: Vec<u32>,
    pub auto_vectors: bool,
    pub indirect_dispatch: Vec<IndirectDispatch>,
    pub inline_dispatch_loops: BTreeSet<u32>,
    pub terminal_jsr: BTreeSet<u32>,
    pub noreturn_jsr: BTreeSet<u32>,
    /// `live_operand <site_pc16>`: the immediate at this site is read from
    /// the ROM image at run time. The analyzer keeps the instruction (its
    /// width and control flow do not depend on the value) but must not fold
    /// a fact out of the decoded bytes, which the host may since have edited.
    pub live_operand: BTreeSet<u32>,
    pub mod_operand: BTreeSet<u32>,
    /// `brk_rti <site_pc16>`: a BRK whose native vector is a bare RTI -- a
    /// two-byte no-op on hardware. Decoded as a fall-through, not poison.
    pub brk_rti: BTreeSet<u32>,
    /// `mod_hook <pc16> <c_function>`: a mutating, runtime-armed host callback
    /// before the instruction at <pc16>. The analyzer derives no value fact
    /// across the site (docs/MOD_HOOK.md). pc16 -> c_function.
    pub mod_hook: BTreeMap<u32, String>,
    /// `mod_hook_target <hook_pc16> <target_pc16>`: a PC the hook may redirect
    /// to; control can arrive there from the hook, so it is a value barrier too.
    pub mod_hook_target: BTreeMap<u32, BTreeSet<u32>>,
    pub hle_spc_upload: Vec<u32>,
    pub hle_func: BTreeMap<u32, String>, // pc16 -> c_function_name
    pub hle_dispatch: BTreeMap<u32, String>, // site_pc16 -> c_function_name
    pub force_variant_at: BTreeMap<u32, (u8, u8)>, // site_pc24 -> (m, x)
}

impl BankCfg {
    fn new() -> Self {
        BankCfg {
            bank: -1,
            ..Default::default()
        }
    }
}

fn parse_hex(token: &str) -> Result<u32, String> {
    let t = token
        .strip_prefix("0x")
        .or_else(|| token.strip_prefix("0X"))
        .unwrap_or(token);
    u32::from_str_radix(t, 16).map_err(|_| format!("bad hex {token:?}"))
}

/// Parse an `MmXn` variant token (e.g. "M1X1") into (m, x). Case-insensitive.
fn parse_mx(token: &str) -> Option<(u8, u8)> {
    let b = token.as_bytes();
    if b.len() == 4
        && (b[0] | 0x20) == b'm'
        && (b[2] | 0x20) == b'x'
        && (b[1] == b'0' || b[1] == b'1')
        && (b[3] == b'0' || b[3] == b'1')
    {
        Some((b[1] - b'0', b[3] - b'0'))
    } else {
        None
    }
}

/// Parse a contiguous hex-digit string into bytes (two hex digits per byte).
fn parse_hex_bytes(token: &str) -> Result<Vec<u8>, String> {
    if token.len() % 2 != 0 {
        return Err(format!("odd hex length {}", token.len()));
    }
    let mut out = Vec::with_capacity(token.len() / 2);
    let b = token.as_bytes();
    let mut i = 0;
    while i < b.len() {
        let hi = (b[i] as char)
            .to_digit(16)
            .ok_or_else(|| format!("bad hex digit {:?}", b[i] as char))?;
        let lo = (b[i + 1] as char)
            .to_digit(16)
            .ok_or_else(|| format!("bad hex digit {:?}", b[i + 1] as char))?;
        out.push(((hi << 4) | lo) as u8);
        i += 2;
    }
    Ok(out)
}

/// Strip a trailing `# ...` comment.
fn strip_comment(line: &str) -> &str {
    match line.find('#') {
        Some(idx) => line[..idx].trim_end(),
        None => line.trim_end(),
    }
}

fn is_valid_c_ident(name: &str) -> bool {
    // c_name.replace('_', '').isalnum() and not c_name[0].isdigit()
    let stripped: String = name.chars().filter(|&c| c != '_').collect();
    !stripped.is_empty()
        && stripped.chars().all(|c| c.is_ascii_alphanumeric())
        && !name
            .chars()
            .next()
            .map(|c| c.is_ascii_digit())
            .unwrap_or(true)
}

/// Parse a v1-format bank cfg file. `Err` on a malformed `bank =` / strict
/// directive; unrecognized directives are silently ignored.
pub fn load_bank_cfg<P: AsRef<Path>>(path: P) -> Result<BankCfg, String> {
    let path_disp = path.as_ref().display().to_string();
    // Python opens with errors='replace' — tolerate invalid UTF-8 (cfgs are
    // ASCII in practice, but a stray byte must not abort the load).
    let bytes = std::fs::read(&path).map_err(|e| format!("{path_disp}: {e}"))?;
    let text = String::from_utf8_lossy(&bytes);
    parse_bank_cfg(&text, &path_disp)
}

/// Core parser, factored out so tests can feed cfg text directly.
pub fn parse_bank_cfg(text: &str, path: &str) -> Result<BankCfg, String> {
    let mut cfg = BankCfg::new();
    let mut entry_mx_at: BTreeMap<u32, (u8, u8)> = BTreeMap::new();
    let mut end_at: BTreeMap<u32, u32> = BTreeMap::new();

    for raw in text.lines() {
        let stripped = strip_comment(raw).trim();
        if stripped.is_empty() {
            continue;
        }
        let tokens: Vec<&str> = stripped.split_whitespace().collect();
        let head = tokens[0];

        // bank = NN
        if head == "bank" && tokens.len() >= 3 && tokens[1] == "=" {
            cfg.bank = parse_hex(tokens[2])? as i32;
            continue;
        }
        // includes = a.h b.h c.h
        if head == "includes" && tokens.len() >= 3 && tokens[1] == "=" {
            cfg.includes = tokens[2..].iter().map(|s| s.to_string()).collect();
            continue;
        }
        // comment = ... (ignored)
        if head == "comment" && stripped.contains('=') {
            continue;
        }
        if head == "auto_vectors" {
            cfg.auto_vectors = true;
            continue;
        }
        if head == "authority_data" {
            if tokens.len() != 3 {
                return Err(format!(
                    "{path}: authority_data needs <start> <end_exclusive>"
                ));
            }
            let start = parse_hex(tokens[1])?;
            let end = parse_hex(tokens[2])?;
            if start >= end || end > 0x10000 {
                return Err(format!("{path}: invalid authority_data interval"));
            }
            cfg.authority_data.push((start, end));
            continue;
        }
        if head == "authority_insn" {
            if tokens.len() != 3 {
                return Err(format!("{path}: authority_insn needs <pc16> <hexbytes>"));
            }
            let start = parse_hex(tokens[1])?;
            let hex = tokens[2];
            if !hex.is_ascii()
                || hex.len() % 2 != 0
                || !(2..=8).contains(&hex.len())
                || start + (hex.len() / 2) as u32 > 0x10000
            {
                return Err(format!("{path}: invalid instruction authority"));
            }
            let raw: Vec<u8> = (0..hex.len())
                .step_by(2)
                .map(|i| {
                    u8::from_str_radix(&hex[i..i + 2], 16)
                        .map_err(|e| format!("{path}: invalid authority bytes: {e}"))
                })
                .collect::<Result<_, _>>()?;
            if cfg
                .authority_insns
                .get(&start)
                .is_some_and(|old| old != &raw)
            {
                return Err(format!("{path}: conflicting instruction authority"));
            }
            cfg.authority_insns.insert(start, raw);
            continue;
        }
        if head == "entry_mx_at" {
            if tokens.len() != 4 {
                return Err(format!(
                    "{path}: entry_mx_at needs <pc16> <m> <x>, got: {stripped:?}"
                ));
            }
            let pc16 = parse_hex(tokens[1])
                .map_err(|e| format!("{path}: entry_mx_at bad argument: {e}"))?
                & 0xFFFF;
            let m = tokens[2]
                .parse::<i32>()
                .map_err(|e| format!("{path}: entry_mx_at bad argument: {e}"))?;
            let x = tokens[3]
                .parse::<i32>()
                .map_err(|e| format!("{path}: entry_mx_at bad argument: {e}"))?;
            entry_mx_at.insert(pc16, ((m & 1) as u8, (x & 1) as u8));
            continue;
        }
        if head == "end_at" {
            if tokens.len() != 3 {
                return Err(format!(
                    "{path}: end_at needs <pc16> <end>, got: {stripped:?}"
                ));
            }
            let pc16 = parse_hex(tokens[1])
                .map_err(|e| format!("{path}: end_at bad argument: {e}"))?
                & 0xFFFF;
            let end =
                parse_hex(tokens[2]).map_err(|e| format!("{path}: end_at bad argument: {e}"))?;
            end_at.insert(pc16, end);
            continue;
        }
        // hle_spc_upload <hex_pc> [legacy|live]
        // The Rust analyzer only needs the entry address; the Python emitter
        // retains the optional protocol mode when selecting the runtime helper.
        if head == "hle_spc_upload" {
            if tokens.len() < 2 || tokens.len() > 3 {
                return Err(format!(
                    "{path}: hle_spc_upload needs <pc> and optional [legacy|live], got: {stripped:?}"
                ));
            }
            if tokens.len() == 3 && tokens[2] != "legacy" && tokens[2] != "live" {
                return Err(format!(
                    "{path}: hle_spc_upload mode must be legacy or live, got: {:?}",
                    tokens[2]
                ));
            }
            let pc16 =
                parse_hex(tokens[1]).map_err(|e| format!("{path}: hle_spc_upload {e}"))? & 0xFFFF;
            cfg.hle_spc_upload.push(pc16);
            continue;
        }
        // hle_func <pc16> <c_function_name> [max_master:N]
        // max_master only changes the emitted stub (recompiler/v2), not
        // analysis; it is validated here so both parsers accept the same lines.
        if head == "hle_func" {
            if tokens.len() != 3 && tokens.len() != 4 {
                return Err(format!(
                    "{path}: hle_func needs <pc> <c_function_name> [max_master:N], got: {stripped:?}"
                ));
            }
            if tokens.len() == 4 {
                let valid = tokens[3].strip_prefix("max_master:").is_some_and(|n| {
                    !n.is_empty()
                        && n.bytes().all(|b| b.is_ascii_digit())
                        && n.parse::<u32>().is_ok_and(|v| v > 0)
                });
                if !valid {
                    return Err(format!(
                        "{path}: hle_func option must be max_master:N (N > 0 master clocks), got: {:?}",
                        tokens[3]
                    ));
                }
            }
            let pc16 = parse_hex(tokens[1]).map_err(|e| format!("{path}: hle_func {e}"))? & 0xFFFF;
            let c_name = tokens[2];
            if !is_valid_c_ident(c_name) {
                return Err(format!(
                    "{path}: hle_func c_function_name must be a valid C identifier, got: {c_name:?}"
                ));
            }
            cfg.hle_func.insert(pc16, c_name.to_string());
            continue;
        }
        // force_lle <pc24>
        if head == "force_lle" {
            if tokens.len() != 2 {
                return Err(format!("{path}: force_lle needs <pc24>, got: {stripped:?}"));
            }
            let pc24 =
                parse_hex(tokens[1]).map_err(|e| format!("{path}: force_lle {e}"))? & 0xFFFFFF;
            if !cfg.force_lle.insert(pc24) {
                return Err(format!("{path}: force_lle duplicate boundary ${pc24:06X}"));
            }
            continue;
        }
        // force_variant_at <site_pc24> <m> <x>
        if head == "force_variant_at" {
            if tokens.len() != 4 {
                return Err(format!(
                    "{path}: force_variant_at needs <site_pc24> <m> <x>, got: {stripped:?}"
                ));
            }
            let site_pc24 = parse_hex(tokens[1])
                .map_err(|e| format!("{path}: force_variant_at {e}"))?
                & 0xFFFFFF;
            let m_val: i32 = tokens[2]
                .parse()
                .map_err(|_| format!("{path}: force_variant_at m and x must be 0 or 1"))?;
            let x_val: i32 = tokens[3]
                .parse()
                .map_err(|_| format!("{path}: force_variant_at m and x must be 0 or 1"))?;
            if !(m_val == 0 || m_val == 1) || !(x_val == 0 || x_val == 1) {
                return Err(format!(
                    "{path}: force_variant_at m and x must be 0 or 1, got m={m_val} x={x_val}"
                ));
            }
            if cfg.force_variant_at.contains_key(&site_pc24) {
                return Err(format!(
                    "{path}: force_variant_at duplicate site ${site_pc24:06X}"
                ));
            }
            cfg.force_variant_at
                .insert(site_pc24, (m_val as u8, x_val as u8));
            continue;
        }
        // hle_dispatch <site_pc16> <c_function_name>
        if head == "hle_dispatch" {
            if tokens.len() != 3 {
                return Err(format!(
                    "{path}: hle_dispatch needs <site_pc16> <c_function_name>, got: {stripped:?}"
                ));
            }
            let pc16 =
                parse_hex(tokens[1]).map_err(|e| format!("{path}: hle_dispatch {e}"))? & 0xFFFF;
            let c_name = tokens[2];
            if !is_valid_c_ident(c_name) {
                return Err(format!(
                    "{path}: hle_dispatch c_function_name must be a valid C identifier, got: {c_name:?}"
                ));
            }
            cfg.hle_dispatch.insert(pc16, c_name.to_string());
            continue;
        }
        // indirect_dispatch <site_pc> <count> idx:<X|Y> [tables:<lo>[,<hi>[,<bank>]]]
        if head == "indirect_dispatch" {
            if tokens.len() < 4 {
                return Err(format!(
                    "{path}: indirect_dispatch needs at least <site_pc> <count> idx:<reg> — got: {stripped:?}"
                ));
            }
            let site_pc16 = parse_hex(tokens[1])
                .map_err(|e| format!("{path}: indirect_dispatch {e}"))?
                & 0xFFFF;
            // Python int(tokens[2], 0): accepts 0x.. or decimal.
            let count: i64 = parse_int_auto(tokens[2])
                .map_err(|_| format!("{path}: indirect_dispatch bad count {:?}", tokens[2]))?;
            if count <= 0 || count > 4096 {
                return Err(format!(
                    "{path}: indirect_dispatch count {count} out of range (1..4096)"
                ));
            }
            let pointer_modes: Vec<&str> = tokens[3..]
                .iter()
                .copied()
                .filter(|token| {
                    matches!(
                        *token,
                        "ptrcall" | "ptrtail" | "ptrtail_popcall" | "rtsstack"
                    )
                })
                .collect();
            if !pointer_modes.is_empty() {
                if pointer_modes.len() != 1 {
                    return Err(format!(
                        "{path}: indirect_dispatch chooses exactly one pointer mode: {stripped:?}"
                    ));
                }
                let pointer_mode = pointer_modes[0];
                let mut targets = Vec::new();
                let mut return_pc = None;
                let mut frame_size = None;
                for t in &tokens[3..] {
                    if *t == pointer_mode {
                        continue;
                    }
                    if let Some(raw) = t.strip_prefix("targets:") {
                        for target in raw.split(',').filter(|target| !target.is_empty()) {
                            targets.push(
                                parse_hex(target).map_err(|e| {
                                    format!("{path}: indirect_dispatch targets: {e}")
                                })? & 0xFFFFFF,
                            );
                        }
                    } else if let Some(raw) = t.strip_prefix("return:") {
                        if pointer_mode != "ptrcall" {
                            return Err(format!(
                                "{path}: indirect_dispatch return: is only valid with ptrcall"
                            ));
                        }
                        return_pc = Some(
                            parse_hex(raw)
                                .map_err(|e| format!("{path}: indirect_dispatch return: {e}"))?
                                & 0xFFFF,
                        );
                    } else if let Some(raw) = t.strip_prefix("frame:") {
                        if pointer_mode != "ptrcall" {
                            return Err(format!(
                                "{path}: indirect_dispatch frame: is only valid with ptrcall"
                            ));
                        }
                        let size = parse_int_auto(raw).map_err(|_| {
                            format!("{path}: indirect_dispatch frame: bad size {raw:?}")
                        })?;
                        if size != 2 && size != 3 {
                            return Err(format!("{path}: indirect_dispatch frame: must be 2 or 3"));
                        }
                        frame_size = Some(size as u8);
                    } else {
                        return Err(format!(
                            "{path}: indirect_dispatch {pointer_mode} unknown option {t:?}"
                        ));
                    }
                }
                if targets.is_empty() {
                    return Err(format!(
                        "{path}: indirect_dispatch ptrcall needs targets:<...> — got: {stripped:?}"
                    ));
                }
                if targets.len() != count as usize {
                    return Err(format!(
                        "{path}: indirect_dispatch {pointer_mode} count {count} != {} targets",
                        targets.len()
                    ));
                }
                cfg.indirect_dispatch.push(IndirectDispatch {
                    site_pc16,
                    count: count as u32,
                    idx_reg: 'X',
                    table_bases: Vec::new(),
                    ptr_call: pointer_mode == "ptrcall",
                    return_pc,
                    frame_size,
                    pointer_match: pointer_mode != "rtsstack",
                    popped_call_frame: pointer_mode == "ptrtail_popcall",
                    rts_stack: pointer_mode == "rtsstack",
                    targets,
                });
                continue;
            }

            let mut idx_reg: Option<char> = None;
            let mut table_bases: Vec<u32> = Vec::new();
            let mut targets: Vec<u32> = Vec::new();
            for t in &tokens[3..] {
                if let Some(v) = t.strip_prefix("idx:") {
                    let v = v.to_ascii_uppercase();
                    if v != "X" && v != "Y" {
                        return Err(format!(
                            "{path}: indirect_dispatch idx: must be X or Y, got {v:?}"
                        ));
                    }
                    idx_reg = Some(v.chars().next().unwrap());
                } else if let Some(v) = t.strip_prefix("tables:") {
                    let raw_bases: Vec<&str> = v.split(',').collect();
                    if raw_bases.is_empty() || raw_bases.len() > 3 {
                        return Err(format!(
                            "{path}: indirect_dispatch tables: needs 1-3 comma-separated hex addresses, got {t:?}"
                        ));
                    }
                    let mut bases = Vec::with_capacity(raw_bases.len());
                    for b in raw_bases {
                        bases.push(
                            parse_hex(b)
                                .map_err(|e| format!("{path}: indirect_dispatch tables: {e}"))?
                                & 0xFFFF,
                        );
                    }
                    table_bases = bases;
                } else if let Some(raw) = t.strip_prefix("targets:") {
                    targets = raw
                        .split(',')
                        .filter(|v| !v.is_empty())
                        .map(|v| parse_hex(v).map(|pc| pc & 0xFFFFFF))
                        .collect::<Result<Vec<_>, _>>()
                        .map_err(|e| format!("{path}: indirect_dispatch targets: {e}"))?;
                    if targets.len() != count as usize {
                        return Err(format!("{path}: indexed target count must equal count"));
                    }
                } else {
                    return Err(format!("{path}: indirect_dispatch unknown option {t:?}"));
                }
            }
            let idx_reg = idx_reg.ok_or_else(|| {
                format!("{path}: indirect_dispatch needs idx:X or idx:Y — got: {stripped:?}")
            })?;
            if !targets.is_empty() && !table_bases.is_empty() {
                return Err(format!("{path}: choose indexed targets or ROM tables"));
            }
            cfg.indirect_dispatch.push(IndirectDispatch {
                site_pc16,
                count: count as u32,
                idx_reg,
                table_bases,
                ptr_call: false,
                return_pc: None,
                frame_size: None,
                pointer_match: false,
                popped_call_frame: false,
                rts_stack: false,
                targets,
            });
            continue;
        }
        // inline_dispatch_loop <site_pc16>
        if head == "inline_dispatch_loop" {
            if tokens.len() < 2 {
                return Err(format!(
                    "{path}: inline_dispatch_loop needs <site_pc16> — got: {stripped:?}"
                ));
            }
            let site_pc16 = parse_hex(tokens[1])
                .map_err(|e| format!("{path}: inline_dispatch_loop {e}"))?
                & 0xFFFF;
            cfg.inline_dispatch_loops.insert(site_pc16);
            continue;
        }
        // terminal_jsr <site_pc16>
        if head == "terminal_jsr" {
            if tokens.len() != 2 {
                return Err(format!(
                    "{path}: terminal_jsr needs exactly one <site_pc16>, got: {stripped:?}"
                ));
            }
            let site_pc16 =
                parse_hex(tokens[1]).map_err(|e| format!("{path}: terminal_jsr {e}"))? & 0xFFFF;
            if cfg.noreturn_jsr.contains(&site_pc16) {
                return Err(format!(
                    "{path}: JSR site ${site_pc16:04X} cannot be both terminal_jsr and noreturn_jsr"
                ));
            }
            if !cfg.terminal_jsr.insert(site_pc16) {
                return Err(format!(
                    "{path}: terminal_jsr duplicate site ${site_pc16:04X}"
                ));
            }
            continue;
        }
        // noreturn_jsr <site_pc16>
        if head == "noreturn_jsr" {
            if tokens.len() != 2 {
                return Err(format!(
                    "{path}: noreturn_jsr needs exactly one <site_pc16>, got: {stripped:?}"
                ));
            }
            let site_pc16 =
                parse_hex(tokens[1]).map_err(|e| format!("{path}: noreturn_jsr {e}"))? & 0xFFFF;
            if cfg.terminal_jsr.contains(&site_pc16) {
                return Err(format!(
                    "{path}: JSR site ${site_pc16:04X} cannot be both terminal_jsr and noreturn_jsr"
                ));
            }
            if !cfg.noreturn_jsr.insert(site_pc16) {
                return Err(format!(
                    "{path}: noreturn_jsr duplicate site ${site_pc16:04X}"
                ));
            }
            continue;
        }
        // live_operand <site_pc16>
        if head == "live_operand" {
            if tokens.len() != 2 {
                return Err(format!(
                    "{path}: live_operand needs exactly one <site_pc16>, got: {stripped:?}"
                ));
            }
            let site_pc16 =
                parse_hex(tokens[1]).map_err(|e| format!("{path}: live_operand {e}"))?;
            if site_pc16 > 0xFFFF {
                return Err(format!(
                    "{path}: live_operand needs a 16-bit PC in this cfg's bank, got {:?}",
                    tokens[1]
                ));
            }
            if cfg.mod_operand.contains(&site_pc16) || !cfg.live_operand.insert(site_pc16) {
                return Err(format!(
                    "{path}: live_operand duplicate site ${site_pc16:04X}"
                ));
            }
            continue;
        }
        // mod_operand <site_pc16>
        if head == "mod_operand" {
            if tokens.len() != 2 {
                return Err(format!(
                    "{path}: mod_operand needs exactly one <site_pc16>, got: {stripped:?}"
                ));
            }
            let site_pc16 = parse_hex(tokens[1]).map_err(|e| format!("{path}: mod_operand {e}"))?;
            if site_pc16 > 0xFFFF {
                return Err(format!(
                    "{path}: mod_operand needs a 16-bit PC in this cfg's bank, got {:?}",
                    tokens[1]
                ));
            }
            if cfg.live_operand.contains(&site_pc16) || !cfg.mod_operand.insert(site_pc16) {
                return Err(format!(
                    "{path}: mod_operand duplicate site ${site_pc16:04X}"
                ));
            }
            continue;
        }
        // mod_hook <pc16> <c_function>
        if head == "mod_hook" {
            if tokens.len() != 3 {
                return Err(format!(
                    "{path}: mod_hook needs <pc16> <c_function>, got: {stripped:?}"
                ));
            }
            let pc16 = parse_hex(tokens[1]).map_err(|e| format!("{path}: mod_hook {e}"))?;
            if pc16 > 0xFFFF {
                return Err(format!(
                    "{path}: mod_hook needs a 16-bit PC in this cfg's bank, got {:?}",
                    tokens[1]
                ));
            }
            let c_name = tokens[2];
            if !is_valid_c_ident(c_name) {
                return Err(format!(
                    "{path}: mod_hook c_function must be a valid C identifier, got: {c_name:?}"
                ));
            }
            if let Some(previous) = cfg.mod_hook.get(&pc16) {
                return Err(format!(
                    "{path}: mod_hook duplicate pc ${pc16:04X} ({previous} and {c_name})"
                ));
            }
            cfg.mod_hook.insert(pc16, c_name.to_string());
            continue;
        }
        // mod_hook_target <hook_pc16> <target_pc16>
        if head == "mod_hook_target" {
            if tokens.len() != 3 {
                return Err(format!(
                    "{path}: mod_hook_target needs <hook_pc16> <target_pc16>, got: {stripped:?}"
                ));
            }
            let mut pcs = [0u32; 2];
            for (slot, token) in pcs.iter_mut().zip(&tokens[1..3]) {
                let value = parse_hex(token).map_err(|e| format!("{path}: mod_hook_target {e}"))?;
                if value > 0xFFFF {
                    return Err(format!(
                        "{path}: mod_hook_target needs 16-bit PCs in this cfg's bank, got {token:?}"
                    ));
                }
                *slot = value;
            }
            let [hook_pc16, target_pc16] = pcs;
            if !cfg
                .mod_hook_target
                .entry(hook_pc16)
                .or_default()
                .insert(target_pc16)
            {
                return Err(format!(
                    "{path}: mod_hook_target duplicate target ${target_pc16:04X} for hook ${hook_pc16:04X}"
                ));
            }
            continue;
        }
        // brk_rti <site_pc16>
        if head == "brk_rti" {
            if tokens.len() != 2 {
                return Err(format!(
                    "{path}: brk_rti needs exactly one <site_pc16>, got: {stripped:?}"
                ));
            }
            let site_pc16 =
                parse_hex(tokens[1]).map_err(|e| format!("{path}: brk_rti {e}"))? & 0xFFFF;
            if !cfg.brk_rti.insert(site_pc16) {
                return Err(format!("{path}: brk_rti duplicate site ${site_pc16:04X}"));
            }
            continue;
        }
        // func <name> <hex_pc> [end:..] [tail_call:..] [exit_mx:M,X] ...
        if head == "func" {
            if tokens.len() < 3 {
                continue;
            }
            let name = tokens[1].to_string();
            // Python `_parse_hex(tokens[2])` raises on bad hex (no try/except in
            // the func branch), aborting the whole parse — propagate, don't skip.
            let start = parse_hex(tokens[2]).map_err(|e| format!("{path}: func {e}"))?;
            let mut end: Option<u32> = None;
            let mut tail_call_pc16: Option<u32> = None;
            let mut exit_mx: Option<(u8, u8)> = None;
            let mut entry_mx: Option<(u8, u8)> = None;
            let mut entry_s_offset_val: i32 = 0;
            let mut inline_skip_val: Option<i32> = None;
            let mut stack_args_val: Option<u8> = None;
            let mut force_variants_val: Option<Vec<(u8, u8)>> = None;
            let mut force_host_return_sites_val: BTreeSet<u32> = BTreeSet::new();
            for t in &tokens[3..] {
                if let Some(v) = t.strip_prefix("end:") {
                    if let Ok(e) = parse_hex(v) {
                        end = Some(e);
                    }
                } else if let Some(v) = t.strip_prefix("tail_call:") {
                    if let Ok(e) = parse_hex(v) {
                        tail_call_pc16 = Some(e);
                    }
                } else if let Some(v) = t.strip_prefix("exit_mx:") {
                    if let Some(mx) = parse_mx_pair(v) {
                        exit_mx = Some(mx);
                    }
                } else if let Some(v) = t.strip_prefix("entry_mx:") {
                    if let Some(mx) = parse_mx_pair(v) {
                        entry_mx = Some(mx);
                    }
                } else if let Some(v) = t.strip_prefix("force_variants:") {
                    // Python wraps the whole loop in one try: a 2-element pair
                    // whose int() fails discards the ENTIRE option (not just
                    // that pair). A non-2-element split is skipped silently.
                    let mut pairs = Vec::new();
                    let mut aborted = false;
                    for pair in v.split(';') {
                        let pv: Vec<&str> = pair.split(',').collect();
                        if pv.len() == 2 {
                            match (pv[0].parse::<i32>(), pv[1].parse::<i32>()) {
                                (Ok(m), Ok(x)) => pairs.push(((m & 1) as u8, (x & 1) as u8)),
                                _ => {
                                    aborted = true;
                                    break;
                                }
                            }
                        }
                    }
                    if !aborted && !pairs.is_empty() {
                        force_variants_val = Some(pairs);
                    }
                } else if let Some(v) = t.strip_prefix("entry_s_offset:") {
                    if let Ok(n) = v.parse::<i32>() {
                        entry_s_offset_val = n;
                    }
                } else if let Some(v) = t.strip_prefix("inline_skip:") {
                    if let Ok(n) = v.parse::<i32>() {
                        inline_skip_val = Some(n);
                    }
                } else if let Some(v) = t.strip_prefix("stack_args:") {
                    // Bytes the caller pushed before the call that the callee
                    // removes on return (e.g. a `PEA table; JSL dispatcher`
                    // whose dispatcher consumes the PEA). 1..=8.
                    match v.parse::<u8>() {
                        Ok(n) if (1..=8).contains(&n) => stack_args_val = Some(n),
                        _ => return Err(format!("{path}: func stack_args needs 1..8, got {v:?}")),
                    }
                } else if let Some(raw) = t.strip_prefix("force_host_return") {
                    // `force_host_return:<hex>[,<hex>]` — terminal RTS/RTL at the
                    // named SITE(s) host-returns RECOMP_RETURN_NORMAL, bypassing
                    // balanced-stack / ancestor-skip / dispatch. Lets a multi-
                    // return function host-return only its terminal. A bare token
                    // (no `:`) contributes no sites (matches the Python).
                    if let Some(list) = raw.strip_prefix(':') {
                        for tok in list.split(',') {
                            let tok = tok.trim();
                            if tok.is_empty() {
                                continue;
                            }
                            if let Ok(v) = u32::from_str_radix(tok, 16) {
                                force_host_return_sites_val.insert(v & 0xFFFFFF);
                            }
                        }
                    }
                }
            }
            let mut be = BankEntry::new(Some(name.clone()), start);
            be.end = end;
            be.tail_call_pc16 = tail_call_pc16;
            be.entry_s_offset = entry_s_offset_val;
            be.exit_mx = exit_mx;
            be.inline_skip = inline_skip_val;
            be.stack_args = stack_args_val;
            be.force_variants = force_variants_val;
            be.force_host_return_sites = force_host_return_sites_val;
            // Entry-mode seed: explicit entry_mx: wins; else *_STRAT/_ISTRAT → M1X0.
            if let Some((m, x)) = entry_mx {
                be.entry_m = m;
                be.entry_x = x;
            } else if name.ends_with("_STRAT") || name.ends_with("_ISTRAT") {
                be.entry_m = 1;
                be.entry_x = 0;
            }
            cfg.entries.push(be);
            continue;
        }
        // name <hex_addr> <friendly_name>
        if head == "name" {
            if tokens.len() < 3 {
                continue;
            }
            let addr = match parse_hex(tokens[1]) {
                Ok(v) => v,
                Err(_) => continue,
            };
            cfg.names.push(NameDecl {
                addr_24: addr,
                name: tokens[2].to_string(),
            });
            continue;
        }
        // symbol <hex_addr> <friendly_name>
        //
        // Non-promoting label overlay. Unlike `name`, this is not
        // auto-promoted into cfg.entries; it is only a friendly label for
        // code discovered through real control flow.
        if head == "symbol" {
            if tokens.len() < 3 {
                continue;
            }
            let addr = match parse_hex(tokens[1]) {
                Ok(v) => v,
                Err(_) => continue,
            };
            cfg.symbols.push(NameDecl {
                addr_24: addr,
                name: tokens[2].to_string(),
            });
            continue;
        }
        // exclude_range <start> <end>
        if head == "exclude_range" && tokens.len() >= 3 {
            if let (Ok(s), Ok(e)) = (parse_hex(tokens[1]), parse_hex(tokens[2])) {
                cfg.exclude_ranges.push((s, e));
            }
            continue;
        }
        // exit_mx_at <hex_24bit_addr> <m> <x>
        if head == "exit_mx_at" && tokens.len() >= 4 {
            if let (Ok(addr_24), Ok(m_val), Ok(x_val)) = (
                parse_hex(tokens[1]),
                tokens[2].parse::<i32>(),
                tokens[3].parse::<i32>(),
            ) {
                let bank_id = ((addr_24 >> 16) & 0xFF) as u8;
                let addr16 = addr_24 & 0xFFFF;
                cfg.exit_mx_at
                    .push((bank_id, addr16, (m_val & 1) as u8, (x_val & 1) as u8));
            }
            continue;
        }
        // longjmp_slot <abs16>
        if head == "longjmp_slot" {
            if tokens.len() != 2 {
                return Err(format!("{path}: longjmp_slot needs <abs16>"));
            }
            let slot = parse_hex(tokens[1])?;
            if slot > 0xffff {
                return Err(format!(
                    "{path}: longjmp_slot needs a 16-bit absolute address"
                ));
            }
            if !cfg.longjmp_slots.contains(&slot) {
                cfg.longjmp_slots.push(slot);
            }
            continue;
        }
        // exit_mx_variant <addr24> <entry_m> <entry_x> <exit_m> <exit_x>
        if head == "exit_mx_variant" {
            if tokens.len() != 6 {
                return Err(format!(
                    "{path}: exit_mx_variant needs <addr24> <entry_m> <entry_x> <exit_m> <exit_x>"
                ));
            }
            let addr = parse_hex(tokens[1])?;
            let widths: Result<Vec<u8>, _> = tokens[2..].iter().map(|v| v.parse::<u8>()).collect();
            let widths = widths.map_err(|_| format!("{path}: invalid exit_mx_variant widths"))?;
            if addr > 0xffffff || widths.iter().any(|&w| w > 1) {
                return Err(format!(
                    "{path}: exit_mx_variant needs a 24-bit address and 0/1 widths"
                ));
            }
            let item = (
                (addr >> 16) as u8,
                addr & 0xffff,
                widths[0],
                widths[1],
                widths[2],
                widths[3],
            );
            for old in &cfg.exit_mx_at_per_variant {
                if (old.0, old.1, old.2, old.3) == (item.0, item.1, item.2, item.3)
                    && (old.4, old.5) != (item.4, item.5)
                {
                    return Err(format!("{path}: conflicting exit_mx_variant"));
                }
            }
            if !cfg.exit_mx_at_per_variant.contains(&item) {
                cfg.exit_mx_at_per_variant.push(item);
            }
            continue;
        }

        // exit_mx_set <hex_24bit_addr> <entry MmXn> <exit MmXn>[,<exit MmXn>...]
        //
        // A callee that returns in several widths from a single entry variant.
        // SimCity 02:8000 is the motivating case: entered only at m0x0, it
        // returns in m0x1 or m1x1 because 02:803C jumps into a shared tail
        // ending at a different RTL from its own.
        //
        //   exit_mx_set 028000 M0X0 M0X1,M1X1
        if head == "exit_mx_set" {
            if tokens.len() < 4 {
                return Err(format!(
                    "{path}: exit_mx_set needs <addr24> <entry MmXn> <exit MmXn>[,...], got: {stripped:?}"
                ));
            }
            let addr_24 = parse_hex(tokens[1])
                .map_err(|e| format!("{path}: exit_mx_set bad address: {e}"))?;
            let entry = parse_mx(tokens[2]).ok_or_else(|| {
                format!(
                    "{path}: exit_mx_set bad entry variant {:?} (want M0X0..M1X1)",
                    tokens[2]
                )
            })?;
            // Join the tail before splitting so both `M0X1,M1X1` and
            // `M0X1, M1X1` parse -- the cfg tokenizer splits on whitespace,
            // so a space after the comma would otherwise produce an empty
            // element and a baffling error message.
            let exit_list = tokens[3..].join("");
            let mut exits: Vec<(u8, u8)> = Vec::new();
            for part in exit_list.split(',') {
                let mx = parse_mx(part.trim()).ok_or_else(|| {
                    format!("{path}: exit_mx_set bad exit variant {part:?} (want M0X0..M1X1)")
                })?;
                if !exits.contains(&mx) {
                    exits.push(mx);
                }
            }
            if exits.len() < 2 {
                return Err(format!(
                    "{path}: exit_mx_set needs two or more distinct exit widths in {stripped:?}; use exit_mx_at for a single one"
                ));
            }
            cfg.exit_mx_set.push((
                ((addr_24 >> 16) & 0xFF) as u8,
                addr_24 & 0xFFFF,
                entry.0,
                entry.1,
                exits,
            ));
            continue;
        }
        // reloc <ram_bank> <ram_addr> <rom_bank> <rom_off> <len>
        if head == "reloc" {
            if tokens.len() != 6 {
                return Err(format!(
                    "{path}: reloc needs <ram_bank> <ram_addr> <rom_bank> <rom_off> <len> (5 hex args), got: {stripped:?}"
                ));
            }
            let ram_bank = parse_hex(tokens[1])
                .map_err(|e| format!("{path}: reloc bad hex operand: {e}"))?
                & 0xFF;
            let ram_addr = parse_hex(tokens[2])
                .map_err(|e| format!("{path}: reloc bad hex operand: {e}"))?
                & 0xFFFF;
            let rom_bank = parse_hex(tokens[3])
                .map_err(|e| format!("{path}: reloc bad hex operand: {e}"))?
                & 0xFF;
            let rom_off = parse_hex(tokens[4])
                .map_err(|e| format!("{path}: reloc bad hex operand: {e}"))?
                & 0xFFFF;
            let length =
                parse_hex(tokens[5]).map_err(|e| format!("{path}: reloc bad hex operand: {e}"))?;
            if length == 0 {
                return Err(format!(
                    "{path}: reloc length must be positive, got ${length:X}"
                ));
            }
            cfg.reloc_regions.push(RelocRegion::new(
                ram_bank, ram_addr, rom_bank, rom_off, length,
            ));
            continue;
        }
        // ram_routine <pc24> <MmXn> <hexbytes>
        if head == "ram_routine" {
            if tokens.len() != 4 {
                return Err(format!(
                    "{path}: ram_routine needs <pc24> <MmXn> <hexbytes>, got: {stripped:?}"
                ));
            }
            let pc24 = parse_hex(tokens[1])
                .map_err(|e| format!("{path}: ram_routine bad pc24: {e}"))?
                & 0xFFFFFF;
            let (entry_m, entry_x) = parse_mx(tokens[2]).ok_or_else(|| {
                format!(
                    "{path}: ram_routine bad variant {:?} (want M0X0..M1X1)",
                    tokens[2]
                )
            })?;
            let bytes = parse_hex_bytes(tokens[3])
                .map_err(|e| format!("{path}: ram_routine bad hexbytes: {e}"))?;
            if bytes.is_empty() {
                return Err(format!(
                    "{path}: ram_routine {pc24:06X} has empty byte blob"
                ));
            }
            if !is_wram_pc24(pc24) {
                return Err(format!(
                    "{path}: ram_routine {pc24:06X} not in WRAM ($7E/$7F, or the                      $0000-$1FFF low-RAM mirror of a system bank)"
                ));
            }
            if (pc24 & 0xFFFF) as usize + bytes.len() > 0x10000
                || (!matches!((pc24 >> 16) & 0xFF, 0x7E | 0x7F)
                    && (pc24 & 0xFFFF) as usize + bytes.len() > 0x2000)
            {
                return Err(format!(
                    "{path}: ram_routine {pc24:06X} runs past the end of its WRAM window"
                ));
            }
            cfg.ram_routines.push(RamRoutine {
                pc24,
                entry_m,
                entry_x,
                bytes,
            });
            continue;
        }
        // data_region <bank> <start> <end>
        if head == "data_region" && tokens.len() >= 4 {
            if let (Ok(b), Ok(s), Ok(e)) = (
                parse_hex(tokens[1]),
                parse_hex(tokens[2]),
                parse_hex(tokens[3]),
            ) {
                cfg.data_regions.push((b, s, e));
            }
            continue;
        }
        // Anything else: silently ignore.
    }

    if cfg.bank < 0 {
        return Err(format!("{path}: missing 'bank = NN' line"));
    }

    // Inline contracts seed the consumed table; standalone directives win.
    let inline_exits: Vec<_> = cfg
        .entries
        .iter()
        .filter_map(|entry| {
            entry
                .exit_mx
                .map(|(m, x)| (cfg.bank as u8, entry.start & 0xffff, m, x))
        })
        .collect();
    cfg.exit_mx_at.splice(0..0, inline_exits);

    for entry in &mut cfg.entries {
        if let Some(&(m, x)) = entry_mx_at.get(&(entry.start & 0xFFFF)) {
            entry.entry_m = m;
            entry.entry_x = x;
        }
        if let Some(&end) = end_at.get(&(entry.start & 0xFFFF)) {
            entry.end = Some(end);
        }
    }

    // Auto-promote in-bank `name <addr> <friendly>` decls to emit entries.
    let mut existing_starts: BTreeSet<u32> = cfg.entries.iter().map(|e| e.start & 0xFFFF).collect();
    let bank = cfg.bank;
    let promotions: Vec<NameDecl> = cfg.names.clone();
    for nd in promotions {
        if ((nd.addr_24 >> 16) & 0xFF) as i32 != bank {
            continue;
        }
        let local_pc = nd.addr_24 & 0xFFFF;
        if existing_starts.contains(&local_pc) {
            continue;
        }
        cfg.entries.push(BankEntry::new(Some(nd.name), local_pc));
        existing_starts.insert(local_pc);
    }

    validate_mod_hooks(&cfg, path)?;
    Ok(cfg)
}

/// Cross-directive `mod_hook` checks. Port of cfg_loader._validate_mod_hooks.
fn validate_mod_hooks(cfg: &BankCfg, path: &str) -> Result<(), String> {
    for hook_pc16 in cfg.mod_hook_target.keys() {
        if !cfg.mod_hook.contains_key(hook_pc16) {
            return Err(format!(
                "{path}: mod_hook_target names ${hook_pc16:04X}, which is not a mod_hook in this cfg"
            ));
        }
    }
    let mut hle_spans: Vec<(&str, u32, u32)> = Vec::new();
    let mut add_span = |directive: &'static str, start: u32| {
        let start = start & 0xFFFF;
        let mut end = None;
        for entry in &cfg.entries {
            if entry.start & 0xFFFF == start {
                if let Some(e) = entry.end.filter(|e| *e != 0) {
                    end = Some(e & 0xFFFF);
                }
            }
        }
        let end = end.filter(|e| *e > start).unwrap_or(start + 1);
        hle_spans.push((directive, start, end));
    };
    for &start in cfg.hle_func.keys() {
        add_span("hle_func", start);
    }
    for &start in &cfg.hle_spc_upload {
        add_span("hle_spc_upload", start);
    }
    for &hook_pc16 in cfg.mod_hook.keys() {
        let mut sites = vec![("mod_hook", hook_pc16)];
        if let Some(targets) = cfg.mod_hook_target.get(&hook_pc16) {
            sites.extend(targets.iter().map(|&t| ("mod_hook_target", t)));
        }
        for (what, pc16) in sites {
            for &(directive, start, end) in &hle_spans {
                if start <= pc16 && pc16 < end {
                    return Err(format!(
                        "{path}: {what} ${pc16:04X} lies in the routine at ${start:04X} replaced by {directive}; no compiled instruction runs there (change the helper instead)"
                    ));
                }
            }
        }
    }
    Ok(())
}

/// Parse "M,X" → (m&1, x&1), or None if malformed (matches the Python
/// try/except that silently leaves the field unset).
fn parse_mx_pair(s: &str) -> Option<(u8, u8)> {
    let parts: Vec<&str> = s.split(',').collect();
    if parts.len() != 2 {
        return None;
    }
    let m: i32 = parts[0].parse().ok()?;
    let x: i32 = parts[1].parse().ok()?;
    Some(((m & 1) as u8, (x & 1) as u8))
}

/// Python `int(tok, 0)`: decimal, or 0x/0o/0b prefixed.
fn parse_int_auto(tok: &str) -> Result<i64, std::num::ParseIntError> {
    if let Some(h) = tok.strip_prefix("0x").or_else(|| tok.strip_prefix("0X")) {
        i64::from_str_radix(h, 16)
    } else if let Some(o) = tok.strip_prefix("0o").or_else(|| tok.strip_prefix("0O")) {
        i64::from_str_radix(o, 8)
    } else if let Some(b) = tok.strip_prefix("0b").or_else(|| tok.strip_prefix("0B")) {
        i64::from_str_radix(b, 2)
    } else {
        tok.parse::<i64>()
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn missing_bank_errors() {
        assert!(parse_bank_cfg("func Foo 8000\n", "t").is_err());
    }

    #[test]
    fn basic_func_and_bank() {
        let cfg = parse_bank_cfg("bank = 07\nfunc I_RESET d127\n", "t").unwrap();
        assert_eq!(cfg.bank, 0x07);
        assert_eq!(cfg.entries.len(), 1);
        let e = &cfg.entries[0];
        assert_eq!(e.name.as_deref(), Some("I_RESET"));
        assert_eq!(e.start, 0xD127);
        assert_eq!((e.entry_m, e.entry_x), (1, 1));
    }

    #[test]
    fn strat_entry_seed() {
        let cfg = parse_bank_cfg("bank = 00\nfunc M8_STRAT 8006\n", "t").unwrap();
        let e = &cfg.entries[0];
        assert_eq!((e.entry_m, e.entry_x), (1, 0));
    }

    #[test]
    fn func_options() {
        let cfg = parse_bank_cfg(
            "bank = 00\nfunc Foo 8000 end:8100 exit_mx:1,0 entry_mx:0,1 inline_skip:3 force_variants:1,1;0,0\n",
            "t",
        )
        .unwrap();
        let e = &cfg.entries[0];
        assert_eq!(e.end, Some(0x8100));
        assert_eq!(e.exit_mx, Some((1, 0)));
        assert_eq!((e.entry_m, e.entry_x), (0, 1)); // entry_mx wins
        assert_eq!(e.inline_skip, Some(3));
        assert_eq!(e.force_variants, Some(vec![(1, 1), (0, 0)]));
    }

    #[test]
    fn reloc_and_data_region() {
        let cfg = parse_bank_cfg(
            "bank = 02\nreloc 7E 321F 02 8000 5C00\ndata_region 03 e000 e100\n",
            "t",
        )
        .unwrap();
        assert_eq!(cfg.reloc_regions.len(), 1);
        assert_eq!(
            cfg.reloc_regions[0],
            RelocRegion::new(0x7E, 0x321F, 0x02, 0x8000, 0x5C00)
        );
        assert_eq!(cfg.data_regions, vec![(0x03, 0xE000, 0xE100)]);
    }

    #[test]
    fn ram_routine_parse() {
        let cfg = parse_bank_cfg("bank = 00\nram_routine 7F8000 M1X1 A9F08D01026B\n", "t").unwrap();
        assert_eq!(cfg.ram_routines.len(), 1);
        let r = &cfg.ram_routines[0];
        assert_eq!(r.pc24, 0x7F8000);
        assert_eq!((r.entry_m, r.entry_x), (1, 1));
        assert_eq!(r.bytes, vec![0xA9, 0xF0, 0x8D, 0x01, 0x02, 0x6B]);
    }

    #[test]
    fn ram_routine_rejects_rom_bank() {
        // Non-WRAM bank is rejected.
        assert!(parse_bank_cfg("bank = 00\nram_routine 008000 M1X1 6B\n", "t").is_err());
        // Odd hex length is rejected.
        assert!(parse_bank_cfg("bank = 00\nram_routine 7F8000 M1X1 A9F0F\n", "t").is_err());
        // Bad variant token is rejected.
        assert!(parse_bank_cfg("bank = 00\nram_routine 7F8000 Q9Z9 6B\n", "t").is_err());
    }

    #[test]
    fn ram_routine_accepts_the_low_ram_mirror() {
        // A routine copied to low WRAM and called through a system bank's
        // $0000-$1FFF mirror (FFMQ's JSL $00:014F stubs).
        let cfg = parse_bank_cfg(
            "bank = 00
ram_routine 00014F M0X0 229F96006B
",
            "t",
        )
        .unwrap();
        assert_eq!(cfg.ram_routines[0].pc24, 0x00014F);
        assert!(parse_bank_cfg(
            "bank = 00
ram_routine 801FFC M1X1 EAEAEA6B
",
            "t"
        )
        .is_ok());
        // Past the 8 KiB mirror, or in a bank with no WRAM mirror: rejected.
        assert!(parse_bank_cfg(
            "bank = 00
ram_routine 001FFE M1X1 EAEA6B
",
            "t"
        )
        .is_err());
        assert!(parse_bank_cfg(
            "bank = 00
ram_routine 00200 M1X1 6B
",
            "t"
        )
        .is_ok());
        assert!(parse_bank_cfg(
            "bank = 00
ram_routine 002000 M1X1 6B
",
            "t"
        )
        .is_err());
        assert!(parse_bank_cfg(
            "bank = 00
ram_routine 40014F M1X1 6B
",
            "t"
        )
        .is_err());
        assert!(is_wram_pc24(0x7E2000) && is_wram_pc24(0xBF0000) && !is_wram_pc24(0xC00000));
    }

    #[test]
    fn indirect_dispatch_parse() {
        let cfg = parse_bank_cfg(
            "bank = 03\nindirect_dispatch e19e 8 idx:X tables:9000,9100\n",
            "t",
        )
        .unwrap();
        assert_eq!(cfg.indirect_dispatch.len(), 1);
        let d = &cfg.indirect_dispatch[0];
        assert_eq!(d.site_pc16, 0xE19E);
        assert_eq!(d.count, 8);
        assert_eq!(d.idx_reg, 'X');
        assert_eq!(d.table_bases, vec![0x9000, 0x9100]);
        assert!(!d.ptr_call);
        assert!(!d.pointer_match);
        assert!(!d.popped_call_frame);
        assert!(!d.rts_stack);
        assert!(d.targets.is_empty());
    }

    #[test]
    fn ptrcall_targets_preserve_16_and_24_bit_values() {
        let cfg = parse_bank_cfg(
            "bank = 08\nindirect_dispatch 852c 3 ptrcall targets:8569,8884B8,91D27F\n",
            "t",
        )
        .unwrap();
        let dispatch = &cfg.indirect_dispatch[0];
        assert!(dispatch.ptr_call);
        assert!(dispatch.pointer_match);
        assert_eq!(dispatch.idx_reg, 'X');
        assert_eq!(dispatch.targets, vec![0x8569, 0x8884B8, 0x91D27F]);
    }

    #[test]
    fn ptrcall_accepts_explicit_return_pc() {
        let cfg = parse_bank_cfg(
            "bank = 80\nindirect_dispatch 86f7 1 ptrcall return:84cf frame:2 targets:809391\n",
            "t",
        )
        .unwrap();
        assert_eq!(cfg.indirect_dispatch[0].return_pc, Some(0x84CF));
        assert_eq!(cfg.indirect_dispatch[0].frame_size, Some(2));
    }

    #[test]
    fn ptrtail_rejects_explicit_return_pc() {
        let err = parse_bank_cfg(
            "bank = 80\nindirect_dispatch 86f7 1 ptrtail return:84cf targets:809391\n",
            "t",
        )
        .unwrap_err();
        assert!(err.contains("return: is only valid with ptrcall"));
    }

    #[test]
    fn exit_mx_set_parses_a_multi_width_exit() {
        let cfg = parse_bank_cfg(
            "bank = 02
\
             exit_mx_set 028000 M0X0 M0X1,M1X1
\
             exit_mx_set 00c3f9 m0x0 M0X0, M0X1
",
            "t",
        )
        .unwrap();
        assert_eq!(cfg.exit_mx_set.len(), 2);
        let (bank, addr16, em, ex, ref exits) = cfg.exit_mx_set[0];
        assert_eq!((bank, addr16, em, ex), (0x02, 0x8000, 0, 0));
        assert_eq!(exits, &vec![(0, 1), (1, 1)]);
        // lower case and a space after the comma are both accepted
        let (bank1, addr1, _, _, ref exits1) = cfg.exit_mx_set[1];
        assert_eq!((bank1, addr1), (0x00, 0xc3f9));
        assert_eq!(exits1, &vec![(0, 0), (0, 1)]);
    }

    #[test]
    fn exit_mx_set_rejects_a_single_width() {
        // A one-element set is an exact fact wearing a set's clothes; it
        // belongs in exit_mx_at, and silently accepting it here would give
        // two spellings for one thing.
        let err = parse_bank_cfg(
            "bank = 02
exit_mx_set 028000 M0X0 M0X1
",
            "t",
        )
        .unwrap_err();
        assert!(err.contains("exit_mx_at"), "unhelpful message: {err}");
    }

    #[test]
    fn exit_mx_set_rejects_malformed_variants() {
        for line in [
            "exit_mx_set 028000 M0X0
", // no exit list
            "exit_mx_set 028000 Q0X0 M0X1,M1X1
", // bad entry variant
            "exit_mx_set 028000 M0X0 M0X1,M2X1
", // bad exit variant
            "exit_mx_set zzzz M0X0 M0X1,M1X1
", // bad address
        ] {
            let src = format!(
                "bank = 02
{line}"
            );
            assert!(
                parse_bank_cfg(&src, "t").is_err(),
                "should have been rejected: {line}"
            );
        }
    }

    #[test]
    fn dkc2_pointer_tail_modes_parse() {
        let cfg = parse_bank_cfg(
            "bank = B3\n\
             indirect_dispatch A364 2 ptrtail targets:B39E10,B3A441\n\
             indirect_dispatch A010 1 ptrtail_popcall targets:B38052\n\
             indirect_dispatch F000 2 rtsstack targets:B3F100,B3F200\n",
            "t",
        )
        .unwrap();
        let tail = &cfg.indirect_dispatch[0];
        assert!(!tail.ptr_call && tail.pointer_match);
        assert!(!tail.popped_call_frame && !tail.rts_stack);
        let pop = &cfg.indirect_dispatch[1];
        assert!(!pop.ptr_call && pop.pointer_match && pop.popped_call_frame);
        assert!(!pop.rts_stack);
        let rts = &cfg.indirect_dispatch[2];
        assert!(!rts.ptr_call && !rts.pointer_match);
        assert!(!rts.popped_call_frame && rts.rts_stack);
    }

    #[test]
    fn indexed_explicit_targets_preserve_slots_and_reject_ambiguous_authority() {
        let cfg = parse_bank_cfg(
            "bank = 00\nindirect_dispatch 8005 3 idx:Y targets:009000,000000,009100\n",
            "t",
        )
        .unwrap();
        let site = &cfg.indirect_dispatch[0];
        assert_eq!(site.idx_reg, 'Y');
        assert_eq!(site.targets, vec![0x009000, 0, 0x009100]);
        assert!(!site.pointer_match && !site.rts_stack && site.table_bases.is_empty());
        for line in [
            "indirect_dispatch 8005 2 idx:Y targets:009000",
            "indirect_dispatch 8005 2 idx:Y targets:",
            "indirect_dispatch 8005 1 idx:Y tables:8100 targets:009000",
        ] {
            assert!(parse_bank_cfg(&format!("bank = 00\n{line}\n"), "t").is_err());
        }
    }

    #[test]
    fn terminal_jsr_parse() {
        let cfg = parse_bank_cfg("bank = B3\nterminal_jsr A436\n", "test.cfg").unwrap();
        assert_eq!(cfg.terminal_jsr, BTreeSet::from([0xA436]));
    }

    #[test]
    fn live_operand_parse() {
        let cfg = parse_bank_cfg("bank = 00\nlive_operand C236\n", "test.cfg").unwrap();
        assert_eq!(cfg.live_operand, BTreeSet::from([0xC236]));
        assert!(parse_bank_cfg(
            "bank = 00\nlive_operand C236\nlive_operand C236\n",
            "test.cfg"
        )
        .is_err());
        assert!(parse_bank_cfg("bank = 00\nlive_operand\n", "test.cfg").is_err());
    }

    #[test]
    fn mod_hook_parse() {
        let cfg = parse_bank_cfg(
            "bank = 00
mod_hook 9102 HRedir
mod_hook_target 9102 9106
mod_hook_target 9102 9104
",
            "test.cfg",
        )
        .unwrap();
        assert_eq!(
            cfg.mod_hook.get(&0x9102).map(String::as_str),
            Some("HRedir")
        );
        assert_eq!(
            cfg.mod_hook_target[&0x9102],
            BTreeSet::from([0x9104, 0x9106])
        );
    }

    #[test]
    fn mod_hook_rejects_malformed_and_hle_sites() {
        for (text, why) in [
            (
                "mod_hook 9102
",
                "needs <pc16> <c_function>",
            ),
            (
                "mod_hook 9102 9Bad
",
                "valid C identifier",
            ),
            (
                "mod_hook 9102 A
mod_hook 9102 B
",
                "duplicate pc",
            ),
            (
                "mod_hook 10000 A
",
                "16-bit",
            ),
            (
                "mod_hook 9102 A
mod_hook_target 9102 9106
mod_hook_target 9102 9106
",
                "duplicate target",
            ),
            (
                "mod_hook_target 9102 9106
",
                "not a mod_hook",
            ),
            (
                "hle_func 9100 Hle
mod_hook 9100 A
",
                "replaced by hle_func",
            ),
            (
                "func Sub 9100 end:9110
hle_func 9100 Hle
mod_hook 9104 A
",
                "replaced by hle_func",
            ),
            (
                "hle_spc_upload 9100
mod_hook 9100 A
",
                "replaced by hle_spc_upload",
            ),
        ] {
            let err = parse_bank_cfg(
                &format!(
                    "bank = 00
{text}"
                ),
                "test.cfg",
            )
            .unwrap_err();
            assert!(err.contains(why), "{text:?}: {err}");
        }
        assert!(parse_bank_cfg(
            "bank = 00
func Sub 9100 end:9110
hle_func 9100 Hle
mod_hook 9110 A
",
            "test.cfg"
        )
        .is_ok());
    }

    #[test]
    fn live_operand_rejects_out_of_bank_addresses() {
        for site in ["10000", "038B27", "838B27"] {
            let text = format!("bank = 03\nlive_operand {site}\n");
            let result = parse_bank_cfg(&text, "test.cfg");
            assert!(result.is_err(), "accepted out-of-bank site {site}");
            assert!(result.unwrap_err().contains("16-bit"));
        }
    }

    #[test]
    fn brk_rti_parse() {
        let cfg = parse_bank_cfg("bank = 80\nbrk_rti B577\n", "test.cfg").unwrap();
        assert_eq!(cfg.brk_rti, BTreeSet::from([0xB577]));
        assert!(parse_bank_cfg("bank = 80\nbrk_rti B577\nbrk_rti B577\n", "test.cfg").is_err());
        assert!(parse_bank_cfg("bank = 80\nbrk_rti\n", "test.cfg").is_err());
    }

    #[test]
    fn noreturn_jsr_parse() {
        let cfg = parse_bank_cfg("bank = BA\nnoreturn_jsr 9C36\n", "test.cfg").unwrap();
        assert_eq!(cfg.noreturn_jsr, BTreeSet::from([0x9C36]));
    }

    #[test]
    fn noreturn_jsr_rejects_terminal_contract_at_same_site() {
        for directives in [
            "terminal_jsr 9C36\nnoreturn_jsr 9C36",
            "noreturn_jsr 9C36\nterminal_jsr 9C36",
        ] {
            let text = format!("bank = BA\n{directives}\n");
            let err = parse_bank_cfg(&text, "test.cfg").unwrap_err();
            assert!(err.contains("cannot be both terminal_jsr and noreturn_jsr"));
        }
    }

    #[test]
    fn ptrcall_count_must_match_targets() {
        let err = parse_bank_cfg(
            "bank = 08\nindirect_dispatch 852c 2 ptrcall targets:8569\n",
            "t",
        )
        .unwrap_err();
        assert!(err.contains("count 2 != 1 targets"));
    }

    #[test]
    fn postdeclared_entry_and_end_overrides_apply() {
        let cfg = parse_bank_cfg(
            "bank = 02\nfunc Root 8000 end:8010\nentry_mx_at 8000 0 0\nend_at 8000 8020\n",
            "t",
        )
        .unwrap();
        let entry = &cfg.entries[0];
        assert_eq!((entry.entry_m, entry.entry_x), (0, 0));
        assert_eq!(entry.end, Some(0x8020));
    }

    #[test]
    fn name_autopromote_in_bank() {
        // In-bank name without a func entry → promoted to an entry.
        let cfg =
            parse_bank_cfg("bank = 01\nname 018640 Foo\nname 008000 CrossBank\n", "t").unwrap();
        // 018640 is in-bank (bank 01) → promoted; 008000 is bank 00 → not.
        assert!(cfg
            .entries
            .iter()
            .any(|e| e.name.as_deref() == Some("Foo") && e.start == 0x8640));
        assert!(!cfg
            .entries
            .iter()
            .any(|e| e.name.as_deref() == Some("CrossBank")));
        assert_eq!(cfg.names.len(), 2);
    }

    #[test]
    fn force_variant_dup_errors() {
        assert!(parse_bank_cfg(
            "bank = 00\nforce_variant_at 008100 1 0\nforce_variant_at 008100 0 1\n",
            "t"
        )
        .is_err());
    }

    #[test]
    fn force_lle_parses_absolute_boundary_and_rejects_duplicates() {
        let cfg = parse_bank_cfg("bank = 00\nforce_lle 038DA0\n", "t").unwrap();
        assert_eq!(cfg.force_lle, BTreeSet::from([0x038DA0]));
        assert!(parse_bank_cfg("bank = 00\nforce_lle 038DA0\nforce_lle 038DA0\n", "t").is_err());
    }

    #[test]
    fn declared_exit_contracts_are_consumable_and_strict() {
        let cfg = parse_bank_cfg("bank = 00\nfunc Root 8000 exit_mx:1,1\nexit_mx_at 008000 0 0\nexit_mx_variant 008000 1 0 0 1\n", "t").unwrap();
        assert_eq!(cfg.exit_mx_at, vec![(0, 0x8000, 1, 1), (0, 0x8000, 0, 0)]);
        assert_eq!(cfg.exit_mx_at_per_variant, vec![(0, 0x8000, 1, 0, 0, 1)]);
        for line in [
            "exit_mx_variant 008000 1 0 0",
            "exit_mx_variant 008000 1 0 0 2",
            "exit_mx_variant 1000000 1 0 0 1",
            "exit_mx_variant 008000 1 0 0 1\nexit_mx_variant 008000 1 0 1 1",
        ] {
            assert!(parse_bank_cfg(&format!("bank = 00\n{line}\n"), "t").is_err());
        }
    }

    #[test]
    fn hle_func_accepts_max_master_and_rejects_other_options() {
        let cfg =
            parse_bank_cfg("bank = 00\nhle_func 9776 HleTest max_master:2048\n", "t").unwrap();
        assert_eq!(
            cfg.hle_func.get(&0x9776).map(String::as_str),
            Some("HleTest")
        );
        for option in [
            "max_master:0",
            "max_master:",
            "max_master:+5",
            "max_master:2k",
            "frame:3",
        ] {
            let err = parse_bank_cfg(&format!("bank = 00\nhle_func 9776 HleTest {option}\n"), "t")
                .unwrap_err();
            assert!(err.contains("max_master"), "{option}: {err}");
        }
        assert!(parse_bank_cfg("bank = 00\nhle_func 9776 HleTest max_master:1 x\n", "t").is_err());
    }
}
