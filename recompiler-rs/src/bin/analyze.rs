//! Native implementation of the LLE-first whole-program analysis pass.
//!
//! This intentionally emits the Python `ProgramManifest` wire format so the
//! two engines can be compared fact-for-fact while the native backend is
//! brought forward.  It does not emit or publish generated C.

#![allow(clippy::type_complexity)]

use std::collections::{BTreeMap, BTreeSet, HashMap, HashSet};
use std::fs;
use std::io::{Read, Write};
use std::panic::{catch_unwind, AssertUnwindSafe};
use std::path::{Path, PathBuf};
use std::sync::Arc;
use std::time::Instant;

use serde_json::{json, Map, Value};

use snesrecomp_analyzer::cfg::{load_bank_cfg, BankCfg, BankEntry};
use snesrecomp_analyzer::decoder::{
    analyze_function_exit_mx, analyze_function_exit_mx_modes_with_sets,
    classify_dispatch_helper_with_barrier, decode_function, detect_inline_arg_bytes_with_barrier,
    function_exit_mx_equation, function_return_stack_delta_states, DecodeCache, DecodeEnv,
    FunctionDecodeGraph, IndirectDispatchSite, NONLOCAL_RETURN_DEPENDENCY,
};
use snesrecomp_analyzer::insn::Mode;
use snesrecomp_analyzer::source_reads;
#[path = "analyze/source_certificate.rs"]
mod source_certificate;
use snesrecomp_analyzer::rom::{
    addr_to_rom_offset, detect_rom_mapping, execution_mirror_bank as mirror_bank, is_rom_address,
    load_rom, vector_table_offset, RelocRegion, RomMapping,
};

#[derive(Debug, Clone, Copy, PartialEq, Eq, PartialOrd, Ord, Hash)]
struct VariantKey {
    pc24: u32,
    m: u8,
    x: u8,
}

impl VariantKey {
    fn new(pc24: u32, m: u8, x: u8) -> Self {
        Self {
            pc24: pc24 & 0xFFFFFF,
            m: m & 1,
            x: x & 1,
        }
    }

    fn manifest_key(self) -> String {
        format!("{:06X}:M{}X{}", self.pc24, self.m, self.x)
    }

    fn json(self) -> Value {
        json!({"pc24": self.pc24, "m": self.m, "x": self.x})
    }
}

#[derive(Debug, Clone, PartialEq, Eq, PartialOrd, Ord)]
struct DemandEdge {
    site_pc24: u32,
    kind: &'static str,
    resolution: &'static str,
    target: Option<VariantKey>,
    detail: String,
}

impl DemandEdge {
    fn json(&self) -> Value {
        json!({
            "site_pc24": self.site_pc24,
            "kind": self.kind,
            "resolution": self.resolution,
            "target": self.target.map(VariantKey::json).unwrap_or(Value::Null),
            "detail": self.detail,
        })
    }
}

#[derive(Debug, Clone)]
struct NodeSummary {
    key: VariantKey,
    disposition: &'static str,
    instruction_count: usize,
    min_pc24: u32,
    max_pc24: u32,
    demands: Vec<DemandEdge>,
    reasons: Vec<String>,
    /// (pc24, length, m << 1 | x) of every decoded instruction, for
    /// `--coverage-out`. Not part of the manifest wire format.
    insns: Arc<Vec<(u32, u8, u8)>>,
}

impl NodeSummary {
    fn json(&self) -> Value {
        json!({
            "key": self.key.json(),
            "disposition": self.disposition,
            "instruction_count": self.instruction_count,
            "min_pc24": self.min_pc24,
            "max_pc24": self.max_pc24,
            "demands": self.demands.iter().map(DemandEdge::json).collect::<Vec<_>>(),
            // Digests are deliberately backend-local cache keys.  The
            // compatibility checker excludes them from semantic comparison.
            "reasons": self.reasons,
            "digest": "native",
        })
    }
}

#[derive(Default)]
struct Inputs {
    rom_image_size: usize,
    cfgs: Vec<BankCfg>,
    roots: BTreeSet<VariantKey>,
    entries: HashMap<u32, BankEntry>,
    sibling_entries: HashMap<u32, BTreeSet<u32>>,
    /// Per bank (and its execution mirror): 16-bit PCs whose bodies are
    /// replaced by `hle_func` / `hle_spc_upload` host implementations.
    hle_entries: HashMap<u32, BTreeSet<u32>>,
    cfg_index: HashMap<u32, usize>,
    authority_bytes: HashMap<u32, Vec<u8>>,
    authority_data: HashMap<u32, Vec<bool>>,
    longjmp_slots: HashSet<u32>,
    data_regions: Vec<(u32, u32, u32)>,
    exclude_ranges: HashMap<u32, Vec<(u32, u32)>>,
    force_lle: BTreeSet<u32>,
    indirect_dispatch: HashMap<u32, IndirectDispatchSite>,
    hle_dispatch: HashMap<u32, String>,
    inline_skip: HashMap<u32, i32>,
    stack_args: HashMap<u32, u8>,
    terminal_jsr_sites: BTreeSet<u32>,
    live_operand_sites: BTreeSet<u32>,
    /// cfg `mod_hook` sites / `mod_hook_target` PCs (24-bit, mirrors
    /// included): value barriers (docs/MOD_HOOK.md "Analysis").
    mod_hook_sites: BTreeSet<u32>,
    mod_hook_target_sites: BTreeSet<u32>,
    /// Union of the two, for the callee idiom scanners.
    mod_hook_barrier: BTreeSet<u32>,
    brk_rti_sites: BTreeSet<u32>,
    declared_exit_modes: HashMap<(u32, u8, u8), (u8, u8)>,
    declared_exit_sets: HashMap<(u32, u8, u8), Vec<(u8, u8)>>,
    /// Synthetic reloc regions redirecting WRAM ram_routine entries to blob
    /// bytes appended to the ROM image (plus any cfg `reloc` directives).
    reloc_regions: Vec<RelocRegion>,
}

fn arg_value(args: &[String], flag: &str) -> Option<String> {
    args.windows(2).find(|w| w[0] == flag).map(|w| w[1].clone())
}

fn arg_values(args: &[String], flag: &str) -> Vec<String> {
    args.windows(2)
        .filter(|w| w[0] == flag)
        .map(|w| w[1].clone())
        .collect()
}

fn arg_file_values(args: &[String], flag: &str) -> Vec<String> {
    let mut values = Vec::new();
    for path in arg_values(args, flag) {
        let text =
            fs::read_to_string(&path).unwrap_or_else(|err| panic!("read {flag} {path:?}: {err}"));
        values.extend(
            text.lines()
                .map(str::trim)
                .filter(|line| !line.is_empty() && !line.starts_with('#'))
                .map(str::to_string),
        );
    }
    values
}

fn has_arg(args: &[String], flag: &str) -> bool {
    args.iter().any(|arg| arg == flag)
}

fn filename_bank(path: &Path) -> Option<u32> {
    let name = path.file_name()?.to_str()?;
    let body = name.strip_prefix("bank")?.strip_suffix(".cfg")?;
    u32::from_str_radix(body, 16).ok()
}

fn mirror_pc24(mapping: RomMapping, pc24: u32) -> Option<u32> {
    mirror_bank(mapping, (pc24 >> 16) & 0xFF).map(|bank| (bank << 16) | (pc24 & 0xFFFF))
}

fn rom_u16(rom: &[u8], offset: usize) -> Option<u32> {
    Some(
        *source_reads::get_byte(rom, offset)? as u32
            | ((*source_reads::get_byte(rom, offset + 1)? as u32) << 8),
    )
}

fn rom_byte(rom: &[u8], mapping: RomMapping, bank: u32, addr: u32) -> Option<u8> {
    if !is_rom_address(mapping, bank, addr) {
        return None;
    }
    source_reads::get_byte(rom, addr_to_rom_offset(mapping, bank, addr, &[])).copied()
}

/// `brk_rti` is sound only where the byte is a BRK and the native BRK vector
/// ($00:FFE6) is a bare RTI. Peer of recompiler/v2/brk_rti.py: same rule,
/// same wording, checked for every declared site whether decoded or not.
fn check_brk_rti_site(rom: &[u8], mapping: RomMapping, site: u32) -> Result<(), String> {
    let site = site & 0xFFFFFF;
    if rom_byte(rom, mapping, site >> 16, site & 0xFFFF) != Some(0x00) {
        return Err(format!("brk_rti at ${site:06X}: not a BRK in ROM"));
    }
    let vector = rom_u16(rom, vector_table_offset(rom) + 6).unwrap_or(0);
    if rom_byte(rom, mapping, 0, vector) != Some(0x40) {
        return Err(format!(
            "brk_rti at ${site:06X}: the native BRK vector ${vector:04X} is not a bare RTI"
        ));
    }
    Ok(())
}

fn expand_auto_vectors(cfgs: &mut [BankCfg], rom: &[u8]) {
    let Some(cfg) = cfgs
        .iter_mut()
        .find(|cfg| cfg.bank == 0 && cfg.auto_vectors)
    else {
        return;
    };
    let existing: HashSet<u32> = cfg
        .entries
        .iter()
        .map(|entry| entry.start & 0xFFFF)
        .collect();
    let vector_base = vector_table_offset(rom);
    let vectors = [
        ("I_RESET", rom_u16(rom, vector_base + 0x1C)),
        ("I_NMI", rom_u16(rom, vector_base + 0x0A)),
        ("I_IRQ", rom_u16(rom, vector_base + 0x0E)),
    ];
    for (name, pc) in vectors {
        let Some(pc) = pc else { continue };
        if pc == 0 || pc == 0xFFFF || existing.contains(&pc) {
            continue;
        }
        cfg.entries.push(BankEntry::new(Some(name.to_string()), pc));
    }
}

fn architectural_roots(rom: &[u8]) -> BTreeSet<VariantKey> {
    let mut roots = BTreeSet::new();
    let vector_base = vector_table_offset(rom);
    if let Some(pc) = rom_u16(rom, vector_base + 0x1C) {
        if pc != 0 && pc != 0xFFFF {
            roots.insert(VariantKey::new(pc, 1, 1));
        }
    }
    for offset in [vector_base + 0x0A, vector_base + 0x0E] {
        if let Some(pc) = rom_u16(rom, offset) {
            if pc != 0 && pc != 0xFFFF {
                for m in 0..=1 {
                    for x in 0..=1 {
                        roots.insert(VariantKey::new(pc, m, x));
                    }
                }
            }
        }
    }
    roots
}

