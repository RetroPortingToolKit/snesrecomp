"""Manifest-driven, one-pass AOT materialization.

The manifest is the complete source of reachability truth.  This module never
scans generated C and never manufactures a nearby M/X body.  Nodes selected
for AOT are emitted exactly once; every other known node remains represented
by a NULL dispatch-table slot and therefore executes through LLE.
"""

from __future__ import annotations

import hashlib
import json
import pathlib
import re
from collections import defaultdict
from dataclasses import dataclass
from typing import Iterable, Mapping

from snes65816 import rom_offset

from .atomic_output import AtomicOutputDir, write_if_changed
from .codegen import (
    set_declared_exits,
    set_force_variant_at,
    set_emitted_names,
    set_name_resolver,
    set_rom_size,
    set_trampoline_returns,
    set_valid_variants,
    take_rejected_call_targets,
    take_trampoline_returns,
    take_unresolved_call_targets,
)
from .decoder import (
    clear_decode_cache,
    set_active_inline_arg_map,
    set_decode_cache_enabled,
)
from .emit_bank import BankEntry, emit_bank, _default_file_header
from .idle_loops import emit_idle_loop_table
from .link_closure import assert_closed
from .program_analysis import NodeDisposition, ProgramManifest, VariantKey
from .source_reads import Collector
from .source_graph import build_source_graph, emit_source_metadata
from .translation_units import (_TOP_LEVEL_CPU_FN_RE,
                                write_bank_translation_units)


CACHE_FORMAT_VERSION = 5

# ── Program modules ──────────────────────────────────────────────────────────
# One generated tree is one PROGRAM MODULE: a dispatch table, its RAM-routine
# guards and every AOT body they point at, plus a descriptor naming the ROM
# image it was generated from. A host may link several modules (stock title +
# content variants such as BS Deluxe or Super Mario All-Stars) into one
# executable and choose between them at run time through
# runner/src/program_module.h. Two modules can only coexist in one link if
# their generated symbols do not collide, so a module may carry a PREFIX: every
# generated definition -- and every direct call to one -- is then renamed
# `<prefix>_<name>` through `module_namespace.h`, which every translation unit
# of that module includes first. The header is derived from the emitted text
# itself (the set of top-level `RecompReturn|void <name>(CpuState *cpu)`
# definitions), so it is authoritative rather than a regex run after the fact.
_MODULE_ID_RE = re.compile(r"^[A-Za-z0-9][A-Za-z0-9._-]{0,62}$")
_MODULE_PREFIX_RE = re.compile(r"^[A-Za-z_][A-Za-z0-9_]{0,31}$")
_VARIANT_SUFFIX_RE = re.compile(r"_M[01]X[01]$")
_MODULE_GLOBAL_SYMBOLS = (
    "g_dispatch_table",
    "g_dispatch_table_count",
    "g_ram_routine_guards",
    "g_ram_routine_guard_count",
    "g_aot_resume_table",
    "g_aot_resume_count",
    "g_idle_loops",
    "g_program_module",
    "snes_program_module_register_generated",
    "snes_program_sources_register_generated",
)
# Defined by mod_hooks_v2.c, which is emitted only for a program that declares
# a `mod_hook`; the namespace renames them only then, so a program without the
# directive generates exactly what it did before the directive existed.
_MOD_HOOK_GLOBAL_SYMBOLS = (
    "g_snes_mod_hook_armed",
    "g_snes_mod_hook_table",
    "g_snes_mod_hook_count",
    "snes_mod_hook_dispatch",
    "snes_mod_hook_register_generated",
)
MODULE_NAMESPACE_HEADER = "module_namespace.h"
MODULE_DESCRIPTOR_SOURCE = "module_v2.c"
MOD_HOOK_SOURCE = "mod_hooks_v2.c"
MOD_OPERAND_SOURCE = "mod_operands_v2.c"

def emit_mod_operand_table(offsets, guards=None,
                           module_prefix: str | None = None) -> str:
    """Declare mod-owned immediates without exporting module-global symbols.

    `guards` maps each ROM offset to the expected instruction bytes
    (guarded_instruction_bytes); snes_mod_operand_set refuses a site whose
    loaded bytes differ (beads-8wg.2.291)."""
    guards = guards or {}
    if not set(offsets) <= set(guards):
        raise ValueError("every mod_operand site needs its expected bytes")
    rows = ",\n".join(
        f"  {{ 0x{offset:06X}u, {len(guards[offset])}u, {{ "
        + ", ".join(f"0x{b:02X}" for b in guards[offset]) + " } }"
        for offset in offsets)
    return '\n'.join([
        '/* Auto-generated mod-owned operand sites. Do NOT hand-edit. */',
        '#include <stdlib.h>',
        '#include "mod_operand.h"',
        '#include "program_module.h"',
        'static const SnesModOperandSite k_sites[] = {',
        rows,
        '};',
        'SNES_PROGRAM_MODULE_CONSTRUCTOR(snes_mod_operand_register_generated) {',
        f'  if (!snes_mod_operand_register_guarded_module(\"{module_prefix or ""}\", k_sites,',
        '          (unsigned)(sizeof(k_sites) / sizeof(k_sites[0])))) abort();',
        '}',
        '',
    ])



def validate_module_identity(module_id: str, module_prefix: str | None):
    if not _MODULE_ID_RE.match(module_id or ""):
        raise ValueError(
            f"invalid module id {module_id!r}: use letters, digits, '.', '_' "
            "or '-' (at most 63 characters)")
    if module_prefix is not None and not _MODULE_PREFIX_RE.match(module_prefix):
        raise ValueError(
            f"invalid module prefix {module_prefix!r}: it becomes part of a C "
            "identifier, so use [A-Za-z_][A-Za-z0-9_]* (at most 32 characters)")


def collect_bank_symbols(source: str) -> list[str]:
    """Base names of every top-level generated function in one bank's text.

    `Foo_M1X1` and `Foo` (a void alias) both reduce to `Foo`; the namespace
    header then renames the base and all four (m, x) variants so a call to a
    variant that some OTHER bank defines still lands on the prefixed symbol.
    """
    bases = set()
    for match in _TOP_LEVEL_CPU_FN_RE.finditer(source):
        bases.add(_VARIANT_SUFFIX_RE.sub("", match.group(1)))
    return sorted(bases)


def emit_module_namespace(prefix: str, bases: Iterable[str],
                          mod_hooks: bool = False) -> str:
    lines = [
        "/* Auto-generated by snesrecomp v2 program_emit. Do NOT hand-edit.",
        " *",
        f" * Compile-time namespace for program module prefix `{prefix}`:",
        " * every generated definition AND every direct call to one is",
        " * renamed so this module can be linked beside another generated",
        " * module. Derived from the emitted translation units themselves. */",
        "#pragma once",
        "",
    ]
    names = set(_MODULE_GLOBAL_SYMBOLS)
    if mod_hooks:
        names.update(_MOD_HOOK_GLOBAL_SYMBOLS)
    for base in bases:
        names.add(base)
        for m in (0, 1):
            for x in (0, 1):
                names.add(f"{base}_M{m}X{x}")
    for name in sorted(names):
        lines.append(f"#define {name} {prefix}_{name}")
    lines.append("")
    return "\n".join(lines)