fn load_inputs(cfg_dir: &Path, rom: &mut Vec<u8>, all_cfg_roots: bool) -> Result<Inputs, String> {
    let rom_image_size = rom.len();
    let mapping = detect_rom_mapping(rom);
    let mut paths: Vec<PathBuf> = fs::read_dir(cfg_dir)
        .map_err(|e| format!("{}: {e}", cfg_dir.display()))?
        .filter_map(|entry| entry.ok().map(|entry| entry.path()))
        .filter(|path| filename_bank(path).is_some())
        .collect();
    paths.sort();
    if paths.is_empty() {
        return Err(format!("no bank*.cfg under {}", cfg_dir.display()));
    }

    let mut cfgs = Vec::new();
    for path in paths {
        let bank = filename_bank(&path).unwrap();
        let mut cfg = load_bank_cfg(&path)?;
        cfg.bank = bank as i32;
        cfgs.push(cfg);
    }
    if mapping == RomMapping::HiRom {
        cfgs = snesrecomp_analyzer::hirom_cfg::expand(cfgs);
    }
    expand_auto_vectors(&mut cfgs, rom.as_slice());

    let mut roots = architectural_roots(rom.as_slice());
    let mut entries = HashMap::new();
    let mut sibling_entries: HashMap<u32, BTreeSet<u32>> = HashMap::new();
    let mut hle_entries: HashMap<u32, BTreeSet<u32>> = HashMap::new();
    let mut cfg_index = HashMap::new();
    let mut authority_bytes = HashMap::new();
    let mut authority_data = HashMap::new();
    let mut data_regions = Vec::new();
    let mut exclude_ranges = HashMap::new();
    let mut force_lle = BTreeSet::new();
    let mut indirect_dispatch = HashMap::new();
    let mut hle_dispatch = HashMap::new();
    let mut inline_skip = HashMap::new();
    let mut stack_args: HashMap<u32, u8> = HashMap::new();
    let mut terminal_jsr_sites = BTreeSet::new();
    let mut live_operand_sites = BTreeSet::new();
    let mut mod_hook_sites = BTreeSet::new();
    let mut mod_hook_target_sites = BTreeSet::new();
    let mut brk_rti_sites = BTreeSet::new();
    let mut declared_exit_modes = HashMap::new();
    let mut declared_exit_sets: HashMap<(u32, u8, u8), Vec<(u8, u8)>> = HashMap::new();

    for (index, cfg) in cfgs.iter().enumerate() {
        let bank = cfg.bank as u32 & 0xFF;
        cfg_index.insert(bank, index);
        sibling_entries.insert(bank, cfg.entries.iter().map(|e| e.start & 0xFFFF).collect());
        exclude_ranges.insert(bank, cfg.exclude_ranges.clone());
        if let Some(mirror) = mirror_bank(mapping, bank) {
            exclude_ranges
                .entry(mirror)
                .or_insert_with(|| cfg.exclude_ranges.clone());
        }
        for &pc24 in &cfg.force_lle {
            let pc24 = pc24 & 0xFFFFFF;
            force_lle.insert(pc24);
            if let Some(mirror) = mirror_pc24(mapping, pc24) {
                force_lle.insert(mirror);
            }
        }
        for (&start, raw) in &cfg.authority_insns {
            let mut banks = vec![bank];
            if start >= 0x8000 {
                if let Some(mirror) = mirror_bank(mapping, bank) {
                    banks.push(mirror);
                }
            }
            for mapped_bank in banks {
                for n in 0..raw.len() {
                    let pc = (mapped_bank << 16) | (start + n as u32);
                    let value = if n == 0 { raw.clone() } else { Vec::new() };
                    if authority_bytes.get(&pc).is_some_and(|old| old != &value) {
                        return Err(format!("overlapping instruction authority at {pc:06X}"));
                    }
                    authority_bytes.insert(pc, value);
                }
            }
        }
        for &(start, end) in &cfg.authority_data {
            let mut banks = vec![bank];
            if start >= 0x8000 {
                if let Some(mirror) = mirror_bank(mapping, bank) {
                    banks.push(mirror);
                }
            }
            for mapped_bank in banks {
                let mask = authority_data
                    .entry(mapped_bank)
                    .or_insert_with(|| vec![false; 0x10000]);
                mask[start as usize..end as usize].fill(true);
            }
        }
        for &(region_bank, start, end) in &cfg.data_regions {
            data_regions.push((region_bank & 0xFF, start & 0xFFFF, end));
            if let Some(mirror) = mirror_bank(mapping, region_bank) {
                data_regions.push((mirror, start & 0xFFFF, end));
            }
        }
        for entry in &cfg.entries {
            let pc24 = (bank << 16) | (entry.start & 0xFFFF);
            entries.entry(pc24).or_insert_with(|| entry.clone());
            if all_cfg_roots {
                roots.insert(VariantKey::new(pc24, entry.entry_m, entry.entry_x));
                if let Some(force_variants) = &entry.force_variants {
                    for &(m, x) in force_variants {
                        roots.insert(VariantKey::new(pc24, m, x));
                        if let Some(mirror_pc24) = mirror_pc24(mapping, pc24) {
                            roots.insert(VariantKey::new(mirror_pc24, m, x));
                        }
                    }
                }
            }
            if let Some(skip) = entry.inline_skip {
                inline_skip.insert(pc24, skip);
                if let Some(mirror) = mirror_pc24(mapping, pc24) {
                    inline_skip.insert(mirror, skip);
                }
            }
            if let Some(n) = entry.stack_args {
                stack_args.insert(pc24, n);
                if let Some(mirror) = mirror_pc24(mapping, pc24) {
                    stack_args.insert(mirror, n);
                }
            }
        }
        for &site_pc16 in &cfg.terminal_jsr {
            let site = (bank << 16) | (site_pc16 & 0xFFFF);
            terminal_jsr_sites.insert(site);
            if let Some(mirror) = mirror_pc24(mapping, site) {
                terminal_jsr_sites.insert(mirror);
            }
        }
        // Both contracts suppress lexical fall-through for fixed-point
        // analysis.  Python emission keeps their distinct stack semantics.
        for &site_pc16 in &cfg.noreturn_jsr {
            let site = (bank << 16) | (site_pc16 & 0xFFFF);
            terminal_jsr_sites.insert(site);
            if let Some(mirror) = mirror_pc24(mapping, site) {
                terminal_jsr_sites.insert(mirror);
            }
        }
        for &site_pc16 in cfg.live_operand.union(&cfg.mod_operand) {
            let site = (bank << 16) | (site_pc16 & 0xFFFF);
            live_operand_sites.insert(site);
            if let Some(mirror) = mirror_pc24(mapping, site) {
                live_operand_sites.insert(mirror);
            }
        }
        for &site_pc16 in cfg.mod_hook.keys() {
            let site = (bank << 16) | (site_pc16 & 0xFFFF);
            mod_hook_sites.insert(site);
            if let Some(mirror) = mirror_pc24(mapping, site) {
                mod_hook_sites.insert(mirror);
            }
        }
        for targets in cfg.mod_hook_target.values() {
            for &target_pc16 in targets {
                let site = (bank << 16) | (target_pc16 & 0xFFFF);
                mod_hook_target_sites.insert(site);
                if let Some(mirror) = mirror_pc24(mapping, site) {
                    mod_hook_target_sites.insert(mirror);
                }
            }
        }
        for &site_pc16 in &cfg.brk_rti {
            let site = (bank << 16) | (site_pc16 & 0xFFFF);
            check_brk_rti_site(rom, mapping, site)?;
            brk_rti_sites.insert(site);
            if let Some(mirror) = mirror_pc24(mapping, site) {
                brk_rti_sites.insert(mirror);
            }
        }
        for site in &cfg.indirect_dispatch {
            let pc24 = (bank << 16) | (site.site_pc16 & 0xFFFF);
            let value = IndirectDispatchSite {
                count: site.count,
                idx_reg: site.idx_reg,
                table_bases: site.table_bases.clone(),
                ptr_call: site.ptr_call,
                return_pc: site.return_pc,
                frame_size: site.frame_size,
                pointer_match: site.pointer_match,
                popped_call_frame: site.popped_call_frame,
                rts_stack: site.rts_stack,
                targets: site.targets.clone(),
            };
            indirect_dispatch.insert(pc24, value.clone());
            if let Some(mirror) = mirror_pc24(mapping, pc24) {
                indirect_dispatch.entry(mirror).or_insert(value);
            }
        }
        for (&site, name) in &cfg.hle_dispatch {
            hle_dispatch.insert(site & 0xFFFF, name.clone());
        }
        for &(exit_bank, pc, exit_m, exit_x) in &cfg.exit_mx_at {
            let target = ((exit_bank as u32) << 16) | (pc & 0xFFFF);
            for resolved in [Some(target), mirror_pc24(mapping, target)]
                .into_iter()
                .flatten()
            {
                for m in 0..=1 {
                    for x in 0..=1 {
                        declared_exit_modes.insert((resolved, m, x), (exit_m & 1, exit_x & 1));
                    }
                }
            }
        }
        for &(exit_bank, pc, m, x, exit_m, exit_x) in &cfg.exit_mx_at_per_variant {
            let target = ((exit_bank as u32) << 16) | (pc & 0xFFFF);
            for resolved in [Some(target), mirror_pc24(mapping, target)]
                .into_iter()
                .flatten()
            {
                declared_exit_modes.insert((resolved, m & 1, x & 1), (exit_m & 1, exit_x & 1));
            }
        }
        // Multi-exit callees. Kept out of `declared_exit_modes` deliberately:
        // that map is single-valued, and a set is not a stronger version of an
        // exact fact -- it is a different one. It seeds `active_sets`, which
        // the decoder forks the post-call continuation on.
        for (exit_bank, pc, m, x, exits) in &cfg.exit_mx_set {
            let target = ((*exit_bank as u32) << 16) | (pc & 0xFFFF);
            let modes: Vec<(u8, u8)> = exits.iter().map(|&(em, ex)| (em & 1, ex & 1)).collect();
            for resolved in [Some(target), mirror_pc24(mapping, target)]
                .into_iter()
                .flatten()
            {
                declared_exit_sets.insert((resolved, m & 1, x & 1), modes.clone());
            }
        }
        let mut bank_hle: BTreeSet<u32> = cfg.hle_func.keys().map(|pc| pc & 0xFFFF).collect();
        bank_hle.extend(cfg.hle_spc_upload.iter().map(|pc| pc & 0xFFFF));
        for decode_bank in [Some(bank), mirror_bank(mapping, bank)]
            .into_iter()
            .flatten()
        {
            hle_entries
                .entry(decode_bank)
                .or_default()
                .extend(bank_hle.iter().copied());
        }
        for pc in bank_hle {
            let target = (bank << 16) | (pc & 0xFFFF);
            for resolved in [Some(target), mirror_pc24(mapping, target)]
                .into_iter()
                .flatten()
            {
                for m in 0..=1 {
                    for x in 0..=1 {
                        declared_exit_modes
                            .entry((resolved, m, x))
                            .or_insert((m, x));
                    }
                }
            }
        }
    }

    // Reloc regions: any cfg `reloc` directives, plus a synthetic region per
    // `ram_routine` whose blob bytes are appended to the ROM image at a
    // $8000-aligned offset. Redirecting the WRAM entry to a plain LoROM
    // (synth_bank,$8000) target lets the standard offset-based decoder path
    // decode the blob unchanged; the WRAM entry is seeded as a root so its
    // body is materialized even though target_is_code keeps RAM non-code (so
    // callers route through the runtime-guarded dispatch, never a direct call).
    let mut reloc_regions: Vec<RelocRegion> = Vec::new();
    for cfg in &cfgs {
        reloc_regions.extend(cfg.reloc_regions.iter().copied());
    }
    let longjmp_slots: HashSet<u32> = cfgs
        .iter()
        .flat_map(|cfg| cfg.longjmp_slots.iter().copied())
        .collect();
    for cfg in &cfgs {
        for rr in &cfg.ram_routines {
            let ram_bank = (rr.pc24 >> 16) & 0xFF;
            let ram_addr = rr.pc24 & 0xFFFF;
            let aligned = (rom.len() + 0x7FFF) & !0x7FFFusize;
            rom.resize(aligned, 0);
            let synth_bank = (aligned / 0x8000) as u32;
            if synth_bank >= 0x80 {
                return Err(format!(
                    "ram_routine {:06X}: synthetic ROM bank ${synth_bank:02X} exceeds LoROM range",
                    rr.pc24
                ));
            }
            rom.extend_from_slice(&rr.bytes);
            // Guard pad (outside the reloc region) so a decoder tail over-read
            // near the terminator can't index past the ROM vec.
            rom.extend_from_slice(&[0u8; 8]);
            reloc_regions.push(RelocRegion::new(
                ram_bank,
                ram_addr,
                synth_bank,
                0x8000,
                rr.bytes.len() as u32,
            ));
            roots.insert(VariantKey::new(rr.pc24, rr.entry_m, rr.entry_x));
        }
    }

    Ok(Inputs {
        rom_image_size,
        cfgs,
        roots,
        entries,
        sibling_entries,
        hle_entries,
        cfg_index,
        authority_bytes,
        authority_data,
        longjmp_slots,
        data_regions,
        exclude_ranges,
        force_lle,
        indirect_dispatch,
        hle_dispatch,
        inline_skip,
        stack_args,
        terminal_jsr_sites,
        live_operand_sites,
        mod_hook_barrier: mod_hook_sites
            .union(&mod_hook_target_sites)
            .copied()
            .collect(),
        mod_hook_sites,
        mod_hook_target_sites,
        brk_rti_sites,
        declared_exit_modes,
        declared_exit_sets,
        reloc_regions,
    })
}

fn target_is_code(key: VariantKey, inputs: &Inputs, rom: &[u8], mapping: RomMapping) -> bool {
    if inputs.force_lle.contains(&key.pc24) {
        return false;
    }
    let bank = (key.pc24 >> 16) & 0xFF;
    let pc = key.pc24 & 0xFFFF;
    if !is_rom_address(mapping, bank, pc) {
        return false;
    }
    let offset = addr_to_rom_offset(mapping, bank, pc, &[]);
    if !source_reads::available(rom, offset + 1)
        || !source_reads::original_available(inputs.rom_image_size, offset + 1)
    {
        return false;
    }
    if inputs
        .data_regions
        .iter()
        .any(|&(b, start, end)| b == bank && start <= pc && pc < end)
    {
        return false;
    }
    !inputs
        .exclude_ranges
        .get(&bank)
        .into_iter()
        .flatten()
        .any(|&(start, end)| (start & 0xFFFF) <= pc && pc < (end & 0xFFFF))
}

fn target_key(site: u32, raw: u32, kind: Option<&str>, m: u8, x: u8) -> VariantKey {
    let pc24 = if kind == Some("long") || raw > 0xFFFF {
        raw
    } else {
        (site & 0xFF0000) | (raw & 0xFFFF)
    };
    VariantKey::new(pc24, m, x)
}

fn dispatch_target_key(
    decoded: &snesrecomp_analyzer::decoder::DecodedInsn,
    raw: u32,
) -> VariantKey {
    let insn = &decoded.insn;
    // The decoded PHA tail dispatcher consumes PHA; SEP #$30; RTS as one
    // transfer. Its handlers receive the post-SEP widths, not PHA's widths.
    let (m, x) = if insn.mnem == "PHA" && insn.dispatch_terminal {
        (1, 1)
    } else {
        (insn.m_flag, insn.x_flag)
    };
    target_key(insn.addr, raw, insn.dispatch_kind.as_deref(), m, x)
}