def emit_module_descriptor(module_id: str, module_prefix: str | None,
                           rom_size: int, rom_sha256_hex: str, program_digest: str = "",
                           build_digest: str = "") -> str:
    """The generated half of a SnesProgramModule: identity + table pointers.

    Registration runs from a constructor so the runtime sees every linked
    module before main(); the counts are read at that moment rather than
    folded into a static initializer, because `g_dispatch_table_count` is a
    `const unsigned` defined in another translation unit and therefore not a
    C constant expression.
    """
    digest = bytes.fromhex(rom_sha256_hex)
    if len(digest) != 32:
        raise ValueError("module descriptor needs a SHA-256 hex digest")
    lines = [
        "/* Auto-generated by snesrecomp v2 program_emit. Do NOT hand-edit.",
        " *",
        f" * Program module `{module_id}`"
        + (f" (symbol prefix `{module_prefix}_`)." if module_prefix else "."),
        " * Registers this generated tree's dispatch/guard tables with the",
        " * runtime module registry (runner/src/program_module.h) so a host",
        " * can select it by id. */",
        "#include <string.h>",
        "",
        "#include \"cpu_state.h\"",
        "#include \"program_module.h\"",
    ]
    if module_prefix:
        lines.append(f"#include \"{MODULE_NAMESPACE_HEADER}\"")
    lines.extend([
        "",
        "extern const DispatchEntry g_dispatch_table[];",
        "extern const unsigned g_dispatch_table_count;",
        "extern const RamRoutineGuard g_ram_routine_guards[];",
        "extern const unsigned g_ram_routine_guard_count;",
        "extern const AotResumeEntry g_aot_resume_table[];",
        "extern const unsigned g_aot_resume_count;",
        "extern const IdleLoopTable g_idle_loops;",
        "",
        "SnesProgramModule g_program_module;",
        "",
        "SNES_PROGRAM_MODULE_CONSTRUCTOR(snes_program_module_register_generated) {",
        f"  g_program_module.id = \"{module_id}\";",
        f"  g_program_module.symbol_prefix = "
        + (f"\"{module_prefix}\";" if module_prefix else "\"\";"),
        f'  g_program_module.program_digest = "{program_digest}";',
        f'  g_program_module.build_digest = "{build_digest}";',
        "  g_program_module.dispatch = g_dispatch_table;",
        "  g_program_module.dispatch_count = g_dispatch_table_count;",
        "  g_program_module.guards = g_ram_routine_guards;",
        "  g_program_module.guard_count = g_ram_routine_guard_count;",
        "  g_program_module.resumes = g_aot_resume_table;",
        "  g_program_module.resume_count = g_aot_resume_count;",
        "  g_program_module.idle_loops = &g_idle_loops;",
        f"  g_program_module.rom_size = {rom_size}u;",
        "  {",
        "    static const uint8_t digest[32] = {",
    ])
    for i in range(0, 32, 8):
        chunk = ", ".join(f"0x{b:02x}" for b in digest[i:i + 8])
        lines.append(f"      {chunk},")
    lines.extend([
        "    };",
        "    memcpy(g_program_module.rom_sha256, digest, sizeof(digest));",
        "  }",
        "  snes_program_module_register(&g_program_module);",
        "}",
        "",
    ])
    return "\n".join(lines)
_HOST_CALL_RE = re.compile(r"\b([A-Za-z_]\w*(?:_M[01]X[01])?)\s*\(")
_SUFFIX_RE = re.compile(r"^(.*)_M([01])X([01])$")
_HOST_RUNTIME_DISPATCH_RE = re.compile(
    r"\bcpu_dispatch_(?:call_pc(?:_pushed)?|pc(?:_from|_paired)?)\s*"
    r"\(\s*[^,]+,\s*(0x[0-9A-Fa-f]+|[0-9]+)[uUlL]*")
_HOST_ALIAS_RE = re.compile(
    r"\bvoid\s+([A-Za-z_]\w*)\s*\(CpuState\s*\*cpu\)\s*;"
    r"[^\n]*?/\*\s*\$([0-9A-Fa-f]{2}):([0-9A-Fa-f]{4})\s+alias\s*\*/")
_PROFILE_MX_RE = re.compile(r"M([01])X([01])$")


@dataclass(frozen=True)
class ModHookDecl:
    """One `mod_hook`, identified by the physical ROM byte it hooks.

    Every execution bank that aliases that byte (the LoROM $80 mirror, the
    HiROM $00/$40/$80/$C0 views) shares one slot, so arming any of its PCs
    arms them all. docs/MOD_HOOK.md.
    """
    slot: int
    offset: int
    function: str
    pcs: tuple          # every aliasing pc24, declaring bank first
    targets: tuple      # sorted target pc16s
    # Expected-byte guards: ((pc24, bytes), ...) for the hooked instruction and
    # every redirect target, taken from the generator's image. Arming refuses
    # (and a later image edit disarms) when the loaded cartridge differs.
    guards: tuple = ()


def guarded_instruction_bytes(rom: bytes, bank: int, pc16: int,
                              widths=None) -> bytes:
    """Expected bytes of the instruction at bank:pc16 for a mod site guard.

    Fixed-length opcodes: the whole instruction. Width-dependent immediates:
    every byte of the widest form that reaches the site -- `widths` is the
    set of instruction lengths the emitted variants decoded there. When the
    variants disagree, or no emitted variant reaches the site (interpreted
    only), the widest possible form is guarded: a narrow reach then also
    checks the next opcode byte, which can only refuse more, never let a
    changed high operand byte through (never under-guard)."""
    from snes65816 import opcode_table, rom_offset
    offset = rom_offset(bank, pc16)
    if offset >= len(rom):
        raise ValueError(f"${bank:02X}:{pc16:04X} lies past the ROM image")
    entry = opcode_table().get(rom[offset])
    if entry is None:
        raise ValueError(f"${bank:02X}:{pc16:04X} opcode ${rom[offset]:02X} "
                         "is not a 65816 instruction")
    length = entry[2]
    if callable(length):
        possible = {length(m, x) for m in (0, 1) for x in (0, 1)}
        seen = {int(w) for w in (widths or ())} & possible
        length = max(seen) if len(seen) == 1 else max(possible)
    if offset + length > len(rom) or (pc16 & 0xFFFF) + length > 0x10000:
        raise ValueError(f"${bank:02X}:{pc16:04X} instruction runs past "
                         "its bank or the ROM image")
    return bytes(rom[offset:offset + length])


def _mod_hook_guards(rom: bytes, pcs: tuple, targets: tuple,
                     widths_by_offset=None) -> tuple:
    from snes65816 import rom_offset
    bank = (pcs[0] >> 16) & 0xFF
    sites = [pcs[0] & 0xFFFFFF] + [(bank << 16) | (t & 0xFFFF) for t in targets]
    widths_by_offset = widths_by_offset or {}
    return tuple((pc24, guarded_instruction_bytes(
                      rom, pc24 >> 16, pc24 & 0xFFFF,
                      widths_by_offset.get(rom_offset(pc24 >> 16, pc24 & 0xFFFF))))
                 for pc24 in sites)


def mod_guard_offsets(decls, operand_offsets) -> set:
    """ROM offsets whose decoded widths decide guard lengths."""
    from snes65816 import rom_offset
    offsets = set(operand_offsets)
    for d in decls:
        bank = (d.pcs[0] >> 16) & 0xFF
        offsets.add(d.offset)
        offsets.update(rom_offset(bank, t & 0xFFFF) for t in d.targets)
    return offsets


def attach_mod_hook_guards(decls, rom: bytes, widths_by_offset) -> list:
    """Recompute each declaration's guards from the widths emission saw."""
    import dataclasses
    return [dataclasses.replace(d, guards=_mod_hook_guards(
                rom, d.pcs, d.targets, widths_by_offset)) for d in decls]


def collect_mod_hooks(cfg_by_bank, rom: bytes | None = None) -> list:
    """Program-wide `mod_hook` table, slots ordered by ROM offset.

    With `rom`, every declaration carries expected-byte guards for its site
    and its redirect targets (beads-8wg.2.291)."""
    from snes65816 import rom_bank_aliases, rom_offset
    by_offset = {}
    for bank in sorted(cfg_by_bank):
        cfg = cfg_by_bank[bank]
        for pc16, function in sorted(getattr(cfg, "mod_hook", {}).items()):
            targets = tuple(sorted(
                t & 0xFFFF for t in cfg.mod_hook_target.get(pc16, ())))
            try:
                offset = rom_offset(bank, pc16)
            except (AssertionError, ValueError):
                raise ValueError(
                    f"mod_hook ${bank:02X}:{pc16:04X} ({function}) is not a "
                    "ROM address; hooks must name compiled ROM code") from None
            pcs = tuple(((b & 0xFF) << 16) | (pc16 & 0xFFFF)
                        for b in (rom_bank_aliases(bank, pc16) or (bank,)))
            previous = by_offset.get(offset)
            if previous is None:
                by_offset[offset] = (function, pcs, targets)
                continue
            if previous[0] != function or previous[2] != targets:
                raise ValueError(
                    f"mod_hook ${bank:02X}:{pc16:04X} ({function}) hooks the "
                    f"same ROM byte as ${previous[1][0]:06X} ({previous[0]}) "
                    "with a different function or targets")
            merged = previous[1] + tuple(pc for pc in pcs
                                         if pc not in previous[1])
            by_offset[offset] = (previous[0], merged, previous[2])
    for function, pcs, _targets in by_offset.values():
        if len(pcs) > 4:   # SNES_MOD_HOOK_MAX_ALIASES in runner/src/mod_hook.h
            raise ValueError(
                f"mod_hook {function} has {len(pcs)} aliasing PCs; the "
                "runtime table holds 4")
    return [ModHookDecl(slot=i, offset=offset, function=v[0], pcs=v[1],
                        targets=v[2],
                        guards=(_mod_hook_guards(rom, v[1], v[2])
                                if rom is not None else ()))
            for i, (offset, v) in enumerate(sorted(by_offset.items()))]


def mod_hooks_for_bank(decls, bank: int) -> dict:
    """emit_function's `mod_hooks` map for one execution bank."""
    result = {}
    for decl in decls:
        for pc24 in decl.pcs:
            if ((pc24 >> 16) & 0xFF) == (bank & 0xFF):
                result[pc24] = (decl.function, decl.slot, decl.targets)
    return result