fn has_truncated_call_continuation(graph: &FunctionDecodeGraph) -> bool {
    graph.insns().iter().any(|decoded| {
        // An inline jump-table helper consumes its call frame and tail-
        // dispatches to these decoded destinations. Its following bytes are
        // pointer data, not a missing returning-call continuation. Returning
        // dispatches and unresolved/empty tables retain the ordinary check.
        let tail_dispatch = decoded
            .insn
            .dispatch_entries
            .as_ref()
            .is_some_and(|entries| entries.iter().any(|&target| target != 0))
            && matches!(
                decoded.insn.dispatch_kind.as_deref(),
                Some("short" | "long")
            )
            && !decoded.insn.dispatch_call
            && !decoded.insn.dispatch_local_goto;
        matches!(decoded.insn.mnem, "JSR" | "JSL")
            && !decoded.insn.terminal_jsr
            && !tail_dispatch
            && decoded.successors.is_empty()
    })
}

fn summarize(
    key: VariantKey,
    graph: &FunctionDecodeGraph,
    inputs: &Inputs,
    rom: &[u8],
    mapping: RomMapping,
    poisoned: &HashSet<(u32, u8, u8)>,
    unstable: bool,
) -> NodeSummary {
    let mut edges = BTreeSet::new();
    let mut reasons = BTreeSet::new();
    let mut pcs = Vec::new();
    let mut insns = Vec::with_capacity(graph.len());
    let mut poison_reasons = BTreeSet::new();

    for decoded in graph.insns() {
        let insn = &decoded.insn;
        let site = insn.addr & 0xFFFFFF;
        pcs.push(site);
        insns.push((
            site,
            insn.length,
            (decoded.key.m & 1) << 1 | (decoded.key.x & 1),
        ));
        // COP tiers to the interpreter (see lowering::_h_cop) and is M/X-
        // transparent, so it is a modelled call, not poison. BRK is not.
        if insn.mnem == "BRK"
            && !graph.data_region_exec_pcs.contains(&site)
            && !inputs.brk_rti_sites.contains(&site)
        {
            poison_reasons.insert(format!("{}_at_{site:06X}", insn.mnem.to_ascii_lowercase()));
        }
        if let Some(entries) = &insn.dispatch_entries {
            if !insn.dispatch_local_goto {
                for &raw in entries {
                    if raw == 0 {
                        continue;
                    }
                    let target = dispatch_target_key(decoded, raw);
                    let resolution = if target_is_code(target, inputs, rom, mapping) {
                        "aot_exact"
                    } else {
                        "lle_exact"
                    };
                    edges.insert(DemandEdge {
                        site_pc24: site,
                        kind: "static_dispatch",
                        resolution,
                        target: Some(target),
                        detail: String::new(),
                    });
                }
            }
            continue;
        }
        let direct = if insn.mnem == "JSL" {
            Some((
                "direct_call",
                VariantKey::new(insn.operand, insn.m_flag, insn.x_flag),
            ))
        } else if insn.mnem == "JSR" && insn.mode != Mode::IndirX {
            Some((
                "direct_call",
                VariantKey::new(
                    (site & 0xFF0000) | (insn.operand & 0xFFFF),
                    insn.m_flag,
                    insn.x_flag,
                ),
            ))
        } else if insn.mnem == "JMP" && insn.length == 4 {
            Some((
                "direct_tail_call",
                VariantKey::new(insn.operand, insn.m_flag, insn.x_flag),
            ))
        } else {
            None
        };
        if let Some((kind, target)) = direct {
            let resolution = if target_is_code(target, inputs, rom, mapping) {
                "aot_exact"
            } else {
                "lle_exact"
            };
            edges.insert(DemandEdge {
                site_pc24: site,
                kind,
                resolution,
                target: Some(target),
                detail: String::new(),
            });
        }
        if matches!(insn.mnem, "JMP" | "BRA" | "BRL") && insn.length != 4 {
            for successor in &decoded.successors {
                if graph.contains(successor) {
                    continue;
                }
                let target = VariantKey::new(successor.pc, successor.m, successor.x);
                let resolution = if target_is_code(target, inputs, rom, mapping) {
                    "aot_exact"
                } else {
                    "lle_exact"
                };
                edges.insert(DemandEdge {
                    site_pc24: site,
                    kind: "direct_tail_call",
                    resolution,
                    target: Some(target),
                    detail: String::new(),
                });
            }
        }
        if insn.dispatch_runtime {
            edges.insert(DemandEdge {
                site_pc24: site,
                kind: "dynamic_dispatch",
                resolution: "lle_dynamic",
                target: None,
                detail: format!("table_base={:04X}", insn.operand & 0xFFFF),
            });
        }
    }

    for &(site, ref target_key) in &graph.boundary_exits {
        let target = VariantKey::new(target_key.pc, target_key.m, target_key.x);
        let resolution = if target_is_code(target, inputs, rom, mapping) {
            "aot_exact"
        } else {
            "lle_exact"
        };
        edges.insert(DemandEdge {
            site_pc24: site & 0xFFFFFF,
            kind: "direct_tail_call",
            resolution,
            target: Some(target),
            detail: "declared_boundary".to_string(),
        });
    }

    for item in &graph.unresolved_indirects {
        edges.insert(DemandEdge {
            site_pc24: item.site_pc24,
            kind: "unresolved_indirect",
            resolution: "lle_dynamic",
            target: None,
            detail: format!(
                "{}:mode={}:operand={:06X}",
                item.mnem,
                item.mode.index(),
                item.operand
            ),
        });
    }
    for item in &graph.suppressed_indirect_calls {
        edges.insert(DemandEdge {
            site_pc24: item.site_pc24,
            kind: "suppressed_indirect_call",
            resolution: "lle_dynamic",
            target: None,
            detail: format!("table_base={:04X}", item.table_base),
        });
    }

    if graph.authority_conflict {
        reasons.extend([
            "authority_conflict".to_string(),
            "structural_poison".to_string(),
        ]);
        let mut sites = graph.authority_conflict_sites.clone();
        sites.sort_unstable();
        sites.dedup();
        for (site, m, x, pred) in sites.into_iter().take(4) {
            reasons.insert(if pred < 0 {
                format!("authority_conflict_at_{site:06X}_m{m}x{x}_entry")
            } else {
                format!(
                    "authority_conflict_at_{site:06X}_m{m}x{x}_from_{:04X}",
                    pred & 0xFFFF
                )
            });
        }
    }
    if graph.is_empty() {
        reasons.extend(["empty_decode".to_string(), "structural_poison".to_string()]);
    }
    if !poison_reasons.is_empty() {
        reasons.insert("structural_poison".to_string());
        reasons.extend(poison_reasons);
    }
    if !graph.unresolved_indirects.is_empty() {
        reasons.insert("has_lle_indirect_edge".to_string());
    }
    if !graph.suppressed_indirect_calls.is_empty() {
        reasons.insert("has_lle_suppressed_call_edge".to_string());
    }
    let unknown: Vec<_> = graph
        .unknown_callee_exit_sites
        .iter()
        .copied()
        .filter(|&(_, target, m, x)| {
            !poisoned.contains(&(target, m, x))
                && mirror_pc24(mapping, target)
                    .map(|p| !poisoned.contains(&(p, m, x)))
                    .unwrap_or(true)
        })
        .collect();
    if !unknown.is_empty() {
        reasons.insert("unproven_callee_exit".to_string());
        for (site, target, m, x) in unknown {
            reasons.insert(format!(
                "unproven_call_at_{site:06X}_to_{target:06X}_m{m}x{x}"
            ));
        }
    }
    if unstable {
        reasons.insert("unstable_exit_fact".to_string());
    }
    if has_truncated_call_continuation(graph) {
        reasons.insert("truncated_call_continuation".to_string());
    }

    let disposition = if reasons.contains("structural_poison")
        || reasons.contains("unproven_callee_exit")
        || reasons.contains("unstable_exit_fact")
        || reasons.contains("truncated_call_continuation")
    {
        "lle_only"
    } else {
        "aot_eligible"
    };
    let demands = if reasons.contains("structural_poison") {
        Vec::new()
    } else {
        edges.into_iter().collect()
    };
    NodeSummary {
        key,
        disposition,
        instruction_count: graph.len(),
        min_pc24: pcs.iter().copied().min().unwrap_or(key.pc24),
        max_pc24: pcs.iter().copied().max().unwrap_or(key.pc24),
        demands,
        reasons: reasons.into_iter().collect(),
        insns: Arc::new(insns),
    }
}

fn discover_helpers(
    graph: &FunctionDecodeGraph,
    rom: &[u8],
    mapping: RomMapping,
    known: &HashMap<u32, String>,
    barrier: &BTreeSet<u32>,
) -> HashMap<u32, String> {
    let mut result = HashMap::new();
    for decoded in graph.insns() {
        let insn = &decoded.insn;
        if !(insn.mnem == "JSL" || (insn.mnem == "JMP" && insn.length == 4)) {
            continue;
        }
        let target = insn.operand & 0xFFFFFF;
        if known.contains_key(&target) || result.contains_key(&target) {
            continue;
        }
        if let Some(kind) = classify_dispatch_helper_with_barrier(
            rom,
            mapping,
            (target >> 16) & 0xFF,
            target & 0xFFFF,
            Some(barrier),
        ) {
            result.insert(target, kind.to_string());
        }
    }
    result
}

fn discover_inline_args(
    graph: &FunctionDecodeGraph,
    rom: &[u8],
    mapping: RomMapping,
    known: &HashMap<u32, i32>,
    probed: &mut HashSet<u32>,
    barrier: &BTreeSet<u32>,
) -> HashMap<u32, i32> {
    let mut result = HashMap::new();
    for decoded in graph.insns() {
        let insn = &decoded.insn;
        let bank = (insn.addr >> 16) & 0xFF;
        let target = if insn.mnem == "JSL" {
            insn.operand & 0xFFFFFF
        } else if insn.mnem == "JSR" && insn.length == 3 {
            (bank << 16) | (insn.operand & 0xFFFF)
        } else {
            continue;
        };
        if known.contains_key(&target) || result.contains_key(&target) || !probed.insert(target) {
            continue;
        }
        let mut counts = BTreeSet::new();
        let mut probe_count = 0;
        for (m, x) in [(0, 0), (0, 1), (1, 0), (1, 1)] {
            if let Some(count) = detect_inline_arg_bytes_with_barrier(
                rom,
                mapping,
                (target >> 16) & 0xFF,
                target & 0xFFFF,
                m,
                x,
                Some(barrier),
            ) {
                if count != 0 {
                    counts.insert(count);
                    probe_count += 1;
                }
            }
        }
        if probe_count == 4 && counts.len() == 1 {
            result.insert(target, i32::from(*counts.first().unwrap()));
        }
    }
    result
}

type ExitDependency = (u32, u8, u8);
type ExitAssumption = (ExitDependency, u8, u8);

#[derive(Debug, Clone, Default, PartialEq, Eq)]
struct ExitEquation {
    local_modes: BTreeSet<(u8, u8)>,
    dependencies: BTreeSet<ExitDependency>,
    assumptions: BTreeSet<ExitAssumption>,
    // A call whose proven empty exit set pruned its continuation. Unlike a
    // tail dependency, its modes must not become the caller's exit modes.
    noreturn_requirements: BTreeSet<ExitDependency>,
    // Probe equations only: each unproven call the probe decoded through,
    // with the exit widths it continued with (those discovered so far). The
    // equation holds only if the callee's solved exits are exactly this set.
    partial_calls: BTreeMap<ExitDependency, BTreeSet<(u8, u8)>>,
}

fn truncated_noreturn_requirements(graph: &FunctionDecodeGraph) -> BTreeSet<ExitDependency> {
    graph
        .insns()
        .iter()
        .filter_map(|decoded| {
            let ins = &decoded.insn;
            if !matches!(ins.mnem, "JSR" | "JSL")
                || ins.terminal_jsr
                || !decoded.successors.is_empty()
                || ins.dispatch_entries.is_some()
                || ins.mode == Mode::IndirX
                || graph
                    .unknown_callee_exit_sites
                    .iter()
                    .any(|&(site, _, _, _)| site == ins.addr)
            {
                return None;
            }
            let target = if ins.mnem == "JSR" {
                (ins.addr & 0xFF0000) | (ins.operand & 0xFFFF)
            } else {
                ins.operand & 0xFFFFFF
            };
            Some((target, ins.m_flag & 1, ins.x_flag & 1))
        })
        .collect()
}

fn equation_target(
    mapping: RomMapping,
    dependency: ExitDependency,
    tuple_to_key: &HashMap<ExitDependency, VariantKey>,
) -> Option<VariantKey> {
    tuple_to_key.get(&dependency).copied().or_else(|| {
        mirror_pc24(mapping, dependency.0).and_then(|pc24| {
            tuple_to_key
                .get(&(pc24, dependency.1, dependency.2))
                .copied()
        })
    })
}

fn known_equation_modes(
    mapping: RomMapping,
    dependency: ExitDependency,
    exact: &HashMap<ExitDependency, (u8, u8)>,
    sets: &HashMap<ExitDependency, Vec<(u8, u8)>>,
    tuple_to_key: &HashMap<ExitDependency, VariantKey>,
    solved: &BTreeMap<VariantKey, BTreeSet<(u8, u8)>>,
) -> Option<BTreeSet<(u8, u8)>> {
    let mirror = mirror_pc24(mapping, dependency.0).map(|pc24| (pc24, dependency.1, dependency.2));
    if let Some(&(m, x)) = exact
        .get(&dependency)
        .or_else(|| mirror.and_then(|key| exact.get(&key)))
    {
        return Some(BTreeSet::from([(m & 1, x & 1)]));
    }
    if let Some(modes) = sets
        .get(&dependency)
        .or_else(|| mirror.and_then(|key| sets.get(&key)))
    {
        return Some(modes.iter().map(|&(m, x)| (m & 1, x & 1)).collect());
    }
    equation_target(mapping, dependency, tuple_to_key)
        .and_then(|target| solved.get(&target).cloned())
}