def emit_mod_hook_table(decls, module_prefix: str | None = None) -> str:
    """mod_hooks_v2.c: the program's hook table, armed flags and dispatcher."""
    lines = [
        "/* Auto-generated by snesrecomp v2 program_emit. Do NOT hand-edit.",
        " *",
        " * cfg `mod_hook` table (docs/MOD_HOOK.md): every declared hook, the",
        " * execution PCs that alias it, its redirect targets and its armed",
        " * flag. Registered with runner/src/mod_hook.c before main(). */",
        "#include \"cpu_state.h\"",
        "#include \"mod_hook.h\"",
        "#include \"program_module.h\"",
    ]
    if module_prefix:
        lines.append(f"#include \"{MODULE_NAMESPACE_HEADER}\"")
    lines.append("")
    for function in sorted({d.function for d in decls}):
        lines.append(f"uint32 {function}(CpuState *cpu, uint32 pc24);")
    lines.append("")
    for d in decls:
        if d.targets:
            values = ", ".join(f"0x{t:04X}u" for t in d.targets)
            lines.append(f"static const uint16 k_mod_hook_targets_{d.slot}[] = "
                         f"{{{values}}};")
        if d.guards:
            rows = ", ".join(
                f"{{ 0x{pc24:06X}u, {len(data)}u, {{ "
                + ", ".join(f"0x{b:02X}" for b in data) + " } }"
                for pc24, data in d.guards)
            lines.append(f"static const SnesModHookGuard "
                         f"k_mod_hook_guards_{d.slot}[] = {{ {rows} }};")
    lines.append("")
    lines.append(f"uint8 g_snes_mod_hook_armed[{len(decls)}];")
    lines.append("const SnesModHookDecl g_snes_mod_hook_table[] = {")
    for d in decls:
        pcs = ", ".join(f"0x{pc:06X}u" for pc in d.pcs)
        targets = (f"k_mod_hook_targets_{d.slot}, {len(d.targets)}u"
                   if d.targets else "NULL, 0u")
        guards = (f"k_mod_hook_guards_{d.slot}, {len(d.guards)}u"
                  if d.guards else "NULL, 0u")
        lines.append(f"  {{ {d.function}, \"{d.function}\", {{{pcs}}}, "
                     f"{len(d.pcs)}u, {targets}, {d.slot}u, {guards} }},")
    lines.extend([
        "};",
        f"const unsigned g_snes_mod_hook_count = {len(decls)}u;",
        "",
        "uint32 snes_mod_hook_dispatch(CpuState *cpu, unsigned slot, uint32 pc24) {",
        "  return snes_mod_hook_invoke(cpu, &g_snes_mod_hook_table[slot], pc24);",
        "}",
        "",
        "SNES_PROGRAM_MODULE_CONSTRUCTOR(snes_mod_hook_register_generated) {",
        f"  snes_mod_hook_register_module(\"{module_prefix or ''}\", g_snes_mod_hook_table,",
        "                                g_snes_mod_hook_count,",
        "                                g_snes_mod_hook_armed);",
        "}",
        "",
    ])
    return "\n".join(lines)


def _operand_sites_for_bank(cfg_by_bank, bank: int, attr: str):
    """`live_operand` / `mod_operand` sites that reach code emitted as `bank`.

    A site names ROM bytes, and code runs (and is emitted) from either bank of
    a mirror pair: Breath of Fire's $80:C6F5 is emitted as $00:C6F5. A site in
    the cfg of this bank or of its mirror applies here, keyed by this bank.
    """
    from snes65816 import rom_bank_mirror
    cfgs = [_cfg_for_bank(cfg_by_bank, bank)]
    mirror = rom_bank_mirror(bank & 0xFF)
    if mirror is not None:
        cfgs.append(cfg_by_bank.get(mirror))
    sites = set()
    seen = set()
    for cfg in cfgs:
        if cfg is None or id(cfg) in seen:
            continue
        seen.add(id(cfg))
        sites.update((bank << 16) | (site & 0xFFFF)
                     for site in getattr(cfg, attr, None) or ())
    return sites or None


def _lorom_mirror_pc24(pc24: int):
    from snes65816 import rom_bank_mirror
    bank = (pc24 >> 16) & 0xFF
    if rom_bank_mirror(bank) is not None:
        return ((bank ^ 0x80) << 16) | (pc24 & 0xFFFF)
    return None


def _architectural_interrupt_pcs(rom: bytes) -> frozenset[int]:
    """Return native/emulation NMI+IRQ vector entries and bank mirrors."""
    vector_base = rom_offset(0, 0xffe0)
    if len(rom) < vector_base + 0x20:
        return frozenset()
    result = set()
    for offset in (0x0A, 0x0E, 0x1A, 0x1E):
        pc = rom[vector_base + offset] | (rom[vector_base + offset + 1] << 8)
        if pc in (0, 0xFFFF):
            continue
        result.add(pc)
        mirror = _lorom_mirror_pc24(pc)
        if mirror is not None:
            result.add(mirror)
    return frozenset(result)


def _cfg_for_bank(cfg_by_bank, bank: int):
    cfg = cfg_by_bank.get(bank & 0xFF)
    if cfg is not None:
        return cfg
    from snes65816 import rom_bank_mirror
    mirror = rom_bank_mirror(bank & 0xFF)
    if (bank & 0xFF) < 0x40 or 0x80 <= (bank & 0xFF) < 0xC0:
        return cfg_by_bank.get(mirror)
    return None


@dataclass(frozen=True)
class EmissionResult:
    emitted_banks: int
    reused_banks: int
    emitted_variants: int
    lle_variants: int


def _alias_headers(parsed, host_alias_header=None):
    """The funcs.h files whose `alias` declarations name host entry points.

    By default the funcs.h beside each cfg directory. A regeneration that is
    about to replace that file passes the replacement instead, so the aliases
    come from the cfg it is generating from rather than from whatever an
    earlier run (or no run, on a fresh checkout) left on disk.
    """
    if host_alias_header is not None:
        return [pathlib.Path(host_alias_header)]
    cfg_dirs = {pathlib.Path(path).resolve().parent for _bank, path, _cfg in parsed}
    return [cfg_dir / "funcs.h" for cfg_dir in sorted(cfg_dirs)]


def _host_aliases(parsed, host_alias_header=None):
    aliases = {}
    for header in _alias_headers(parsed, host_alias_header):
        try:
            source = header.read_text(encoding="utf-8", errors="replace")
        except OSError:
            continue
        for name, bank, pc in _HOST_ALIAS_RE.findall(source):
            aliases[name] = (int(bank, 16) << 16) | int(pc, 16)
    return aliases


def _cfg_name_maps(parsed, host_alias_header=None):
    name_for_pc = {}
    canonical_for_pc = {}
    templates_exact = {}
    templates_any = {}
    cfg_by_bank = {}
    host_aliases = _host_aliases(parsed, host_alias_header)
    claimed_names = set(host_aliases)
    for name, pc24 in sorted(host_aliases.items()):
        name_for_pc[pc24] = name

    for bank, _path, cfg in parsed:
        cfg_by_bank[bank] = cfg
        for entry in cfg.entries:
            pc24 = (bank << 16) | (entry.start & 0xFFFF)
            templates_exact[(pc24, entry.entry_m & 1,
                             entry.entry_x & 1)] = entry
            templates_any.setdefault(pc24, entry)
            canonical_for_pc.setdefault(
                pc24, (entry.entry_m & 1, entry.entry_x & 1))
            if entry.name and entry.name not in claimed_names:
                name_for_pc.setdefault(pc24, entry.name)
                claimed_names.add(entry.name)

    # Cross-bank `name <addr> <friendly>` declarations (cfg_loader only
    # auto-promotes IN-bank name decls into cfg.entries; a decl whose
    # address lives in a different bank than the cfg that declares it stays
    # declaration-only, see cfg_loader.load_bank_cfg). These are naming
    # hints only here -- they never manufacture a root or change what the
    # manifest analyzer considers reachable, unlike v1/v2_regen's
    # cross-bank auto-promote into emit entries.
    #
    # The same PC is frequently named from multiple cfgs (a bank-switch
    # wrapper reached via JSL from several callers, each with its own
    # cross-bank `name` line for documentation). Two DISTINCT PCs can also
    # claim the SAME friendly name -- e.g. a `func Foo <bodyPC>` in the
    # owning bank plus a cross-bank `name <wrapperPC> Foo` in a caller's
    # cfg, where Foo is really a PHB/PHK-wrapper around a differently
    # named body (see CLAUDE.md's wrapper-bypass note and v2_regen.py's
    # "Track friendly-name claims GLOBALLY" comment for the historical
    # background: v2_regen promotes cross-bank names into cfg.entries
    # guarded by the identical first-seen-wins rule implemented here).
    # Emitting two C functions under the same symbol is a hard build
    # break (MSVC C2084 same-TU / LNK2005 cross-TU), so claim names
    # globally and deterministically: first PC to claim a name (by bank
    # order, then by declaration order within a cfg) keeps it; any later,
    # DISTINCT PC that would reuse an already-claimed name falls back to
    # the emitter's synthetic bank_<BB>_<AAAA> name instead of colliding.
    for bank, _path, cfg in parsed:
        for nd in cfg.names:
            pc24 = nd.addr_24 & 0xFFFFFF
            if pc24 in name_for_pc:
                continue
            if not nd.name or nd.name in claimed_names:
                continue
            name_for_pc[pc24] = nd.name
            claimed_names.add(nd.name)
    for bank, _path, cfg in parsed:
        for nd in getattr(cfg, "symbols", ()):
            pc24 = nd.addr_24 & 0xFFFFFF
            if pc24 in name_for_pc:
                continue
            if not nd.name or nd.name in claimed_names:
                continue
            name_for_pc[pc24] = nd.name
            claimed_names.add(nd.name)
    return (name_for_pc, canonical_for_pc, templates_exact,
            templates_any, cfg_by_bank)


def discover_authority_roots(parsed) -> tuple[VariantKey, ...]:
    """Try every width only at declared entries backed by instruction authority.

    This is a discovery probe, not an assertion of valid entry widths. The
    native decoder must reject any path contradicting the assembly boundaries;
    ordinary structural and exit-mode proof requirements still apply.
    """
    from snes65816 import rom_bank_mirror
    starts = set()
    for bank, _path, cfg in parsed:
        for start in cfg.authority_insns:
            starts.add((bank << 16) | start)
            mirror = rom_bank_mirror(bank)
            if start >= 0x8000 and mirror is not None:
                starts.add((mirror << 16) | start)
    return tuple(sorted({
        VariantKey((bank << 16) | entry.start, m, x)
        for bank, _path, cfg in parsed for entry in cfg.entries
        if (bank << 16) | entry.start in starts
        for m in (0, 1) for x in (0, 1)
    }))


def discover_host_roots(parsed, source_roots: Iterable[pathlib.Path],
                        *, excluded_roots=(),
                        host_alias_header=None) -> tuple[VariantKey, ...]:
    """Infer the ROM entry variants called by handwritten host C.

    Host calls are outside the ROM architecture and therefore cannot be found
    by the decoder.  They are nevertheless discoverable build inputs, not
    per-game semantic hints. Generated output and build trees are excluded.
    """
    name_to_entries = defaultdict(list)
    aliases = _host_aliases(parsed, host_alias_header)
    canonical_by_name = {}
    for bank, _path, cfg in parsed:
        for entry in cfg.entries:
            if entry.name:
                canonical_by_name.setdefault(
                    entry.name, (entry.entry_m & 1, entry.entry_x & 1))
                name_to_entries[entry.name].append((
                    (bank << 16) | (entry.start & 0xFFFF),
                    entry.entry_m & 1, entry.entry_x & 1))
    for name, pc24 in aliases.items():
        m, x = canonical_by_name.get(name, (1, 1))
        name_to_entries[name] = [(pc24, m, x)]

    excluded = []
    for root in excluded_roots:
        try:
            excluded.append(pathlib.Path(root).resolve())
        except OSError:
            pass

    roots = set()
    generated_trees = {}
    for source_root in source_roots:
        source_root = pathlib.Path(source_root)
        if not source_root.exists():
            continue
        scan_base = source_root.resolve()
        if source_root.is_file():
            scan_base = scan_base.parent
        paths = [source_root] if source_root.is_file() else source_root.rglob("*.c")
        for path in paths:
            try:
                resolved = path.resolve()
            except OSError:
                continue
            if any(resolved == root or root in resolved.parents
                   for root in excluded):
                continue
            if any(part.lower() in {"build", ".git", "generated", "gen"}
                   for part in resolved.parts):
                continue
            # Renaming an output tree does not make its calls host inputs.
            generated = False
            for parent in resolved.parents:
                if parent != scan_base and scan_base not in parent.parents:
                    break
                if parent not in generated_trees:
                    generated_trees[parent] = (parent / "program_manifest.json").is_file()
                generated |= generated_trees[parent]
            if generated:
                continue
            try:
                source = path.read_text(encoding="utf-8", errors="replace")
            except OSError:
                continue
            for target_text in _HOST_RUNTIME_DISPATCH_RE.findall(source):
                pc24 = int(target_text, 0) & 0xFFFFFF
                roots.update(VariantKey(pc24, m, x)
                             for m in (0, 1) for x in (0, 1))
            for called in _HOST_CALL_RE.findall(source):
                suffix = _SUFFIX_RE.fullmatch(called)
                base = suffix.group(1) if suffix else called
                candidates = name_to_entries.get(base, ())
                if suffix:
                    wanted = (int(suffix.group(2)), int(suffix.group(3)))
                    roots.update(VariantKey(pc24, *wanted)
                                 for pc24, _m, _x in candidates)
                else:
                    # An unsuffixed C shim is an architectural host boundary,
                    # not proof of cfg-canonical widths. NMI/IRQ in particular
                    # preserve the interrupted M/X state. Analyze every live
                    # combination; the emitted wrapper dispatches on runtime
                    # mirrors and tiers an absent exact body to LLE.
                    roots.update(
                        VariantKey(pc24, m, x)
                        for pc24, _canonical_m, _canonical_x in candidates
                        for m in (0, 1) for x in (0, 1))
    return tuple(sorted(roots))


def discover_profile_roots(manifest_paths: Iterable[pathlib.Path],
                           declared_entry_pcs: Iterable[int] = (),
                           force_lle_out: set[int] | None = None,
                           *, expected_rom=None, expected_module=None,
                           legacy_rom=None, historical_paths=()) -> tuple[VariantKey, ...]:
    """Observe -> analyze -> validate. A profile never supplies decoding facts."""
    from .coverage_profile import canonical_pc as rom_pc, execution_pc, load_profiles, pc, promotion_reason
    # Historical builds retain their own capture identities and eligibility
    # checks. Only their analysis seeds and conservative exclusions survive;
    # costs/outcomes are never combined across different executable builds.
    roots = set()
    if historical_paths:
        declared_entry_pcs = tuple(declared_entry_pcs)
    for path in historical_paths:
        roots.update(discover_profile_roots(
            [path], declared_entry_pcs, force_lle_out,
            expected_rom=expected_rom, expected_module=expected_module,
            legacy_rom=legacy_rom))
    profile = load_profiles(manifest_paths, expected_rom=expected_rom,
                            expected_module=expected_module, legacy_rom=legacy_rom)
    mapper = profile.identity.get("mapper")
    canonical = lambda value: execution_pc(value, mapper)
    boundaries = {rom_pc(value, mapper) for value in declared_entry_pcs} if profile.discoveries else set()
    unsafe = {canonical(v) for v in profile.unsafe_targets}
    for row in profile.discoveries:
        if row.get("legacy") and row.get("bail_hits"):
            unsafe.add(canonical(row.get("site_pc24", 0)))
    failed_variants = {
        (canonical(row["target_pc24"]), row.get("entry_mx"))
        for row in profile.discoveries if row.get("bail_hits")
    }
    # A rejected seed can also be reached through a cfg root or another
    # function's static call edge. Excluding it only from this root list
    # does not keep that unsafe body out of the generated closure.
    if force_lle_out is not None:
        for target in unsafe | {target for target, _mx in failed_variants}:
            force_lle_out.add(target)
            if mapper in ("lorom", "superfx", "cx4", "dsp1") and target >> 16 < 0x40 and target & 0xFFFF >= 0x8000:
                force_lle_out.add(target ^ 0x800000)
    qualified = profile.qualified_targets
    if qualified is not None:
        qualified = {canonical(v) for v in qualified}
    for row in profile.discoveries:
        target = pc(row["target_pc24"])
        mx = row.get("entry_mx")
        if canonical(target) in unsafe or (canonical(target), mx) in failed_variants:
            continue
        if promotion_reason(row, (), profile.identity, canonical_boundaries=boundaries) != \
                "candidate_requires_analysis_and_replay":
            continue
        if qualified is not None and canonical(target) not in qualified and force_lle_out is not None:
            force_lle_out.add(target)
            alias = canonical(target)
            force_lle_out.add(alias)
            if mapper in ("lorom", "superfx", "cx4", "dsp1") and alias >> 16 < 0x40 and alias & 0xFFFF >= 0x8000:
                force_lle_out.add(alias ^ 0x800000)
        # A proven mapper alias is one analysis entry, not another generated
        # body. Preserve raw banks in the capture and live PBR at execution;
        # only the ROM-backed analysis seed is canonicalized here.
        roots.add(VariantKey(canonical(target), int(mx[1]), int(mx[3])))
    return tuple(sorted(roots))