fn solve_exit_equation_sccs(
    mapping: RomMapping,
    equations: &BTreeMap<VariantKey, ExitEquation>,
    exact: &HashMap<ExitDependency, (u8, u8)>,
    sets: &HashMap<ExitDependency, Vec<(u8, u8)>>,
) -> BTreeMap<VariantKey, BTreeSet<(u8, u8)>> {
    solve_exit_equation_sccs_with_candidates(mapping, equations, exact, sets).0
}

type ExitSolutions = BTreeMap<VariantKey, BTreeSet<(u8, u8)>>;

/// As `solve_exit_equation_sccs`, plus the fixpoint values of every closed
/// component whose assumptions failed. Those values are not facts: a
/// caller's continuation was decoded under a wrong guess about a callee's
/// exit width. The analyzer feeds the single-width ones back as next
/// round's probe hints, so the next decode guesses better and is checked
/// again.
fn solve_exit_equation_sccs_with_candidates(
    mapping: RomMapping,
    equations: &BTreeMap<VariantKey, ExitEquation>,
    exact: &HashMap<ExitDependency, (u8, u8)>,
    sets: &HashMap<ExitDependency, Vec<(u8, u8)>>,
) -> (ExitSolutions, ExitSolutions) {
    let mut candidates: ExitSolutions = BTreeMap::new();
    if equations.is_empty() {
        return (BTreeMap::new(), candidates);
    }

    let mut tuple_to_key: HashMap<ExitDependency, VariantKey> = equations
        .keys()
        .map(|&key| ((key.pc24, key.m, key.x), key))
        .collect();
    for &key in equations.keys() {
        if let Some(mirror) = mirror_pc24(mapping, key.pc24) {
            tuple_to_key.entry((mirror, key.m, key.x)).or_insert(key);
        }
    }

    let mut adjacency: BTreeMap<VariantKey, BTreeSet<VariantKey>> = equations
        .keys()
        .map(|&key| (key, BTreeSet::new()))
        .collect();
    let mut mode_adjacency = adjacency.clone();
    for (&key, equation) in equations {
        for &dependency in &equation.dependencies {
            if let Some(target) = equation_target(mapping, dependency, &tuple_to_key) {
                adjacency.get_mut(&key).unwrap().insert(target);
                mode_adjacency.get_mut(&key).unwrap().insert(target);
            }
        }
        for &(dependency, _, _) in &equation.assumptions {
            if let Some(target) = equation_target(mapping, dependency, &tuple_to_key) {
                adjacency.get_mut(&key).unwrap().insert(target);
            }
        }
        for &dependency in equation
            .noreturn_requirements
            .iter()
            .chain(equation.partial_calls.keys())
        {
            if let Some(target) = equation_target(mapping, dependency, &tuple_to_key) {
                adjacency.get_mut(&key).unwrap().insert(target);
            }
        }
    }

    struct Tarjan<'a> {
        adjacency: &'a BTreeMap<VariantKey, BTreeSet<VariantKey>>,
        next_index: usize,
        indices: HashMap<VariantKey, usize>,
        lowlinks: HashMap<VariantKey, usize>,
        stack: Vec<VariantKey>,
        on_stack: HashSet<VariantKey>,
        components: Vec<BTreeSet<VariantKey>>,
    }
    impl Tarjan<'_> {
        fn visit(&mut self, node: VariantKey) {
            let node_index = self.next_index;
            self.next_index += 1;
            self.indices.insert(node, node_index);
            self.lowlinks.insert(node, node_index);
            self.stack.push(node);
            self.on_stack.insert(node);
            let targets: Vec<_> = self.adjacency[&node].iter().copied().collect();
            for target in targets {
                if !self.indices.contains_key(&target) {
                    self.visit(target);
                    let low = self.lowlinks[&node].min(self.lowlinks[&target]);
                    self.lowlinks.insert(node, low);
                } else if self.on_stack.contains(&target) {
                    let low = self.lowlinks[&node].min(self.indices[&target]);
                    self.lowlinks.insert(node, low);
                }
            }
            if self.lowlinks[&node] != self.indices[&node] {
                return;
            }
            let mut component = BTreeSet::new();
            loop {
                let item = self.stack.pop().unwrap();
                self.on_stack.remove(&item);
                component.insert(item);
                if item == node {
                    break;
                }
            }
            self.components.push(component);
        }
    }
    let mut tarjan = Tarjan {
        adjacency: &adjacency,
        next_index: 0,
        indices: HashMap::new(),
        lowlinks: HashMap::new(),
        stack: Vec::new(),
        on_stack: HashSet::new(),
        components: Vec::new(),
    };
    for &key in equations.keys() {
        if !tarjan.indices.contains_key(&key) {
            tarjan.visit(key);
        }
    }

    let mut solved: BTreeMap<VariantKey, BTreeSet<(u8, u8)>> = BTreeMap::new();
    let mut pending = tarjan.components;
    loop {
        let mut next_pending = Vec::new();
        let mut progressed = false;
        for component in pending {
            let mut values: BTreeMap<_, _> = component
                .iter()
                .map(|&key| (key, equations[&key].local_modes.clone()))
                .collect();
            let mut external: BTreeMap<_, BTreeSet<_>> = component
                .iter()
                .map(|&key| (key, BTreeSet::new()))
                .collect();
            let mut complete = true;
            for &key in &component {
                for &dependency in &equations[&key].dependencies {
                    if equation_target(mapping, dependency, &tuple_to_key)
                        .is_some_and(|target| component.contains(&target))
                    {
                        continue;
                    }
                    let Some(modes) = known_equation_modes(
                        mapping,
                        dependency,
                        exact,
                        sets,
                        &tuple_to_key,
                        &solved,
                    ) else {
                        complete = false;
                        break;
                    };
                    external.get_mut(&key).unwrap().extend(modes);
                }
                if !complete {
                    break;
                }
                for dependency in equations[&key]
                    .assumptions
                    .iter()
                    .map(|&(dep, _, _)| dep)
                    .chain(equations[&key].noreturn_requirements.iter().copied())
                    .chain(equations[&key].partial_calls.keys().copied())
                {
                    if equation_target(mapping, dependency, &tuple_to_key)
                        .is_some_and(|target| component.contains(&target))
                    {
                        continue;
                    }
                    if known_equation_modes(
                        mapping,
                        dependency,
                        exact,
                        sets,
                        &tuple_to_key,
                        &solved,
                    )
                    .is_none()
                    {
                        complete = false;
                        break;
                    }
                }
                if !complete {
                    break;
                }
            }
            if !complete {
                next_pending.push(component);
                continue;
            }
            for (&key, modes) in &external {
                values.get_mut(&key).unwrap().extend(modes.iter().copied());
            }
            loop {
                let mut changed = false;
                for &key in &component {
                    let targets: Vec<_> = mode_adjacency[&key]
                        .intersection(&component)
                        .copied()
                        .collect();
                    for target in targets {
                        let target_modes = values[&target].clone();
                        let before = values[&key].len();
                        values.get_mut(&key).unwrap().extend(target_modes);
                        changed |= values[&key].len() != before;
                    }
                }
                if !changed {
                    break;
                }
            }
            let assumptions_hold = component.iter().all(|key| {
                equations[key]
                    .assumptions
                    .iter()
                    .all(|&(dependency, m, x)| {
                        let modes = equation_target(mapping, dependency, &tuple_to_key)
                            .filter(|target| component.contains(target))
                            .and_then(|target| values.get(&target).cloned())
                            .or_else(|| {
                                known_equation_modes(
                                    mapping,
                                    dependency,
                                    exact,
                                    sets,
                                    &tuple_to_key,
                                    &solved,
                                )
                            });
                        modes.is_some_and(|modes| {
                            // A proven non-returning call cannot violate a
                            // preservation assumption about its continuation.
                            modes.is_empty() || modes == BTreeSet::from([(m & 1, x & 1)])
                        })
                    })
            });
            let noreturn_requirements_hold = component.iter().all(|key| {
                equations[key]
                    .noreturn_requirements
                    .iter()
                    .all(|&dependency| {
                        equation_target(mapping, dependency, &tuple_to_key)
                            .filter(|target| component.contains(target))
                            .and_then(|target| values.get(&target).cloned())
                            .or_else(|| {
                                known_equation_modes(
                                    mapping,
                                    dependency,
                                    exact,
                                    sets,
                                    &tuple_to_key,
                                    &solved,
                                )
                            })
                            .is_some_and(|modes| modes.is_empty())
                    })
            });
            let partial_calls_hold = component.iter().all(|key| {
                equations[key]
                    .partial_calls
                    .iter()
                    .all(|(&dependency, used)| {
                        equation_target(mapping, dependency, &tuple_to_key)
                            .filter(|target| component.contains(target))
                            .and_then(|target| values.get(&target).cloned())
                            .or_else(|| {
                                known_equation_modes(
                                    mapping,
                                    dependency,
                                    exact,
                                    sets,
                                    &tuple_to_key,
                                    &solved,
                                )
                            })
                            .is_some_and(|modes| &modes == used)
                    })
            });
            if !assumptions_hold || !noreturn_requirements_hold || !partial_calls_hold {
                candidates.extend(values);
                continue;
            }
            solved.extend(values);
            progressed = true;
        }
        pending = next_pending;
        if !progressed {
            break;
        }
    }
    // Components still open have an external exit nobody knows yet. Their
    // fixpoint over what is known is still the best guess for a hint.
    //
    // A discovered exit must be a real exit (RHS95 summary edges are valid
    // paths). An equation carrying the unproven-nonlocal-return sentinel has
    // RTS/RTLs that may pop someone else's frame, so its local modes are not
    // known to be exits of this variant; nor are the modes of anything that
    // inherits them through a mode-flow dependency. Those keys get no
    // candidate: callers wait for a proven fact instead of decoding on a
    // width that may belong to a different frame.
    let mut nonlocal_tainted: BTreeSet<VariantKey> = equations
        .iter()
        .filter(|(_, equation)| equation.dependencies.contains(&NONLOCAL_RETURN_DEPENDENCY))
        .map(|(&key, _)| key)
        .collect();
    loop {
        let before = nonlocal_tainted.len();
        for (&key, equation) in equations {
            if nonlocal_tainted.contains(&key) {
                continue;
            }
            if equation.dependencies.iter().any(|&dependency| {
                equation_target(mapping, dependency, &tuple_to_key)
                    .is_some_and(|target| nonlocal_tainted.contains(&target))
            }) {
                nonlocal_tainted.insert(key);
            }
        }
        if nonlocal_tainted.len() == before {
            break;
        }
    }
    for component in pending {
        let mut values: BTreeMap<_, BTreeSet<(u8, u8)>> = component
            .iter()
            .map(|&key| (key, equations[&key].local_modes.clone()))
            .collect();
        for &key in &component {
            for &dependency in &equations[&key].dependencies {
                if let Some(modes) =
                    known_equation_modes(mapping, dependency, exact, sets, &tuple_to_key, &solved)
                {
                    values.get_mut(&key).unwrap().extend(modes);
                }
            }
        }
        loop {
            let mut changed = false;
            for &key in &component {
                let targets: Vec<_> = mode_adjacency[&key]
                    .intersection(&component)
                    .copied()
                    .collect();
                for target in targets {
                    let target_modes = values[&target].clone();
                    let before = values[&key].len();
                    values.get_mut(&key).unwrap().extend(target_modes);
                    changed |= values[&key].len() != before;
                }
            }
            if !changed {
                break;
            }
        }
        candidates.extend(
            values
                .into_iter()
                .filter(|(key, _)| !nonlocal_tainted.contains(key)),
        );
    }
    (solved, candidates)
}

#[cfg(test)]
fn analyze(
    inputs: &Inputs,
    rom: &[u8],
    max_insns: usize,
    max_nodes: usize,
) -> Result<
    (
        BTreeMap<VariantKey, NodeSummary>,
        HashMap<(u32, u8, u8), (u8, u8)>,
        HashMap<(u32, u8, u8), Vec<(u8, u8)>>,
        HashMap<u32, String>,
        HashMap<u32, i32>,
    ),
    String,
> {
    analyze_certified(inputs, rom, max_insns, max_nodes, None)
}

fn analyze_certified(
    inputs: &Inputs,
    rom: &[u8],
    max_insns: usize,
    max_nodes: usize,
    certificate_path: Option<&Path>,
) -> Result<
    (
        BTreeMap<VariantKey, NodeSummary>,
        HashMap<(u32, u8, u8), (u8, u8)>,
        HashMap<(u32, u8, u8), Vec<(u8, u8)>>,
        HashMap<u32, String>,
        HashMap<u32, i32>,
    ),
    String,