def _copy_entry(template, *, name, pc24, m, x) -> BankEntry:
    if template is None:
        return BankEntry(name=name, start=pc24 & 0xFFFF,
                         entry_m=m, entry_x=x)
    return BankEntry(
        name=name,
        start=pc24 & 0xFFFF,
        end=template.end,
        entry_m=m,
        entry_x=x,
        tail_call_pc16=template.tail_call_pc16,
        entry_s_offset=template.entry_s_offset,
    )


def build_emission_entries(manifest: ProgramManifest, parsed,
                           *, enable_hle: bool = True,
                           host_alias_header=None):
    (name_for_pc, canonical_for_pc, templates_exact,
     templates_any, cfg_by_bank) = _cfg_name_maps(parsed, host_alias_header)
    entries_by_bank = defaultdict(list)
    emitted = defaultdict(set)
    all_modes = ((0, 0), (0, 1), (1, 0), (1, 1))

    def materialize(pc24, modes):
        bank = (pc24 >> 16) & 0xFF
        for m, x in modes:
            if (m, x) in emitted[pc24]:
                continue
            template = templates_exact.get(
                (pc24, m, x), templates_any.get(pc24))
            mirror_pc24 = _lorom_mirror_pc24(pc24)
            if template is None and mirror_pc24 is not None:
                template = templates_exact.get(
                    (mirror_pc24, m, x), templates_any.get(mirror_pc24))
            name = name_for_pc.get(
                pc24, f"bank_{bank:02X}_{pc24 & 0xFFFF:04X}")
            entries_by_bank[bank].append(_copy_entry(
                template, name=name, pc24=pc24, m=m, x=x))
            emitted[pc24].add((m, x))

    for key, node in sorted(manifest.nodes.items()):
        bank = (key.pc24 >> 16) & 0xFF
        cfg = _cfg_for_bank(cfg_by_bank, bank)
        pc16 = key.pc24 & 0xFFFF
        has_hle = bool(enable_hle and cfg is not None and (
            pc16 in getattr(cfg, "hle_func", {}) or
            pc16 in getattr(cfg, "hle_spc_upload", ())))
        if node.disposition != NodeDisposition.AOT_ELIGIBLE and not has_hle:
            continue
        # An HLE annotation replaces the architectural boundary, not one
        # decoder specialization of it.  Runtime P.M/P.X can legitimately
        # differ from the mode analysis observed (and the same boundary can
        # be entered through a LoROM execution mirror).  Falling back to LLE
        # for an absent exact slot would execute the ROM body instead of the
        # declared override.  Materialize the tiny HLE shim for every exact
        # M/X combination whenever any live manifest demand reaches it.
        materialize(key.pc24, all_modes if has_hle else ((key.m, key.x),))

    # Declared overrides also cover boundaries only reached at runtime.
    if enable_hle:
        for bank, _path, cfg in parsed:
            declared = set(getattr(cfg, "hle_func", {}))
            declared.update(getattr(cfg, "hle_spc_upload", ()))
            for pc16 in sorted(declared):
                pc24 = ((bank & 0xFF) << 16) | (pc16 & 0xFFFF)
                mirror_pc24 = _lorom_mirror_pc24(pc24)
                if pc24 in emitted or (
                        mirror_pc24 is not None and mirror_pc24 in emitted):
                    continue
                materialize(pc24, all_modes)

    # Every analyzed PC is a known executable entry even when it had no cfg
    # label.  Give it the same deterministic synthetic name used by emission
    # and the dispatch table so cross-boundary branches can resolve to an AOT
    # tail call (or exact LLE fallback) instead of an unresolved-goto trap.
    for pc24 in sorted({key.pc24 for key in manifest.nodes} | set(emitted)):
        name_for_pc.setdefault(
            pc24, f"bank_{(pc24 >> 16) & 0xFF:02X}_{pc24 & 0xFFFF:04X}")

    # Keep each friendly alias bound to its cfg-canonical exact variant even
    # though other exact variants sort lexically before it.
    for bank, entries in entries_by_bank.items():
        from snes65816 import rom_bank_mirror
        mirror_bank = rom_bank_mirror(bank)
        if mirror_bank is None:
            mirror_bank = bank
        entries.sort(key=lambda entry: (
            entry.start & 0xFFFF,
            0 if (entry.entry_m & 1, entry.entry_x & 1) ==
                 canonical_for_pc.get(
                     (bank << 16) | (entry.start & 0xFFFF),
                     canonical_for_pc.get(
                         (mirror_bank << 16) | (entry.start & 0xFFFF)))
                 else 1,
            entry.entry_m & 1, entry.entry_x & 1))
    return entries_by_bank, {
        pc24: frozenset(modes) for pc24, modes in emitted.items()
    }, name_for_pc, cfg_by_bank


def _fnv1a_u32(data: bytes) -> int:
    """FNV-1a over `data`, matching the runtime C `ram_routine_hash`
    (runner/src/snes/interp_bridge.c) so the guard hashes agree."""
    h = 2166136261
    for b in data:
        h = ((h ^ b) * 16777619) & 0xFFFFFFFF
    return h


def _collect_ram_routines(parsed):
    """Deduplicate ram_routine declarations across banks by pc24 (first wins)."""
    seen = {}
    for _bank, _path, cfg in parsed:
        for rr in getattr(cfg, "ram_routines", ()):  # noqa: B009
            seen.setdefault(rr.pc24, rr)
    return [seen[pc] for pc in sorted(seen)]


def emit_dispatch_table(manifest: ProgramManifest, emitted_variants: Mapping,
                        name_for_pc: Mapping[int, str],
                        inline_arg_map: Mapping[int, int],
                        ram_routines=(),
                        module_prefix: str | None = None) -> str:
    known_pcs = sorted({key.pc24 for key in manifest.nodes} |
                       {pc24 for pc24, modes in emitted_variants.items()
                        if modes})

    def base_name(pc24):
        return name_for_pc.get(
            pc24, f"bank_{(pc24 >> 16) & 0xFF:02X}_{pc24 & 0xFFFF:04X}")

    lines = [
        "/* Auto-generated from the authoritative LLE/AOT manifest. */",
        "#include \"cpu_state.h\"",
    ]
    if module_prefix:
        # The table and every body it names live in this module's namespace.
        lines.append(f"#include \"{MODULE_NAMESPACE_HEADER}\"")
    lines.append("")
    for pc24 in known_pcs:
        base = base_name(pc24)
        for m, x in sorted(emitted_variants.get(pc24, ())):
            lines.append(f"RecompReturn {base}_M{m}X{x}(CpuState *cpu);")
    lines.extend(["", "const DispatchEntry g_dispatch_table[] = {"])
    if not known_pcs:
        lines.append("    { 0xFFFFFFu, { NULL, NULL, NULL, NULL }, 0 },")
    for pc24 in known_pcs:
        base = base_name(pc24)
        slots = ["NULL"] * 4
        for m, x in emitted_variants.get(pc24, ()):
            slots[(m << 1) | x] = f"{base}_M{m}X{x}"
        inline_n = inline_arg_map.get(
            pc24, inline_arg_map.get(_lorom_mirror_pc24(pc24), 0))
        lines.append(
            f"    {{ 0x{pc24:06X}u, {{ {', '.join(slots)} }}, "
            f"{inline_n} }},  /* {base} */")
    lines.extend([
        "};",
        "",
        "const unsigned g_dispatch_table_count =",
        "    (unsigned)(sizeof(g_dispatch_table) / sizeof(g_dispatch_table[0]));",
        "",
    ])

    # RAM-routine guards: for a WRAM-resident AOT body ($7E/$7F), runtime
    # dispatch is allowed ONLY when the live WRAM bytes still hash-match the
    # exact snapshot that was recompiled. Any mismatch -> the faithful
    # interpreter floor runs the real bytes (loud fallback). A RAM dispatch row
    # without a matching guard is never bounced to.
    #
    # A single ram_routine blob can expose more than one entry: a declared
    # `ram_routine` seeds its entry, but the analyzer may also materialize an
    # AOT body for a mid-routine resume PC that falls inside the same region
    # (e.g. SMW's $7F812E, a partial OAM clear inside the $7F8000 routine). Emit
    # a guard for EVERY emitted WRAM node, verifying it from its own entry to
    # the end of the covering region (a suffix of the snapshot) so no populated
    # WRAM dispatch row can ever be reached unguarded.
    regions = sorted((rr.pc24, rr.pc24 + len(rr.data), rr.data)
                     for rr in ram_routines)
    guards = []
    for pc24 in sorted(k for k in emitted_variants
                       if ((k >> 16) & 0xFF) in (0x7E, 0x7F)):
        covering = next(((b, e, d) for (b, e, d) in regions if b <= pc24 < e),
                        None)
        if covering is None:
            # An emitted WRAM node with no covering ram_routine cannot have
            # been decoded (no byte source); nothing to guard. Skip defensively.
            continue
        base, end, data = covering
        guards.append((pc24, end - pc24, _fnv1a_u32(data[pc24 - base:])))
    lines.append("const RamRoutineGuard g_ram_routine_guards[] = {")
    if not guards:
        lines.append("    { 0xFFFFFFFFu, 0u, 0u },")
    for pc24, glen, ghash in guards:
        lines.append(
            f"    {{ 0x{pc24:06X}u, {glen}u, 0x{ghash:08X}u }},  "
            f"/* {name_for_pc.get(pc24, '')} */")
    lines.extend([
        "};",
        "",
        "const unsigned g_ram_routine_guard_count =",
        "    (unsigned)(sizeof(g_ram_routine_guards) /"
        " sizeof(g_ram_routine_guards[0]));",
        "",
    ])
    return "\n".join(lines)