> {
    let mapping = detect_rom_mapping(rom);
    let mut active_exact = inputs.declared_exit_modes.clone();
    let mut active_sets: HashMap<(u32, u8, u8), Vec<(u8, u8)>> = inputs.declared_exit_sets.clone();
    let mut unstable_exact = HashSet::new();
    let mut unstable_sets = HashSet::new();
    let mut poisoned = HashSet::new();
    let mut helpers: HashMap<u32, String> = HashMap::new();
    let mut inline_args = inputs.inline_skip.clone();
    let mut inline_arg_probes = HashSet::new();
    let mut cache = DecodeCache::new();
    let mut summary_cache: HashMap<
        VariantKey,
        (
            Arc<FunctionDecodeGraph>,
            Vec<(u32, u32, u8, u8)>,
            bool,
            NodeSummary,
        ),
    > = HashMap::new();
    // SNESRECOMP_NATIVE_ROUND_LOG: file path; when set, one JSON line of per-round analysis counts (nodes, poisoned, helpers, changes) is written there.
    let mut round_log = std::env::var("SNESRECOMP_NATIVE_ROUND_LOG")
        .ok()
        .map(|path| fs::File::create(path).expect("create analysis round log"));
    // Exit widths discovered so far for variants whose exit is not proven
    // yet (see DecodeEnv::callee_exit_discovered). They only grow, and there
    // are four widths, so they settle. Never facts: the solver checks every
    // one a probe used.
    let mut exit_discovered: HashMap<(u32, u8, u8), Vec<(u8, u8)>> = HashMap::new();
    for _round in 1..=128 {
        let mut pending = inputs.roots.clone();
        let mut nodes = BTreeMap::new();
        let mut round_exact = BTreeMap::new();
        let mut round_sets = BTreeMap::new();
        let mut round_equations = BTreeMap::new();
        let before_poisoned = poisoned.clone();
        let before_helpers = helpers.clone();
        let before_inline_args = inline_args.clone();

        while let Some(key) = pending.pop_first() {
            if nodes.contains_key(&key) {
                continue;
            }
            if nodes.len() >= max_nodes {
                return Err(format!("program analysis exceeded max_nodes={max_nodes}"));
            }
            let bank = (key.pc24 >> 16) & 0xFF;
            let pc = key.pc24 & 0xFFFF;
            let mirror = mirror_bank(mapping, bank);
            let cfg = inputs
                .cfg_index
                .get(&bank)
                .or_else(|| mirror.and_then(|m| inputs.cfg_index.get(&m)))
                .map(|&i| &inputs.cfgs[i]);
            let entry = inputs
                .entries
                .get(&key.pc24)
                .or_else(|| mirror_pc24(mapping, key.pc24).and_then(|p| inputs.entries.get(&p)));
            let end = entry.and_then(|entry| entry.end);
            let mut siblings = inputs
                .sibling_entries
                .get(&bank)
                .or_else(|| mirror.and_then(|m| inputs.sibling_entries.get(&m)))
                .cloned()
                .unwrap_or_default();
            siblings.remove(&pc);
            let hle_pcs = inputs
                .hle_entries
                .get(&bank)
                .or_else(|| mirror.and_then(|m| inputs.hle_entries.get(&m)));
            let inline_loops = cfg.map(|cfg| &cfg.inline_dispatch_loops);
            let env = DecodeEnv {
                rom_mapping: mapping,
                rom_image_size: Some(inputs.rom_image_size),
                max_insns: Some(max_insns),
                dispatch_helpers: Some(&helpers),
                indirect_dispatch: Some(&inputs.indirect_dispatch),
                hle_dispatch: Some(&inputs.hle_dispatch),
                authority_bytes: Some(&inputs.authority_bytes),
                authority_data: Some(&inputs.authority_data),
                longjmp_slots: Some(&inputs.longjmp_slots),
                data_regions: Some(&inputs.data_regions),
                callee_exit_mx: Some(&active_exact),
                callee_exit_mx_modes: Some(&active_sets),
                sibling_entry_pcs: Some(&siblings),
                hle_entry_pcs: hle_pcs,
                callee_inline_skip: Some(&inline_args),
                callee_stack_args: Some(&inputs.stack_args),
                inline_dispatch_loop_pcs: inline_loops,
                terminal_jsr_sites: Some(&inputs.terminal_jsr_sites),
                live_operand_sites: Some(&inputs.live_operand_sites),
                mod_hook_sites: Some(&inputs.mod_hook_sites),
                mod_hook_target_sites: Some(&inputs.mod_hook_target_sites),
                brk_rti_sites: Some(&inputs.brk_rti_sites),
                global_inline_skip: Some(&inline_args),
                stop_on_unknown_callee_exit: true,
                reloc_regions: Some(&inputs.reloc_regions),
                ..Default::default()
            };
            let decoded = catch_unwind(AssertUnwindSafe(|| {
                cache.get_or_decode_local(rom, bank, pc, key.m, key.x, end, &env)
            }));
            let Ok(mut graph) = decoded else {
                nodes.insert(
                    key,
                    NodeSummary {
                        key,
                        disposition: "lle_only",
                        instruction_count: 0,
                        min_pc24: key.pc24,
                        max_pc24: key.pc24,
                        demands: Vec::new(),
                        reasons: vec!["decode_budget_exhausted".to_string()],
                        insns: Arc::new(Vec::new()),
                    },
                );
                continue;
            };
            // A directly self-recursive function cannot obtain its own exit
            // fact from the outer rounds.  Bootstrap the SCC locally from
            // concrete non-recursive return paths; the M/X lattice has only
            // four elements, so six iterations is a conservative bound.
            let self_keys: HashSet<(u32, u8, u8)> = [
                Some((key.pc24, key.m, key.x)),
                mirror_pc24(mapping, key.pc24).map(|pc24| (pc24, key.m, key.x)),
            ]
            .into_iter()
            .flatten()
            .collect();
            if !graph.unknown_callee_exit_sites.is_empty()
                && graph
                    .unknown_callee_exit_sites
                    .iter()
                    .all(|&(_, target, m, x)| self_keys.contains(&(target, m, x)))
            {
                let mut overlay_exact = active_exact.clone();
                let mut overlay_sets = active_sets.clone();
                let mut previous: Option<Vec<(u8, u8)>> = None;
                for _ in 0..6 {
                    let Some(mut modes) = analyze_function_exit_mx_modes_with_sets(
                        &graph,
                        Some(&overlay_exact),
                        Some(&overlay_sets),
                    ) else {
                        break;
                    };
                    modes.sort();
                    modes.dedup();
                    if previous.as_ref() == Some(&modes) {
                        break;
                    }
                    previous = Some(modes.clone());
                    for self_key in &self_keys {
                        overlay_exact.remove(self_key);
                        overlay_sets.remove(self_key);
                        if modes.len() == 1 {
                            overlay_exact.insert(*self_key, modes[0]);
                        } else {
                            overlay_sets.insert(*self_key, modes.clone());
                        }
                    }
                    let self_env = DecodeEnv {
                        callee_exit_mx: Some(&overlay_exact),
                        callee_exit_mx_modes: Some(&overlay_sets),
                        ..env.clone()
                    };
                    let candidate = catch_unwind(AssertUnwindSafe(|| {
                        decode_function(rom, bank, pc, key.m, key.x, end, &self_env)
                    }));
                    let Ok(candidate) = candidate else {
                        break;
                    };
                    if candidate
                        .unknown_callee_exit_sites
                        .iter()
                        .any(|&(_, target, m, x)| !self_keys.contains(&(target, m, x)))
                    {
                        break;
                    }
                    graph = Arc::new(candidate);
                }
            }
            let additions =
                discover_helpers(&graph, rom, mapping, &helpers, &inputs.mod_hook_barrier);
            if !additions.is_empty() {
                helpers.extend(additions);
                cache = DecodeCache::new();
                summary_cache.clear();
                pending.insert(key);
                continue;
            }
            let inline_additions = discover_inline_args(
                &graph,
                rom,
                mapping,
                &inline_args,
                &mut inline_arg_probes,
                &inputs.mod_hook_barrier,
            );
            if !inline_additions.is_empty() {
                inline_args.extend(inline_additions);
                cache = DecodeCache::new();
                summary_cache.clear();
                pending.insert(key);
                continue;
            }
            let unstable = unstable_exact.contains(&(key.pc24, key.m, key.x));
            let relevant_unknown: Vec<_> = graph
                .unknown_callee_exit_sites
                .iter()
                .copied()
                .filter(|&(_, target, m, x)| {
                    !poisoned.contains(&(target, m, x))
                        && mirror_pc24(mapping, target)
                            .map(|p| !poisoned.contains(&(p, m, x)))
                            .unwrap_or(true)
                })
                .collect();
            let summary = match summary_cache.get(&key) {
                Some((cached_graph, cached_unknown, cached_unstable, summary))
                    if Arc::ptr_eq(cached_graph, &graph)
                        && cached_unknown == &relevant_unknown
                        && *cached_unstable == unstable =>
                {
                    summary.clone()
                }
                _ => {
                    let summary = summarize(key, &graph, inputs, rom, mapping, &poisoned, unstable);
                    summary_cache.insert(
                        key,
                        (
                            graph.clone(),
                            relevant_unknown.clone(),
                            unstable,
                            summary.clone(),
                        ),
                    );
                    summary
                }
            };
            if summary
                .reasons
                .iter()
                .any(|reason| reason == "structural_poison")
            {
                poisoned.insert((key.pc24, key.m, key.x));
            }

            let analysis_unknown = !graph.unknown_callee_exit_sites.is_empty();
            let structural_poison = summary
                .reasons
                .iter()
                .any(|reason| reason == "structural_poison");
            let fact_key = (key.pc24, key.m, key.x);
            let graph_has_poison = graph.insns().iter().any(|decoded| {
                decoded.insn.mnem == "BRK"
                    && !graph
                        .data_region_exec_pcs
                        .contains(&(decoded.insn.addr & 0xFFFFFF))
            });
            let graph_has_dynamic_unknown = !graph.unresolved_indirects.is_empty()
                || !graph.suppressed_indirect_calls.is_empty();
            // Callees the probe reached past an unproven return. The main
            // graph stops before them, so nothing else would analyze them,
            // and the recursive component above them could never close.
            let mut probe_callees: Vec<VariantKey> = Vec::new();
            if !structural_poison && !graph_has_poison && !graph_has_dynamic_unknown {
                if !analysis_unknown {
                    let (local_modes, dependencies) = function_exit_mx_equation(&graph);
                    round_equations.insert(
                        key,
                        ExitEquation {
                            local_modes: local_modes.into_iter().collect(),
                            dependencies: dependencies.into_iter().collect(),
                            assumptions: BTreeSet::new(),
                            noreturn_requirements: truncated_noreturn_requirements(&graph),
                            partial_calls: BTreeMap::new(),
                        },
                    );
                } else {
                    let probe_env = DecodeEnv {
                        stop_on_unknown_callee_exit: false,
                        record_unknown_callee_exits: true,
                        callee_exit_discovered: Some(&exit_discovered),
                        ..env.clone()
                    };
                    let probe = catch_unwind(AssertUnwindSafe(|| {
                        decode_function(rom, bank, pc, key.m, key.x, end, &probe_env)
                    }));
                    if let Ok(probe) = probe {
                        // Queue them even if this probe went wrong further on:
                        // a wrong guess is usually fixed by the first callee's
                        // own exit fact.
                        probe_callees.extend(probe.unknown_callee_exit_sites.iter().map(
                            |&(_, target, m, x)| VariantKey::new(target & 0xFFFFFF, m & 1, x & 1),
                        ));
                        let probe_has_poison = probe.insns().iter().any(|decoded| {
                            decoded.insn.mnem == "BRK"
                                && !probe
                                    .data_region_exec_pcs
                                    .contains(&(decoded.insn.addr & 0xFFFFFF))
                        });
                        if !probe_has_poison && !probe.authority_conflict {
                            let (local_modes, dependencies) = function_exit_mx_equation(&probe);
                            // Every unproven call the probe decoded through,
                            // with the exits it continued with.
                            let partial_calls: BTreeMap<_, BTreeSet<_>> = probe
                                .unknown_callee_exit_sites
                                .iter()
                                .map(|&(_, target, m, x)| {
                                    let dep = (target & 0xFFFFFF, m & 1, x & 1);
                                    let used = exit_discovered
                                        .get(&dep)
                                        .map(|modes| modes.iter().copied().collect())
                                        .unwrap_or_default();
                                    (dep, used)
                                })
                                .collect();
                            round_equations.insert(
                                key,
                                ExitEquation {
                                    local_modes: local_modes.into_iter().collect(),
                                    dependencies: dependencies.into_iter().collect(),
                                    assumptions: BTreeSet::new(),
                                    noreturn_requirements: truncated_noreturn_requirements(&probe),
                                    partial_calls,
                                },
                            );
                        }
                    }
                }
            }
            if !analysis_unknown
                && !structural_poison
                && !unstable_exact.contains(&fact_key)
                && !inputs.declared_exit_modes.contains_key(&fact_key)
            {
                let (m, x) = analyze_function_exit_mx(&graph, Some(&active_exact));
                if let (Some(m), Some(x)) = (m, x) {
                    round_exact.insert(fact_key, (m & 1, x & 1));
                } else if !unstable_sets.contains(&fact_key) {
                    if let Some(mut modes) = analyze_function_exit_mx_modes_with_sets(
                        &graph,
                        Some(&active_exact),
                        Some(&active_sets),
                    ) {
                        modes.sort();
                        modes.dedup();
                        if modes.len() != 1 {
                            round_sets.insert(fact_key, modes);
                        }
                    }
                }
            }
            for edge in &summary.demands {
                if edge.resolution == "aot_exact" {
                    if let Some(target) = edge.target {
                        if !nodes.contains_key(&target) {
                            pending.insert(target);
                        }
                    }
                }
            }
            // Same gate as a demand edge: a target that is not code is an
            // LLE exit, never a node to analyze.
            for target in probe_callees {
                if !nodes.contains_key(&target) && target_is_code(target, inputs, rom, mapping) {
                    pending.insert(target);
                }
            }
            nodes.insert(key, summary);
        }

        let (recursive_solutions, recursive_candidates) = solve_exit_equation_sccs_with_candidates(
            mapping,
            &round_equations,
            &active_exact,
            &active_sets,
        );
        let mut discovered_changed = false;
        for (key, modes) in recursive_candidates
            .iter()
            .chain(recursive_solutions.iter())
        {
            let fact_key = (key.pc24, key.m, key.x);
            let entry = exit_discovered.entry(fact_key).or_default();
            for &mode in modes {
                if !entry.contains(&mode) {
                    entry.push(mode);
                    entry.sort();
                    discovered_changed = true;
                }
            }
        }
        let mut recursive_solution_keys = HashSet::new();
        for (key, modes) in recursive_solutions {
            let fact_key = (key.pc24, key.m, key.x);
            if inputs.declared_exit_modes.contains_key(&fact_key)
                || unstable_exact.contains(&fact_key)
                || unstable_sets.contains(&fact_key)
            {
                continue;
            }
            recursive_solution_keys.insert(fact_key);
            if modes.len() == 1 {
                round_exact
                    .entry(fact_key)
                    .or_insert(*modes.first().unwrap());
            } else {
                round_sets
                    .entry(fact_key)
                    .or_insert_with(|| modes.into_iter().collect());
            }
        }

        let mut next_exact = active_exact.clone();
        let mut next_sets = active_sets.clone();
        for (key, pair) in round_exact {
            if unstable_exact.contains(&key) {
                continue;
            }
            match next_exact.get(&key).copied() {
                None => {
                    // A cfg-declared set is authoritative; an inferred exact
                    // fact must not silently replace it, or the extra proven
                    // continuation is lost.
                    if inputs.declared_exit_sets.contains_key(&key) {
                        continue;
                    }
                    next_exact.insert(key, pair);
                    next_sets.remove(&key);
                }
                Some(old) if old != pair => {
                    unstable_exact.insert(key);
                    next_exact.remove(&key);
                }
                _ => {}
            }
        }
        for (key, modes) in round_sets {
            if unstable_sets.contains(&key)
                || inputs.declared_exit_modes.contains_key(&key)
                || inputs.declared_exit_sets.contains_key(&key)
            {
                continue;
            }
            // New callee facts can expose an additional return path that was
            // truncated in an earlier round. A complete multi-mode proof is
            // therefore stronger than a previously published inferred exact
            // fact; replace the stale singleton instead of letting it prune
            // one of the now-proven continuations forever.
            next_exact.remove(&key);
            match next_sets.get(&key) {
                None => {
                    next_sets.insert(key, modes);
                }
                Some(old) if old != &modes => {
                    unstable_sets.insert(key);
                    next_sets.remove(&key);
                }
                _ => {}
            }
        }

        // LoROM mirror banks execute the same physical bytes with the same
        // decode environment. If one reachable mirror proves multiple exit
        // modes after its counterpart prematurely published a single mode,
        // retain the stronger multi-mode proof for both variants. Python's
        // solver exposes the same invariant; keeping an exact fact on only
        // one mirror would incorrectly prune a caller continuation.
        let proven_sets: Vec<_> = next_sets
            .iter()
            .map(|(&key, modes)| (key, modes.clone()))
            .collect();
        for ((pc24, m, x), modes) in proven_sets {
            let Some(mirror_pc) = mirror_pc24(mapping, pc24) else {
                continue;
            };
            let mirror_key = (mirror_pc, m, x);
            let mirror_node = VariantKey::new(mirror_pc, m, x);
            if nodes.contains_key(&mirror_node)
                && !inputs.declared_exit_modes.contains_key(&mirror_key)
            {
                next_exact.remove(&mirror_key);
                next_sets.insert(mirror_key, modes);
            }
        }
        // A later round may expose an unresolved call beyond a continuation
        // that was previously truncated. Any inferred exit fact from that
        // shorter graph is no longer proven; declared cfg/HLE ABI facts remain
        // authoritative and are intentionally retained.
        for (node_key, node) in &nodes {
            let fact_key = (node_key.pc24, node_key.m, node_key.x);
            let truncated = node
                .reasons
                .iter()
                .any(|reason| reason == "truncated_call_continuation");
            let unresolved = node
                .reasons
                .iter()
                .any(|reason| reason == "unproven_callee_exit" || reason == "structural_poison");
            // A cfg-declared exit -- exact or set -- is an assertion by the
            // author and outranks the analyzer's own inability to see the
            // body. Without the `declared_exit_sets` arm a declared set is
            // dropped for exactly the callees it exists to describe: ones the
            // solver truncated and therefore could never derive an exit for.
            if !inputs.declared_exit_modes.contains_key(&fact_key)
                && !inputs.declared_exit_sets.contains_key(&fact_key)
                && ((truncated && !recursive_solution_keys.contains(&fact_key))
                    || (unresolved && !recursive_solution_keys.contains(&fact_key)))
            {
                next_exact.remove(&fact_key);
                next_sets.remove(&fact_key);
            }
        }
        let stable = !discovered_changed
            && next_exact == active_exact
            && next_sets == active_sets
            && before_poisoned == poisoned
            && before_helpers == helpers
            && before_inline_args == inline_args;
        if let Some(log) = round_log.as_mut() {
            let keys: BTreeSet<_> = active_exact
                .keys()
                .chain(next_exact.keys())
                .chain(active_sets.keys())
                .chain(next_sets.keys())
                .copied()
                .collect();
            let changes: Vec<_> = keys.into_iter().filter(|key|
                active_exact.get(key) != next_exact.get(key) || active_sets.get(key) != next_sets.get(key))
                .map(|key| {
                    let variant = VariantKey::new(key.0, key.1, key.2);
                    json!({"key": variant.manifest_key(), "old_exact": active_exact.get(&key),
                        "new_exact": next_exact.get(&key), "old_set": active_sets.get(&key),
                        "new_set": next_sets.get(&key), "node": nodes.get(&variant).map(NodeSummary::json),
                        "equation": round_equations.get(&variant).map(|e| json!({
                            "local_modes": e.local_modes, "dependencies": e.dependencies,
                            "assumptions": e.assumptions,
                            "noreturn_requirements": e.noreturn_requirements}))})
                }).collect();
            writeln!(
                log,
                "{}",
                json!({"round": _round, "stable": stable,
                "nodes": nodes.len(), "poisoned": poisoned.len(), "helpers": helpers.len(),
                "inline_args": inline_args.len(), "changes": changes})
            )
            .expect("write analysis round log");
        }
        active_exact = next_exact;
        active_sets = next_sets;
        if stable {
            if let (Ok(path), Ok(target_text)) = (
                // SNESRECOMP_NATIVE_ANALYSIS_SNAPSHOT: output JSON path for a debug snapshot of the target variant's exit equation once analysis is stable.
                std::env::var("SNESRECOMP_NATIVE_ANALYSIS_SNAPSHOT"),
                // SNESRECOMP_NATIVE_ANALYSIS_SNAPSHOT_TARGET: variant to snapshot, as PC24:M:X; both snapshot variables must be set.
                std::env::var("SNESRECOMP_NATIVE_ANALYSIS_SNAPSHOT_TARGET"),
            ) {
                if let Ok(target) = parse_root(&target_text) {
                    let solved = solve_exit_equation_sccs(
                        mapping,
                        &round_equations,
                        &active_exact,
                        &active_sets,
                    );
                    let equation = round_equations.get(&target);
                    let dependencies = equation
                        .map(|equation| {
                            equation
                                .dependencies
                                .iter()
                                .map(|&(pc24, m, x)| {
                                    let key = VariantKey::new(pc24, m, x);
                                    json!({
                                        "key": key.manifest_key(),
                                        "exact": active_exact.get(&(pc24, m, x)),
                                        "set": active_sets.get(&(pc24, m, x)),
                                    })
                                })
                                .collect::<Vec<_>>()
                        })
                        .unwrap_or_default();
                    let snapshot = json!({
                        "target": target.manifest_key(),
                        "equation": equation.map(|equation| json!({
                            "local_modes": equation.local_modes,
                            "dependencies": dependencies,
                            "assumptions": equation.assumptions,
                        })),
                        "active_exact": active_exact.get(&(target.pc24, target.m, target.x)),
                        "active_set": active_sets.get(&(target.pc24, target.m, target.x)),
                        "solver_result": solved.get(&target),
                        "boundary_exits": summary_cache.get(&target).map(
                            |(graph, _, _, _)| graph.boundary_exits.iter()
                                .map(|(site, successor)| json!({
                                    "site": format!("{site:06X}"),
                                    "target": format!("{:06X}", successor.pc & 0xFFFFFF),
                                    "m": successor.m,
                                    "x": successor.x,
                                }))
                                .collect::<Vec<_>>()
                        ),
                        "return_stack_deltas": summary_cache.get(&target).map(
                            |(graph, _, _, _)| function_return_stack_delta_states(graph)
                                .into_iter()
                                .map(|(pc24, states)| (format!("{pc24:06X}"), states))
                                .collect::<BTreeMap<_, _>>()
                        ),
                    });
                    let _ = fs::write(
                        path,
                        serde_json::to_string_pretty(&snapshot).unwrap() + "\n",
                    );
                }
            }
            if let Some(path) = certificate_path {
                let graphs = summary_cache
                    .iter()
                    .map(|(&key, row)| (key, row.0.clone()))
                    .collect();
                let certificate = source_certificate::certify(
                    inputs,
                    rom,
                    max_insns,
                    &nodes,
                    &graphs,
                    source_certificate::FinalFacts {
                        exact: &active_exact,
                        sets: &active_sets,
                        helpers: &helpers,
                        inline_args: &inline_args,
                    },
                )?;
                fs::write(
                    path,
                    serde_json::to_string_pretty(&certificate).map_err(|e| e.to_string())? + "\n",
                )
                .map_err(|e| format!("write source certificate: {e}"))?;
            }
            return Ok((nodes, active_exact, active_sets, helpers, inline_args));
        }
    }
    Err("program analysis failed to converge within 128 rounds".to_string())
}

fn manifest_json(
    inputs: &Inputs,
    nodes: &BTreeMap<VariantKey, NodeSummary>,
    exact: &HashMap<(u32, u8, u8), (u8, u8)>,
    sets: &HashMap<(u32, u8, u8), Vec<(u8, u8)>>,
    helpers: &HashMap<u32, String>,
    inline_args: &HashMap<u32, i32>,
) -> Value {
    let mut node_map = Map::new();
    for (key, node) in nodes {
        node_map.insert(key.manifest_key(), node.json());
    }
    let mut exit_map = Map::new();
    let mut exact_rows: Vec<_> = exact.iter().collect();
    exact_rows.sort_by_key(|(k, _)| **k);
    for (&(pc24, m, x), &(exit_m, exit_x)) in exact_rows {
        exit_map.insert(
            VariantKey::new(pc24, m, x).manifest_key(),
            json!({"m": exit_m, "x": exit_x}),
        );
    }
    let mut set_map = Map::new();
    let mut set_rows: Vec<_> = sets.iter().collect();
    set_rows.sort_by_key(|(k, _)| **k);
    for (&(pc24, m, x), modes) in set_rows {
        set_map.insert(
            VariantKey::new(pc24, m, x).manifest_key(),
            Value::Array(
                modes
                    .iter()
                    .map(|&(m, x)| json!({"m": m, "x": x}))
                    .collect(),
            ),
        );
    }
    json!({
        "format_version": 3,
        "roots": inputs.roots.iter().copied().map(VariantKey::json).collect::<Vec<_>>(),
        "exit_modes": exit_map,
        "exit_mode_sets": set_map,
        "nodes": node_map,
        "native_analysis": {
            "dispatch_helpers": helpers.iter().map(
                |(pc24, kind)| (format!("{pc24:06X}"), kind.clone()),
            ).collect::<BTreeMap<_, _>>(),
            "inline_args": inline_args.iter().map(
                |(pc24, count)| (format!("{pc24:06X}"), *count),
            ).collect::<BTreeMap<_, _>>(),
        },
    })
}

/// Reasons that decide `lle_only` (see `summarize`), plus the decode-failure
/// fallback. A coverage reader uses them to say why code is not native.
const LLE_BLOCKERS: [&str; 5] = [
    "structural_poison",
    "unproven_callee_exit",
    "unstable_exit_fact",
    "truncated_call_continuation",
    "decode_budget_exhausted",
];