_RESUME_FN = re.compile(r'^RecompReturn (\w+)\(CpuState \*cpu\) \{$')
_RESUME_CASE = re.compile(r'/\* aot-resume \$([0-9A-F]{6}) m([01])x([01]) \*/$')


def emit_aot_resume_table(sources: Iterable[pathlib.Path]) -> str:
    """g_aot_resume_table: every instruction a generated variant can resume at
    (the resume switch emit_function writes with --aot-resume), one entry per
    variant that holds it, sorted by (pc24, mx). Collected from the bank
    sources so cached banks count too. Where several variants hold an
    instruction (shared tails, a routine entered mid-way, the same routine
    entered in another mode), the one with the most instructions comes first:
    its CFG follows the code furthest, so it leaves for the interpreter least.
    A suspended frame resumes in its own variant, which the others need not
    match. Empty without the switch."""
    keys_of = defaultdict(list)
    for path in sorted(sources):
        fn = None
        for line in path.read_text().splitlines():
            m = _RESUME_FN.match(line)
            if m:
                fn = m.group(1)
                continue
            c = _RESUME_CASE.search(line)
            if c and fn:
                keys_of[fn].append(
                    (int(c.group(1), 16), (int(c.group(2)) << 1) | int(c.group(3))))
    by_key = defaultdict(list)
    for fn in sorted(keys_of, key=lambda f: (-len(keys_of[f]), f)):
        for key in dict.fromkeys(keys_of[fn]):
            by_key[key].append(fn)
    lines = ["", "/* Compiled resume entries (SNESRECOMP_AOT_RESUME). */"]
    for fn in sorted(keys_of):
        lines.append(f"RecompReturn {fn}(CpuState *cpu);")
    lines.append("const AotResumeEntry g_aot_resume_table[] = {")
    if not by_key:
        lines.append("    { 0xFFFFFFFFu, 0, NULL },")
    count = 0
    for (pc24, mx), fns in sorted(by_key.items()):
        for fn in fns:
            lines.append(f"    {{ 0x{pc24:06X}u, {mx}, {fn} }},")
            count += 1
    lines.extend([
        "};",
        f"const unsigned g_aot_resume_count = {count}u;",
        "",
    ])
    return "\n".join(lines)


def _stable_hash(value) -> str:
    data = json.dumps(value, sort_keys=True, separators=(",", ":")).encode()
    return hashlib.sha256(data).hexdigest()


def _bank_cache_key(bank: int, manifest: ProgramManifest, rom_digest: str,
                    generator_digest: str, config_digest: str,
                    helpers: Mapping, inline_args: Mapping,
                    enable_hle: bool, host_alias_entries: Mapping,
                    shard_threshold_bytes: int, shard_pc_span: int,
                    module_prefix: str | None = None,
                    instruction_blocks: bool = False,
                    region_paced: bool = False,
                    aot_resume: bool = False) -> str:
    nodes = [
        (key.manifest_key, node.digest, node.disposition.value)
        for key, node in sorted(manifest.nodes.items())
        if ((key.pc24 >> 16) & 0xFF) == bank
    ]
    return _stable_hash({
        "format": CACHE_FORMAT_VERSION,
        "bank": bank,
        # Emission reads the ROM bytes themselves. A change that leaves every
        # node, demand and disposition in place (an operand, an opcode of the
        # same length) is otherwise invisible to this key.
        "rom": rom_digest,
        "nodes": nodes,
        "exit_modes": [
            (key.manifest_key, pair[0] & 1, pair[1] & 1)
            for key, pair in sorted(manifest.exit_modes.items())
        ],
        "exit_mode_sets": [
            (key.manifest_key,
             sorted((m & 1, x & 1) for m, x in mode_set))
            for key, mode_set in sorted(manifest.exit_mode_sets.items())
        ],
        "generator": generator_digest,
        "config": config_digest,
        "helpers": sorted((int(k), str(v)) for k, v in helpers.items()),
        "inline_args": sorted((int(k), int(v)) for k, v in inline_args.items()),
        "host_aliases": sorted(
            (name, int(pc24), sorted((int(m), int(x)) for m, x in modes),
             bool(is_interrupt))
            for name, (pc24, modes, is_interrupt)
            in host_alias_entries.items()
            if ((pc24 >> 16) & 0xFF) == bank
        ),
        "hle": bool(enable_hle),
        "instruction_blocks": bool(instruction_blocks),
        "region_paced": bool(region_paced),
        "aot_resume": bool(aot_resume),
        "sharding": [int(shard_threshold_bytes), int(shard_pc_span)],
        "module_prefix": module_prefix or "",
    })


def emit_program(*, rom: bytes, parsed, manifest: ProgramManifest,
                 dispatch_helpers: Mapping, inline_arg_map: Mapping,
                 out_dir: pathlib.Path, manifest_text: str,
                 generator_digest: str, config_digest: str,
                 analysis_input_digest: str,
                 callee_exit_mx: Mapping | None = None,
                 callee_exit_mx_modes: Mapping | None = None,
                 enable_hle: bool = True,
                 instruction_blocks: bool = False,
                 region_paced: bool = False,
                 aot_resume: bool = False,
                 shard_threshold_bytes: int = 4 * 1024 * 1024,
                 shard_pc_span: int = 0x0800,
                 check_link_closure: bool = True,
                 module_id: str = "main",
                 module_prefix: str | None = None,
                 rom_sha256_hex: str | None = None,
                 rom_size: int | None = None,
                 host_alias_header=None) -> EmissionResult:
    validate_module_identity(module_id, module_prefix)
    # Identity of the IMAGE the module was generated from. The caller passes
    # both when its `rom` already carries materialized ram_routine blobs (the
    # runtime verifies the player's file, which never does).
    if rom_sha256_hex is None:
        rom_sha256_hex = hashlib.sha256(rom).hexdigest()
    if rom_size is None:
        rom_size = len(rom)
    entries_by_bank, emitted, name_for_pc, cfg_by_bank = build_emission_entries(
        manifest, parsed, enable_hle=enable_hle,
        host_alias_header=host_alias_header)
    cfg_dirs = sorted({pathlib.Path(path).resolve().parent
                       for _bank, path, _cfg in parsed})
    all_banks = sorted(set(cfg_by_bank) | set(entries_by_bank))
    root_pcs = {key.pc24 for key in manifest.roots}
    interrupt_pcs = _architectural_interrupt_pcs(rom)
    host_alias_entries = {
        name: (pc24, emitted.get(pc24, ()), pc24 in interrupt_pcs)
        for name, pc24 in _host_aliases(parsed, host_alias_header).items()
        if pc24 in root_pcs
    }

    rom_digest = hashlib.sha256(rom).hexdigest()
    mod_hook_decls = collect_mod_hooks(cfg_by_bank, rom)
    mod_operand_offsets = sorted({
        rom_offset(bank, site)
        for bank, cfg in cfg_by_bank.items()
        for site in getattr(cfg, "mod_operand", ())
    })
    live_offsets = {rom_offset(bank, site) for bank, cfg in cfg_by_bank.items()
                    for site in getattr(cfg, "live_operand", ())}
    if live_offsets.intersection(mod_operand_offsets):
        raise ValueError("conflicting live_operand and mod_operand declarations")
    for offset in mod_operand_offsets:
        if offset >= len(rom) or rom[offset] not in {
                0xA9, 0xA2, 0xA0, 0x69, 0xE9, 0x29,
                0x09, 0x49, 0xC9, 0xE0, 0xC0, 0x89}:
            raise ValueError(f"mod_operand ROM offset ${offset:06X} is not "
                             "a supported immediate data instruction")
    # Expected-byte guards (beads-8wg.2.291) cover every operand byte of
    # every width that reaches a site. Emission records the instruction
    # lengths it decoded at each guarded ROM offset; the tables below are
    # written from them after every bank is emitted (or reused with its
    # recorded widths).
    mod_operand_pcs = {
        rom_offset(bank, site): (bank, site)
        for bank, cfg in cfg_by_bank.items()
        for site in getattr(cfg, "mod_operand", ())
    }
    guard_offsets = mod_guard_offsets(mod_hook_decls, mod_operand_offsets)
    guard_pc16s = {pc & 0xFFFF for d in mod_hook_decls for pc in d.pcs}
    guard_pc16s.update(t & 0xFFFF for d in mod_hook_decls for t in d.targets)
    guard_pc16s.update(site & 0xFFFF for _b, site in mod_operand_pcs.values())

    def guard_sites_for_bank(bank):
        sites = set()
        for pc16 in guard_pc16s:
            try:
                if rom_offset(bank, pc16) in guard_offsets:
                    sites.add(((bank & 0xFF) << 16) | pc16)
            except (AssertionError, ValueError):
                continue
        return sites
    widths_by_offset = {}

    def record_widths(bank_widths):
        for offset, lengths in bank_widths.items():
            widths_by_offset.setdefault(int(offset), set()).update(
                int(n) for n in lengths)
    live_cache_path = pathlib.Path(out_dir) / ".snesrecomp-cache.json"
    try:
        old_cache = json.loads(live_cache_path.read_text(encoding="utf-8"))
    except (OSError, ValueError):
        old_cache = {}
    old_bank_keys = old_cache.get("banks", {})
    old_bank_outputs = old_cache.get("bank_outputs", {})
    old_output_hashes = old_cache.get("outputs", {})
    old_bank_symbols = old_cache.get("bank_symbols", {})
    old_bank_widths = old_cache.get("bank_guard_widths", {})
    new_bank_widths = {}
    previous_reads = {}
    source_path = pathlib.Path(out_dir) / "source_reads.json"
    if (manifest.source_reads and old_output_hashes.get(source_path.name)
            and source_path.is_file()
            and hashlib.sha256(source_path.read_bytes()).hexdigest()
                == old_output_hashes[source_path.name]):
        previous_reads = json.loads(source_path.read_text(encoding="utf-8")).get("emitter_nodes", {})
    source_collector = Collector(previous_reads) if manifest.source_reads else None
    new_bank_symbols = {}
    bank_file_header = None
    if module_prefix:
        def bank_file_header(bank):  # noqa: E306 - closure over the prefix
            return (_default_file_header(bank)
                    + f"#include \"{MODULE_NAMESPACE_HEADER}\"\n")

    workspace = AtomicOutputDir(pathlib.Path(out_dir))
    staging = workspace.staging
    assert staging is not None
    emitted_banks = 0
    reused_banks = 0
    new_bank_keys = {}
    new_bank_outputs = {}
    planned_bank_outputs = set()
    if source_collector is not None:
        source_collector.__enter__()
    try:
        clear_decode_cache()
        set_decode_cache_enabled(True)
        set_rom_size(len(rom))
        set_name_resolver(dict(name_for_pc))
        # The same map, unaliased: what each body is really called.
        set_emitted_names(dict(name_for_pc))
        set_force_variant_at({})
        set_declared_exits(cfg_by_bank.values())
        set_valid_variants(emitted, authoritative=True)
        set_trampoline_returns(set())
        set_active_inline_arg_map(dict(inline_arg_map) or None)
        take_unresolved_call_targets()
        take_rejected_call_targets()
        take_trampoline_returns()

        for bank in all_banks:
            cache_key = _bank_cache_key(
                bank, manifest, rom_digest, generator_digest, config_digest,
                dispatch_helpers, inline_arg_map, enable_hle,
                host_alias_entries, shard_threshold_bytes, shard_pc_span,
                module_prefix, instruction_blocks, region_paced, aot_resume)
            new_bank_keys[f"{bank:02X}"] = cache_key
            previous_names = old_bank_outputs.get(f"{bank:02X}", ())
            reusable_output = bool(previous_names) and all(
                old_output_hashes.get(name)
                and (staging / name).is_file()
                and hashlib.sha256((staging / name).read_bytes()).hexdigest()
                    == old_output_hashes[name]
                for name in previous_names)
            # A reused bank contributes its recorded symbols to the module
            # namespace; a cache too old to record them must be re-emitted, or
            # the namespace header would silently omit that bank's symbols.
            previous_symbols = old_bank_symbols.get(f"{bank:02X}")
            previous_widths = old_bank_widths.get(f"{bank:02X}")
            if (old_bank_keys.get(f"{bank:02X}") == cache_key
                    and reusable_output and previous_symbols is not None
                    and previous_widths is not None
                    and (source_collector is None or all(
                        f"{pc:06X}:M{m}X{x}" in previous_reads
                        for pc, modes in emitted.items() if (pc >> 16) == bank
                        for m, x in modes))):
                names = tuple(sorted(previous_names))
                new_bank_outputs[f"{bank:02X}"] = list(names)
                new_bank_symbols[f"{bank:02X}"] = list(previous_symbols)
                new_bank_widths[f"{bank:02X}"] = dict(previous_widths)
                record_widths(previous_widths)
                planned_bank_outputs.update(names)
                reused_banks += 1
                continue

            cfg = _cfg_for_bank(cfg_by_bank, bank)
            indirect_dispatch = {}
            if cfg is not None:
                for directive in getattr(cfg, "indirect_dispatch", ()):
                    indirect_dispatch[(bank << 16) |
                                      (directive["site_pc16"] & 0xFFFF)] = directive
            indirect_call_tables = (
                getattr(cfg, "indirect_call_tables", None)
                if cfg is not None else None)
            terminal_jsr_sites = None
            if cfg is not None and getattr(cfg, "terminal_jsr", None):
                terminal_jsr_sites = {
                    (bank << 16) | (site & 0xFFFF)
                    for site in cfg.terminal_jsr
                }
            noreturn_jsr_sites = None
            if cfg is not None and getattr(cfg, "noreturn_jsr", None):
                noreturn_jsr_sites = {
                    (bank << 16) | (site & 0xFFFF)
                    for site in cfg.noreturn_jsr
                }
            live_operand_sites = _operand_sites_for_bank(
                cfg_by_bank, bank, "live_operand")
            mod_operand_sites = _operand_sites_for_bank(
                cfg_by_bank, bank, "mod_operand")
            entry_hooks = None
            if cfg is not None and getattr(cfg, "entry_hook", None):
                entry_hooks = {
                    (bank << 16) | (pc & 0xFFFF): name
                    for pc, name in cfg.entry_hook.items()
                }
            mod_hooks = mod_hooks_for_bank(mod_hook_decls, bank) or None
            brk_rti_sites = None
            if cfg is not None and getattr(cfg, "brk_rti", None):
                from v2.brk_rti import check_brk_rti_site
                brk_rti_sites = {
                    (bank << 16) | (site & 0xFFFF)
                    for site in cfg.brk_rti
                }
                for site in sorted(brk_rti_sites):
                    check_brk_rti_site(rom, site)
            if indirect_call_tables:
                remapped_tables = dict(indirect_call_tables)
                for site, value in indirect_call_tables.items():
                    site_bank = (site >> 16) & 0xFF
                    if site_bank != bank and _lorom_mirror_pc24(site) == ((bank << 16) | (site & 0xFFFF)):
                        remapped_tables[
                            (bank << 16) | (site & 0xFFFF)] = value
                indirect_call_tables = remapped_tables
            data_regions = (
                list(getattr(cfg, "data_regions", ()) or ())
                if cfg is not None else None)
            if data_regions:
                for region_bank, start, end in tuple(data_regions):
                    if region_bank != bank and _lorom_mirror_pc24((region_bank << 16) | start) == ((bank << 16) | start):
                        data_regions.append((bank, start, end))
            bank_guard_sites = guard_sites_for_bank(bank)
            bank_widths_pc24 = {}
            source = emit_bank(
                rom, bank, entries_by_bank.get(bank, []),
                instruction_blocks=instruction_blocks,
                region_paced=region_paced,
                aot_resume=aot_resume,
                dispatch_helpers=dict(dispatch_helpers) or None,
                indirect_call_tables=indirect_call_tables,
                indirect_dispatch=indirect_dispatch or None,
                terminal_jsr_sites=terminal_jsr_sites,
                noreturn_jsr_sites=noreturn_jsr_sites,
                live_operand_sites=live_operand_sites,
                mod_operand_sites=mod_operand_sites,
                entry_hooks=entry_hooks,
                mod_hooks=mod_hooks,
                brk_rti_sites=brk_rti_sites,
                data_regions=data_regions,
                exclude_ranges=(getattr(cfg, "exclude_ranges", None)
                                if cfg is not None else None),
                callee_exit_mx=dict(callee_exit_mx or {}),
                callee_exit_mx_modes=dict(callee_exit_mx_modes or {}),
                hle_spc_upload=(getattr(cfg, "hle_spc_upload", None)
                                if enable_hle and cfg is not None else None),
                hle_func=(getattr(cfg, "hle_func", None)
                          if enable_hle and cfg is not None else None),
                hle_dispatch=(getattr(cfg, "hle_dispatch", None)
                              if enable_hle and cfg is not None else None),
                inline_arg_map=dict(inline_arg_map) or None,
                declared_entry_pcs=(
                    {entry.start & 0xFFFF for entry in cfg.entries}
                    if cfg is not None else None),
                host_alias_entries=host_alias_entries,
                file_header=(bank_file_header(bank)
                             if bank_file_header else None),
                guard_width_sites=bank_guard_sites,
                guard_width_collector=bank_widths_pc24,
            )
            bank_widths = {}
            for pc24, lengths in bank_widths_pc24.items():
                key = str(rom_offset((pc24 >> 16) & 0xFF, pc24 & 0xFFFF))
                bank_widths.setdefault(key, set()).update(lengths)
            bank_widths = {k: sorted(v) for k, v in sorted(bank_widths.items())}
            new_bank_widths[f"{bank:02X}"] = bank_widths
            record_widths(bank_widths)
            new_bank_symbols[f"{bank:02X}"] = collect_bank_symbols(source)
            symbol_pcs = {
                (entry.name or
                 f"bank_{bank:02X}_{entry.start & 0xFFFF:04X}"):
                    entry.start & 0xFFFF
                for entry in entries_by_bank.get(bank, ())
            }
            symbol_pcs.update({
                name: pc24 & 0xFFFF
                for name, (pc24, _modes, _interrupt)
                in host_alias_entries.items()
                if ((pc24 >> 16) & 0xFF) == bank
            })
            names, _changes = write_bank_translation_units(
                staging, bank, symbol_pcs, source,
                threshold_bytes=max(0, int(shard_threshold_bytes)),
                pc_span=max(0, int(shard_pc_span)))
            new_bank_outputs[f"{bank:02X}"] = list(names)
            planned_bank_outputs.update(names)
            emitted_banks += 1

        planned = {
            *planned_bank_outputs,
            "dispatch_v2.c",
            "unresolved_stubs_v2.c",
            MODULE_DESCRIPTOR_SOURCE,
        }
        if source_collector is not None:
            planned.update({"source_reads.json", "source_reads_v2.c"})
        if mod_hook_decls:
            planned.add(MOD_HOOK_SOURCE)
        if mod_operand_offsets:
            planned.add(MOD_OPERAND_SOURCE)
        if module_prefix:
            planned.add(MODULE_NAMESPACE_HEADER)
            # A prefixed module resolves `#include "funcs.h"` to ITS OWN
            # declarations: the copy beside its translation units wins the
            # quote-include search over the stock module's recomp/funcs.h, so
            # two modules never share one header.
            planned.add("funcs.h")
        else:
            # A module that stopped being prefixed must not leave the old
            # namespace behind: with no include referencing it, a stale header
            # is harmless to the compiler and misleading to a reader.
            for stale_name in (MODULE_NAMESPACE_HEADER, "funcs.h"):
                stale_path = staging / stale_name
                if stale_path.exists():
                    stale_path.unlink()
        # Older game integrations used title-specific generated names such as
        # zelda_00_v2.c. Remove every obsolete generated-v2 translation unit
        # inside the staging tree, never from the live directory in place.
        for stale in staging.glob("*_v2.c"):
            if stale.name not in planned:
                stale.unlink()

        write_if_changed(
            staging / "dispatch_v2.c",
            emit_dispatch_table(manifest, emitted, name_for_pc, inline_arg_map,
                                ram_routines=_collect_ram_routines(parsed),
                                module_prefix=module_prefix) +
            emit_aot_resume_table(staging / name for name in planned_bank_outputs) +
            emit_idle_loop_table(rom[:rom_size]))
        mod_hook_decls = attach_mod_hook_guards(mod_hook_decls, rom,
                                                widths_by_offset)
        mod_operand_guards = {
            offset: guarded_instruction_bytes(rom, bank, site,
                                              widths_by_offset.get(offset))
            for offset, (bank, site) in mod_operand_pcs.items()
        }
        if mod_hook_decls:
            write_if_changed(staging / MOD_HOOK_SOURCE,
                             emit_mod_hook_table(mod_hook_decls, module_prefix))
        if mod_operand_offsets:
            write_if_changed(staging / MOD_OPERAND_SOURCE,
                             emit_mod_operand_table(mod_operand_offsets,
                                                    mod_operand_guards,
                                                    module_prefix))
        write_if_changed(
            staging / "unresolved_stubs_v2.c",
            "/* Manifest-driven generation: unresolved execution remains LLE. */\n")
        write_if_changed(
            staging / MODULE_DESCRIPTOR_SOURCE,
            emit_module_descriptor(module_id, module_prefix, rom_size,
                                   rom_sha256_hex, hashlib.sha256(manifest_text.encode()).hexdigest(),
                                   hashlib.sha256((generator_digest + config_digest + manifest_text).encode()).hexdigest()))
        if module_prefix:
            all_bases = sorted({
                base for bases in new_bank_symbols.values() for base in bases
            } | set(host_alias_entries))
            write_if_changed(staging / MODULE_NAMESPACE_HEADER,
                             emit_module_namespace(module_prefix, all_bases,
                                                   mod_hooks=bool(mod_hook_decls)))
            funcs_sources = [d / "funcs.h" for d in cfg_dirs
                             if (d / "funcs.h").is_file()]
            if not funcs_sources:
                raise ValueError(
                    "a prefixed module needs its own funcs.h beside its cfg "
                    f"files (looked in {', '.join(map(str, cfg_dirs))}); run "
                    "tools/v2_sync_funcs_h.py for that cfg directory first")
            write_if_changed(
                staging / "funcs.h",
                "/* Copied per module by program_emit from "
                f"{funcs_sources[0].name} in the module's cfg directory; the "
                "quote-include search finds this copy before any other "
                "module's header. */\n"
                + funcs_sources[0].read_text(encoding="utf-8",
                                             errors="replace"))
        write_if_changed(staging / "program_manifest.json", manifest_text)
        if source_collector is not None:
            sources = build_source_graph(
                image=rom, image_size=rom_size, native=manifest.source_reads,
                emitter_nodes=source_collector.nodes, emitted=emitted,
                module_id=module_id, module_prefix=module_prefix)
            write_if_changed(staging / "source_reads.json",
                             json.dumps(sources, indent=2, sort_keys=True) + "\n")
            write_if_changed(staging / "source_reads_v2.c", emit_source_metadata(sources))
        # Count analyzed architectural variants, not the additional exact HLE
        # shims synthesized for runtime modes absent from the manifest.  Those
        # shims are required override ABI coverage, not newly discovered AOT
        # work, and must not make the reported LLE count negative.
        emitted_count = sum(
            1 for key in manifest.nodes
            if (key.m, key.x) in emitted.get(key.pc24, ()))
        output_names = sorted(planned | {"program_manifest.json"})
        output_hashes = {
            name: hashlib.sha256((staging / name).read_bytes()).hexdigest()
            for name in output_names
        }
        cache = {
            "format_version": CACHE_FORMAT_VERSION,
            "generator_digest": generator_digest,
            "config_digest": config_digest,
            "analysis_input_digest": analysis_input_digest,
            "banks": new_bank_keys,
            "bank_outputs": new_bank_outputs,
            "bank_symbols": new_bank_symbols,
            "bank_guard_widths": new_bank_widths,
            "module": {"id": module_id, "prefix": module_prefix or ""},
            "outputs": output_hashes,
            "stats": {
                "roots": len(manifest.roots),
                "emitted_variants": emitted_count,
                "lle_variants": len(manifest.nodes) - emitted_count,
                "banks": len(all_banks),
            },
        }
        write_if_changed(
            staging / ".snesrecomp-cache.json",
            json.dumps(cache, indent=2, sort_keys=True) + "\n")
        # Gate the swap, not the caller's next command. Checking staging means
        # a tree that cannot link is never published over one that can: the
        # raise propagates through the `finally` below, which discards
        # staging and leaves the live directory exactly as it was.
        if check_link_closure:
            assert_closed(staging, display_dir=workspace.target)
        workspace.publish()
    finally:
        if source_collector is not None:
            source_collector.__exit__(None, None, None)
        workspace.cleanup()
        clear_decode_cache()

    return EmissionResult(
        emitted_banks=emitted_banks,
        reused_banks=reused_banks,
        emitted_variants=emitted_count,
        lle_variants=len(manifest.nodes) - emitted_count,
    )