/// `--coverage-out`: every analyzed variant's decoded instructions, for the
/// gap bracket (tools/gap_bracket.py, docs/GAP_BRACKET.md). Each instruction
/// is [pc24, length, rom_offset, mx]; rom_offset folds mirrors and reloc
/// regions to the physical ROM byte, or is -1 for code that has no ROM home;
/// mx is the instruction's own width, m << 1 | x (Coverage Capture's encoding).
fn coverage_json(
    inputs: &Inputs,
    nodes: &BTreeMap<VariantKey, NodeSummary>,
    mapping: RomMapping,
) -> Value {
    let offset_of = |pc24: u32| -> i64 {
        let bank = (pc24 >> 16) & 0xFF;
        let pc = pc24 & 0xFFFF;
        let relocated =
            snesrecomp_analyzer::rom::addr_in_reloc_region(bank, pc, &inputs.reloc_regions)
                .is_some();
        if !relocated && !is_rom_address(mapping, bank, pc) {
            return -1;
        }
        let offset = addr_to_rom_offset(mapping, bank, pc, &inputs.reloc_regions);
        if offset < inputs.rom_image_size {
            offset as i64
        } else {
            -1
        }
    };
    let mut node_map = Map::new();
    for (key, node) in nodes {
        let insns: Vec<Value> = node
            .insns
            .iter()
            .map(|&(pc24, length, mx)| json!([pc24, length, offset_of(pc24), mx]))
            .collect();
        let blockers: Vec<&str> = LLE_BLOCKERS
            .iter()
            .copied()
            .filter(|b| node.reasons.iter().any(|r| r == b))
            .collect();
        node_map.insert(
            key.manifest_key(),
            json!({
                "disposition": node.disposition,
                "blockers": blockers,
                "insns": insns,
            }),
        );
    }
    json!({
        "schema": "snesrecomp native coverage v1",
        "rom_mapping": format!("{mapping:?}"),
        "rom_image_size": inputs.rom_image_size,
        "nodes": node_map,
    })
}

fn parse_root(value: &str) -> Result<VariantKey, String> {
    let parts: Vec<_> = value.split(':').collect();
    if parts.len() != 3 {
        return Err(format!("invalid --root {value:?}; expected PC24:M:X"));
    }
    let pc = parts[0].strip_prefix("0x").unwrap_or(parts[0]);
    let pc24 = u32::from_str_radix(pc, 16).map_err(|_| format!("invalid root PC {pc:?}"))?;
    let m: u8 = parts[1]
        .parse()
        .map_err(|_| format!("invalid root M {:?}", parts[1]))?;
    let x: u8 = parts[2]
        .parse()
        .map_err(|_| format!("invalid root X {:?}", parts[2]))?;
    if m > 1 || x > 1 {
        return Err(format!("root M/X must be 0 or 1: {value:?}"));
    }
    Ok(VariantKey::new(pc24, m, x))
}

fn parse_pc24(value: &str, flag: &str) -> Result<u32, String> {
    let pc = value.strip_prefix("0x").unwrap_or(value);
    u32::from_str_radix(pc, 16)
        .map(|value| value & 0xFFFFFF)
        .map_err(|_| format!("invalid {flag} PC {value:?}"))
}

fn main() {
    let args: Vec<String> = std::env::args().collect();
    let rom_path = arg_value(&args, "--rom").expect("--rom required");
    let cfg_dir = arg_value(&args, "--cfg-dir").expect("--cfg-dir required");
    let manifest_path = arg_value(&args, "--manifest").expect("--manifest required");
    let max_insns = arg_value(&args, "--max-insns")
        .map(|value| value.parse::<usize>().expect("invalid --max-insns"))
        .unwrap_or(4096);
    let max_nodes = arg_value(&args, "--max-nodes")
        .map(|value| value.parse::<usize>().expect("invalid --max-nodes"))
        .unwrap_or(100_000);
    let started = Instant::now();
    // The caller keeps --rom as the original input identity. A verified
    // project overlay can supply its loaded view without a patched disk file.
    let mut rom = if has_arg(&args, "--rom-stdin") {
        let mut image = Vec::new();
        std::io::stdin()
            .take(16 * 1024 * 1024 + 1)
            .read_to_end(&mut image)
            .expect("read image view");
        assert!(
            (32768..=16 * 1024 * 1024).contains(&image.len()),
            "invalid image view size"
        );
        image
    } else {
        load_rom(&rom_path).expect("load rom")
    };
    let mapping = detect_rom_mapping(&rom);
    let mut inputs = load_inputs(
        Path::new(&cfg_dir),
        &mut rom,
        has_arg(&args, "--all-cfg-roots"),
    )
    .expect("load cfgs");
    for value in arg_values(&args, "--root")
        .into_iter()
        .chain(arg_file_values(&args, "--roots-file"))
    {
        inputs
            .roots
            .insert(parse_root(&value).expect("parse --root"));
    }
    for value in arg_values(&args, "--force-lle")
        .into_iter()
        .chain(arg_file_values(&args, "--force-lle-file"))
    {
        let pc24 = parse_pc24(&value, "--force-lle").expect("parse --force-lle");
        inputs.force_lle.insert(pc24);
        if let Some(mirror) = mirror_pc24(mapping, pc24) {
            inputs.force_lle.insert(mirror);
        }
    }
    inputs
        .roots
        .retain(|key| !inputs.force_lle.contains(&key.pc24));
    let certificate_path = arg_value(&args, "--source-reads-out").map(PathBuf::from);
    let (nodes, exact, sets, helpers, inline_args) = analyze_certified(
        &inputs,
        &rom,
        max_insns,
        max_nodes,
        certificate_path.as_deref(),
    )
    .expect("native analysis");
    let manifest = manifest_json(&inputs, &nodes, &exact, &sets, &helpers, &inline_args);
    let text = serde_json::to_string_pretty(&manifest).expect("serialize manifest") + "\n";
    fs::write(&manifest_path, text).expect("write manifest");
    if let Some(coverage_path) = arg_value(&args, "--coverage-out") {
        let coverage = coverage_json(&inputs, &nodes, mapping);
        let text = serde_json::to_string(&coverage).expect("serialize coverage") + "\n";
        fs::write(&coverage_path, text).expect("write coverage");
    }
    let edge_count: usize = nodes.values().map(|node| node.demands.len()).sum();
    let lle = nodes
        .values()
        .filter(|node| node.disposition == "lle_only")
        .count();
    println!(
        "analysis: {} roots -> {} exact variants, {} edges",
        inputs.roots.len(),
        nodes.len(),
        edge_count
    );
    println!(
        "analysis: {} AOT-eligible, {} LLE-only",
        nodes.len() - lle,
        lle
    );
    println!(
        "analysis: wrote {} in {:.3}s",
        Path::new(&manifest_path).display(),
        started.elapsed().as_secs_f64()
    );
}

#[cfg(test)]
mod tests {
    use super::*;

    fn issue323_solve(
        head_bytes: &[u8],
        tail_bytes: &[u8],
    ) -> (BTreeMap<VariantKey, BTreeSet<(u8, u8)>>, bool) {
        let mut rom = vec![0u8; 0x8000];
        rom[..4].copy_from_slice(&[0x20, 0x08, 0x80, 0x60]);
        rom[8..8 + head_bytes.len()].copy_from_slice(head_bytes);
        rom[0x10..0x10 + tail_bytes.len()].copy_from_slice(tail_bytes);
        let mut equations = BTreeMap::new();
        let mut head_has_boundary = false;
        for pc in [0x8008u32, 0x8010] {
            let mut siblings = BTreeSet::from([0x8000u32, 0x8008, 0x8010]);
            siblings.remove(&pc);
            let env = DecodeEnv {
                sibling_entry_pcs: Some(&siblings),
                ..DecodeEnv::default()
            };
            let g = decode_function(&rom, 0, pc, 1, 1, None, &env);
            if pc == 0x8008 {
                head_has_boundary = !g.boundary_exits.is_empty();
            }
            let (local, deps) = function_exit_mx_equation(&g);
            equations.insert(
                VariantKey::new(pc, 1, 1),
                ExitEquation {
                    local_modes: local.into_iter().collect(),
                    dependencies: deps.into_iter().collect(),
                    assumptions: BTreeSet::new(),
                    noreturn_requirements: BTreeSet::new(),
                    partial_calls: BTreeMap::new(),
                },
            );
        }
        (
            solve_exit_equation_sccs(
                RomMapping::default(),
                &equations,
                &HashMap::new(),
                &HashMap::new(),
            ),
            head_has_boundary,
        )
    }

    #[test]
    fn issue323_tail_fragment_pull_of_head_push_returns_to_caller() {
        for (name, head, tail) in [
            (
                "PHB/PLB",
                vec![0x8Bu8, 0x4C, 0x10, 0x80],
                vec![0xABu8, 0x60],
            ),
            ("PHX/PLX", vec![0xDA, 0x4C, 0x10, 0x80], vec![0xFA, 0x60]),
            ("PHA/PLA", vec![0x48, 0x4C, 0x10, 0x80], vec![0x68, 0x60]),
        ] {
            let (solved, _) = issue323_solve(&head, &tail);
            assert_eq!(
                solved.get(&VariantKey::new(0x8008, 1, 1)),
                Some(&BTreeSet::from([(1, 1)])),
                "{name}"
            );
        }
    }

    #[test]
    fn issue323_push_falling_into_sibling_entry_returns_to_caller() {
        // $8008: PHB / $8009 (its own func): PLB; RTS. Only jump edges split
        // at a sibling entry; a push that falls into one must stay decoded
        // through as well.
        let mut rom = vec![0u8; 0x8000];
        rom[..4].copy_from_slice(&[0x20, 0x08, 0x80, 0x60]);
        rom[8..11].copy_from_slice(&[0x8B, 0xAB, 0x60]);
        let mut equations = BTreeMap::new();
        for pc in [0x8008u32, 0x8009] {
            let mut siblings = BTreeSet::from([0x8000u32, 0x8008, 0x8009]);
            siblings.remove(&pc);
            let env = DecodeEnv {
                sibling_entry_pcs: Some(&siblings),
                ..DecodeEnv::default()
            };
            let g = decode_function(&rom, 0, pc, 1, 1, None, &env);
            if pc == 0x8008 {
                assert!(
                    g.boundary_exits.is_empty(),
                    "head must decode through the pull"
                );
            }
            let (local, deps) = function_exit_mx_equation(&g);
            equations.insert(
                VariantKey::new(pc, 1, 1),
                ExitEquation {
                    local_modes: local.into_iter().collect(),
                    dependencies: deps.into_iter().collect(),
                    assumptions: BTreeSet::new(),
                    noreturn_requirements: BTreeSet::new(),
                    partial_calls: BTreeMap::new(),
                },
            );
        }
        let solved = solve_exit_equation_sccs(
            RomMapping::default(),
            &equations,
            &HashMap::new(),
            &HashMap::new(),
        );
        assert_eq!(
            solved.get(&VariantKey::new(0x8008, 1, 1)),
            Some(&BTreeSet::from([(1, 1)]))
        );
    }

    #[test]
    fn issue323_balanced_jump_onto_sibling_still_splits() {
        // $8008: NOP; JMP $8010 / $8010: RTS — no outstanding push, keep the tail edge.
        let (solved, boundary) = issue323_solve(&[0xEA, 0x4C, 0x10, 0x80], &[0x60]);
        assert!(boundary);
        assert_eq!(
            solved.get(&VariantKey::new(0x8008, 1, 1)),
            Some(&BTreeSet::from([(1, 1)]))
        );
    }

    #[test]
    fn nonterminal_call_leaf_is_not_aot_safe() {
        let mut rom = vec![0u8; 0x8000];
        rom[..4].copy_from_slice(&[0x20, 0x00, 0x90, 0x00]);
        let exit_sets = HashMap::from([((0x009000, 1, 1), Vec::new())]);
        let env = DecodeEnv {
            callee_exit_mx_modes: Some(&exit_sets),
            stop_on_unknown_callee_exit: true,
            ..DecodeEnv::default()
        };
        let graph = decode_function(&rom, 0, 0x8000, 1, 1, None, &env);
        assert!(has_truncated_call_continuation(&graph));
    }

    #[test]
    fn declared_terminal_call_is_not_a_truncated_continuation() {
        let mut rom = vec![0u8; 0x8000];
        rom[..4].copy_from_slice(&[0x20, 0x00, 0x90, 0x00]);
        let terminal_sites = BTreeSet::from([0x008000]);
        let env = DecodeEnv {
            terminal_jsr_sites: Some(&terminal_sites),
            stop_on_unknown_callee_exit: true,
            ..DecodeEnv::default()
        };
        let graph = decode_function(&rom, 0, 0x8000, 1, 1, None, &env);
        assert!(!has_truncated_call_continuation(&graph));
    }

    #[test]
    fn inline_tail_dispatch_has_no_return_into_pointer_data() {
        for (kind, stride) in [("short", 2usize), ("long", 3usize)] {
            let mut rom = vec![0u8; 0x8000];
            rom[..4].copy_from_slice(&[0x22, 0x00, 0xE0, 0x00]);
            rom[4..4 + stride].copy_from_slice(&0x009000u32.to_le_bytes()[..stride]);
            rom[0x1000] = 0x6B;
            let helpers = HashMap::from([(0x00E000, kind.to_string())]);
            let regions = [(0, 0x8004, 0x8004 + stride as u32)];
            let env = DecodeEnv {
                dispatch_helpers: Some(&helpers),
                data_regions: Some(&regions),
                stop_on_unknown_callee_exit: true,
                ..DecodeEnv::default()
            };
            let graph = decode_function(&rom, 0, 0x8000, 1, 1, None, &env);
            let mut call = graph.insns()[0].clone();
            assert_eq!(call.insn.mnem, "JSL");
            assert_eq!(call.insn.dispatch_entries.as_deref(), Some(&[0x009000][..]));
            assert!(call.successors.is_empty());
            assert!(!has_truncated_call_continuation(&graph), "{kind}");

            // A returning table call still needs a continuation. Decoded
            // destinations alone do not establish the helper's tail ABI.
            let mut returning = graph.clone();
            call.insn.dispatch_call = true;
            returning.insert(call.clone());
            assert!(has_truncated_call_continuation(&returning), "{kind}");

            // Neither a local dispatch with missing successors nor an empty
            // target set may authorize an ordinary call leaf.
            let mut local = graph.clone();
            call.insn.dispatch_call = false;
            call.insn.dispatch_local_goto = true;
            local.insert(call.clone());
            assert!(has_truncated_call_continuation(&local), "{kind}");
            let mut empty = graph.clone();
            call.insn.dispatch_local_goto = false;
            call.insn.dispatch_entries = Some(Vec::new());
            empty.insert(call.clone());
            assert!(has_truncated_call_continuation(&empty), "{kind}");
            let mut null_slots = graph.clone();
            call.insn.dispatch_entries = Some(vec![0, 0]);
            null_slots.insert(call);
            assert!(has_truncated_call_continuation(&null_slots), "{kind}");
        }
    }

    #[test]
    fn pha_tail_dispatch_demands_post_sep_widths() {
        let mut rom = vec![0u8; 0x8000];
        // REP #$30; LDA $9000,Y; DEC A; PHA; SEP #$30; RTS.
        rom[..10].copy_from_slice(&[0xC2, 0x30, 0xB9, 0x00, 0x90, 0x3A, 0x48, 0xE2, 0x30, 0x60]);
        rom[0x1000] = 0x60;
        let sites = HashMap::from([(
            0x008006,
            IndirectDispatchSite {
                count: 1,
                idx_reg: 'Y',
                table_bases: vec![],
                ptr_call: false,
                return_pc: None,
                frame_size: None,
                pointer_match: false,
                popped_call_frame: false,
                rts_stack: false,
                targets: vec![0x9000],
            },
        )]);
        let env = DecodeEnv {
            indirect_dispatch: Some(&sites),
            ..DecodeEnv::default()
        };
        let graph = decode_function(&rom, 0, 0x8000, 1, 1, None, &env);
        let pha = graph.insns().iter().find(|d| d.insn.mnem == "PHA").unwrap();
        assert_eq!((pha.insn.m_flag, pha.insn.x_flag), (0, 0));
        assert!(pha.insn.dispatch_terminal);
        assert_eq!(
            dispatch_target_key(pha, 0x9000),
            VariantKey::new(0x009000, 1, 1)
        );
        assert!(pha
            .successors
            .iter()
            .any(|k| k.pc == 0x009000 && k.m == 1 && k.x == 1));
        assert_eq!(analyze_function_exit_mx(&graph, None), (Some(1), Some(1)));
        let returns = function_return_stack_delta_states(&graph);
        assert_eq!(returns.get(&0x009000), Some(&vec![Some(0)]));
        let mut literal_push = graph.clone();
        let mut literal_pha = pha.clone();
        literal_pha.insn.dispatch_terminal = false;
        literal_pha.insn.dispatch_entries = None;
        literal_push.insert(literal_pha);
        assert_eq!(analyze_function_exit_mx(&literal_push, None), (None, None));
        // Ordinary dispatches preserve the live widths. Merely being terminal
        // or carrying a target table does not imply SEP #$30.
        let mut ordinary = pha.clone();
        ordinary.insn.mnem = "JMP";
        assert_eq!(
            dispatch_target_key(&ordinary, 0x9000),
            VariantKey::new(0x009000, 0, 0)
        );
        ordinary.insn.mnem = "PHA";
        ordinary.insn.dispatch_terminal = false;
        assert_eq!(
            dispatch_target_key(&ordinary, 0x9000),
            VariantKey::new(0x009000, 0, 0)
        );
    }

    fn equation(
        local: &[(u8, u8)],
        deps: &[ExitDependency],
        assumptions: &[ExitAssumption],
    ) -> ExitEquation {
        ExitEquation {
            local_modes: local.iter().copied().collect(),
            dependencies: deps.iter().copied().collect(),
            assumptions: assumptions.iter().copied().collect(),
            noreturn_requirements: BTreeSet::new(),
            partial_calls: BTreeMap::new(),
        }
    }

    fn solve(
        equations: Vec<(VariantKey, ExitEquation)>,
    ) -> BTreeMap<VariantKey, BTreeSet<(u8, u8)>> {
        let equations: BTreeMap<_, _> = equations.into_iter().collect();
        solve_exit_equation_sccs(
            RomMapping::LoRom,
            &equations,
            &HashMap::new(),
            &HashMap::new(),
        )
    }

    #[test]
    fn exit_equation_solver_bootstraps_closed_recursive_component() {
        let first = VariantKey::new(0xB98000, 0, 0);
        let second = VariantKey::new(0xB98100, 0, 0);
        let blocked = VariantKey::new(0xB98200, 0, 0);
        let solved = solve(vec![
            (first, equation(&[(0, 0)], &[(second.pc24, 0, 0)], &[])),
            (second, equation(&[], &[(first.pc24, 0, 0)], &[])),
            (blocked, equation(&[], &[(0xB9F000, 0, 0)], &[])),
        ]);
        assert_eq!(solved[&first], BTreeSet::from([(0, 0)]));
        assert_eq!(solved[&second], BTreeSet::from([(0, 0)]));
        assert!(!solved.contains_key(&blocked));
    }

    #[test]
    fn exit_equation_solver_rejects_false_preservation_probe() {
        let caller = VariantKey::new(0xB98000, 0, 0);
        let callee = VariantKey::new(0xB98100, 0, 0);
        let callee_dep = (callee.pc24, 0, 0);
        let solved = solve(vec![
            (
                caller,
                equation(&[(0, 0)], &[callee_dep], &[(callee_dep, 0, 0)]),
            ),
            (callee, equation(&[(1, 0)], &[(caller.pc24, 0, 0)], &[])),
        ]);
        assert!(solved.is_empty());
    }

    #[test]
    fn exit_equation_solver_preserves_closed_noreturn_fact() {
        let looping = VariantKey::new(0xB98000, 0, 0);
        let solved = solve(vec![(looping, equation(&[], &[], &[]))]);
        assert_eq!(solved[&looping], BTreeSet::new());
    }

    #[test]
    fn exit_equation_solver_accepts_noreturn_in_preservation_cycle() {
        let dispatcher = VariantKey::new(0x008100, 1, 0);
        let looping = VariantKey::new(0x008400, 1, 0);
        let solved = solve(vec![
            (
                dispatcher,
                equation(&[(1, 0)], &[], &[((looping.pc24, 1, 0), 1, 0)]),
            ),
            (
                looping,
                equation(&[], &[], &[((dispatcher.pc24, 1, 0), 1, 0)]),
            ),
        ]);
        assert_eq!(solved[&dispatcher], BTreeSet::from([(1, 0)]));
        assert_eq!(solved[&looping], BTreeSet::new());
    }

    #[test]
    fn probe_requirement_does_not_become_caller_exit() {
        let caller = VariantKey::new(0xB98000, 0, 0);
        let helper = VariantKey::new(0xB98100, 0, 0);
        let helper_dep = (helper.pc24, 0, 0);
        let solved = solve(vec![
            (caller, equation(&[], &[], &[(helper_dep, 0, 0)])),
            (helper, equation(&[(0, 0)], &[], &[])),
        ]);
        assert_eq!(solved[&caller], BTreeSet::new());
        assert_eq!(solved[&helper], BTreeSet::from([(0, 0)]));
    }

    #[test]
    fn noreturn_requirement_rejects_a_returning_callee() {
        let caller = VariantKey::new(0x008000, 0, 0);
        let callee = VariantKey::new(0x008100, 0, 0);
        let mut caller_eq = equation(&[], &[], &[]);
        caller_eq.noreturn_requirements.insert((callee.pc24, 0, 0));
        let solved = solve(vec![
            (caller, caller_eq),
            (callee, equation(&[(0, 0)], &[], &[])),
        ]);
        assert!(!solved.contains_key(&caller));
        assert_eq!(solved[&callee], BTreeSet::from([(0, 0)]));
    }

    fn check_recursive_noreturn_convergence(indirect: bool) {
        // Entirely synthetic LoROM. A calls B then loops; B calls A then
        // returns. Neither can reach an architectural return from the root.
        // Before the fix, exact(B) and empty(A) were repeatedly published and
        // invalidated, and this nine-byte program exhausted all 128 rounds.
        let mut rom = vec![0u8; 0x8000];
        rom[..5].copy_from_slice(&[0x20, 0x00, 0x81, 0x80, 0xFB]);
        rom[0x100..0x104].copy_from_slice(&[0x20, 0x00, 0x80, 0x60]);
        let mut inputs = Inputs {
            rom_image_size: rom.len(),
            roots: BTreeSet::from([VariantKey::new(0x008000, 0, 0)]),
            ..Inputs::default()
        };
        if indirect {
            rom[..3].copy_from_slice(&[0xFC, 0x20, 0x80]);
            inputs.indirect_dispatch.insert(
                0x008000,
                IndirectDispatchSite {
                    count: 1,
                    idx_reg: 'X',
                    table_bases: vec![],
                    ptr_call: false,
                    return_pc: None,
                    frame_size: None,
                    pointer_match: false,
                    popped_call_frame: false,
                    rts_stack: false,
                    targets: vec![0x8100],
                },
            );
        }
        let (nodes, exact, sets, _, _) = analyze(&inputs, &rom, 32, 32)
            .expect("closed recursive no-return component must converge");
        assert!(nodes.contains_key(&VariantKey::new(0x008100, 0, 0)));
        assert!(!exact.contains_key(&(0x008000, 0, 0)));
        assert_eq!(sets.get(&(0x008000, 0, 0)), Some(&vec![]));
        assert_eq!(sets.get(&(0x008100, 0, 0)), Some(&vec![]));
        // Any call leaf still rejected by lowering stays in the interpreter;
        // proving its exit contract must not override AOT safety checks.
        assert_eq!(
            nodes[&VariantKey::new(0x008100, 0, 0)].disposition,
            "lle_only"
        );
    }

    #[test]
    fn recursive_noreturn_direct_call_converges() {
        check_recursive_noreturn_convergence(false);
    }

    #[test]
    fn recursive_noreturn_indirect_dispatch_converges() {
        check_recursive_noreturn_convergence(true);
    }

    #[test]
    fn recursive_component_with_reachable_return_keeps_exact_exit() {
        let mut rom = vec![0u8; 0x8000];
        // A has an architectural return in addition to the call/loop path.
        rom[..8].copy_from_slice(&[0xD0, 0x05, 0x20, 0x00, 0x81, 0x80, 0xF9, 0x60]);
        rom[0x100..0x104].copy_from_slice(&[0x20, 0x00, 0x80, 0x60]);
        let inputs = Inputs {
            rom_image_size: rom.len(),
            roots: BTreeSet::from([VariantKey::new(0x008000, 0, 0)]),
            ..Inputs::default()
        };
        let (_, exact, sets, _, _) = analyze(&inputs, &rom, 32, 32).expect("returning SCC");
        for pc in [0x008000, 0x008100] {
            assert_eq!(exact.get(&(pc, 0, 0)), Some(&(0, 0)));
            assert!(!sets.contains_key(&(pc, 0, 0)));
        }
    }

    #[test]
    fn unknown_call_leaf_is_not_a_noreturn_requirement() {
        let mut rom = vec![0u8; 0x8000];
        rom[..4].copy_from_slice(&[0x20, 0x00, 0x90, 0x60]);
        let env = DecodeEnv {
            stop_on_unknown_callee_exit: true,
            ..DecodeEnv::default()
        };
        let graph = decode_function(&rom, 0, 0x8000, 0, 0, None, &env);
        assert!(has_truncated_call_continuation(&graph));
        assert!(truncated_noreturn_requirements(&graph).is_empty());
        let exit_sets = HashMap::from([((0x009000, 0, 0), vec![])]);
        let env = DecodeEnv {
            callee_exit_mx_modes: Some(&exit_sets),
            ..env
        };
        let graph = decode_function(&rom, 0, 0x8000, 0, 0, None, &env);
        assert_eq!(
            truncated_noreturn_requirements(&graph),
            BTreeSet::from([(0x009000, 0, 0)])
        );
    }
}
