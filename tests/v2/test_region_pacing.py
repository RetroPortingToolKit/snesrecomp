"""ROM-free generated execution vs actual interp816 bus callbacks."""
import os
import re
from pathlib import Path
import subprocess

import pytest

from _helpers import make_lorom_bank0
from snes65816 import get_rom_mapping, set_rom_mapping, ROM_MAP_LOROM
from v2.emit_function import emit_function

REPO = Path(__file__).resolve().parents[2]


def _emit(code, name="Case", m=1, x=1, **options):
    old = get_rom_mapping()
    try:
        set_rom_mapping(ROM_MAP_LOROM)
        rom = make_lorom_bank0({0x8000: bytes.fromhex(code)})
        return emit_function(rom, 0, 0x8000, m, x, func_name=name,
                             instruction_blocks=True, region_paced=True, **options)
    finally:
        set_rom_mapping(old)


def test_region_pacing_requires_instruction_blocks():
    with pytest.raises(ValueError, match="requires instruction-blocks"):
        emit_function(make_lorom_bank0({0x8000: b"\x60"}), 0, 0x8000, 1, 1,
                      region_paced=True)


@pytest.mark.parametrize("code", ["A5 00 60", "BD FF 00 60", "D0 01 EA 60"])
def test_all_region_master_charges_use_origin_credit_api(code):
    source = _emit(code)
    assert "cpu_add_aot_master_cycles(cpu," in source
    assert "cpu->master_cycles +=" not in source


def test_possible_mmio_access_stays_compiled_on_the_io_bus():
    source = _emit("AD 40 21 60")
    block = source.split("L_8000_M1X1:", 1)[1].split("L_8003_M1X1:", 1)[0]
    begin = block.index("interp_bridge_aot_io_begin(cpu,")
    assert begin < block.index("cpu->cycles +=") < block.index("cpu_read8_paced(")
    assert block.index("cpu_read8_paced(") < block.index("interp_bridge_aot_io_end(cpu)")
    assert "MMIO remains authoritative LLE" not in block


def _block(source, m=1, x=1):
    return source.split(f"L_8000_M{m}X{x}:", 1)[1]


def test_io_window_opens_only_when_a_bridge_owns_the_code():
    block = _block(_emit("8D 40 21 60"))
    assert re.search(r"if \(_io_\w+ && !interp_bridge_aot_io_begin\(cpu, [^;]+\)\) \{ RecompStackPop\(\); "
                     r"return interp_tier_dispatch_tail\(", block)


@pytest.mark.parametrize("code", ["BD FF FF 60", "BF FF FF 7E 60", "AF FF FF 7E 60", "B9 FF FF 60", "AD FF FF 60"])
def test_word_crossing_a_bank_keeps_the_interpreter(code):
    """abs, abs,X/Y and long carry a word's high byte into the next bank; the
    compiled accessors and the I/O bus form it inside the bank, so a word at
    $xx:FFFF must fall back before any charge, also when it is plain WRAM."""
    block = _block(_emit(code, m=0), m=0)
    wrap = block.index("& 0xFFFFu) == 0xFFFFu) { RecompStackPop(); return interp_tier_dispatch_tail(")
    assert wrap < block.index("interp_bridge_aot_io_begin(") < block.index("cpu->cycles +=")


@pytest.mark.parametrize("code,m", [("EE 40 21 60", 0), ("48 60", 1), ("20 10 80 60", 1)])
def test_io_fetch_keeps_stack_and_wide_rmw_on_the_interpreter(code, m):
    """16-bit RMW (the interpreter writes the word high byte first) and stack
    operations (a stack in the I/O window) never run on the I/O bus."""
    block = _block(_emit(code, m=m), m=m).split("L_80", 1)[0]
    assert "interp_bridge_aot_io_begin" not in block
    guard = block.index("interp_tier_dispatch_tail")
    assert guard < block.index("cpu->cycles +=")


def test_narrow_rmw_on_io_stays_compiled():
    block = _block(_emit("EE 40 21 60")).split("L_8003_M1X1:", 1)[0]
    assert block.index("interp_bridge_aot_io_begin(") < block.index("cpu_read8_paced(")
    assert block.index("cpu_write8_paced(") < block.index("interp_bridge_aot_io_end(cpu)")


def test_prologue_falls_back_only_when_its_frame_reads_reach_io():
    source = _emit("A9 05 60")
    assert ("if (cpu->emulation || ((_hrv == 2 || _hrv == 3) && (uint16)(_entry_s + _hrv) >= 0x2000u && "
            "(uint16)(_entry_s + 1u) < 0x6000u))") in source
    assert "cpu->S >= 0x1FFBu && cpu->S < 0x6005u)) { RecompStackPop();" not in source.split("L_8000_M1X1:", 1)[0]


def _dispatch_insn(opcode, form, **extra):
    from types import SimpleNamespace
    from v2 import codegen
    return SimpleNamespace(addr=0x008000, operand=0x8100, opcode=opcode, length=3,
                           mnem="JMP" if opcode == 0x7C else "JSR", mode=codegen.INDIR_X,
                           dispatch_entries=(0x009000, 0x009100), dispatch_kind="short",
                           dispatch_call=form == "pointer",
                           dispatch_table_bases=(0x8100,) if form == "pointer" else (),
                           m_flag=1, x_flag=1, **extra)


def _dispatch_lines(insn):
    from v2 import codegen
    variants, authority = codegen._VALID_VARIANTS, codegen._VALID_VARIANTS_AUTHORITATIVE
    names = dict(codegen._NAME_RESOLVER)
    try:
        codegen.set_valid_variants({0x009000: frozenset({(1, 1)}), 0x009100: frozenset({(1, 1)})},
                                   authoritative=True)
        codegen.set_name_resolver({0x009000: "Target", 0x009100: "Target2"})
        return codegen._emit_indirect_dispatch(insn)
    finally:
        codegen.set_valid_variants(variants, authoritative=authority)
        codegen.set_name_resolver(names)


@pytest.mark.parametrize("opcode,cycles", [(0x7C, 6), (0xFC, 8)])
@pytest.mark.parametrize("form", ["index", "pointer"])
def test_resolved_abs_x_table_charges_its_pointer_once(opcode, cycles, form):
    """JMP/JSR (abs,X) with a resolved table: fetch + 2 pointer bytes at their
    region speed (program bank, abs+X) + the internal cycle. When the main
    path reads the pointer itself (JSR's pointer form switches on it), that
    paced read is the charge and the precharge has no table bytes. Lines that
    hand the live pointer to the interpreter stay unpaced, so the interpreter
    charges them once."""
    from v2.region_pacing import plan, mmio_guards
    insn = _dispatch_insn(opcode, form)
    lines = _dispatch_lines(insn)
    precharge, body, prefix = plan(insn, lines, cycles)
    assert prefix == []
    table = precharge.count("(uint16)(0x8100u + cpu->X + ")
    main_reads = [l for l in body if "_paced(" in l and "cpu_read16" in l]
    assert table == (0 if main_reads else 2)
    assert precharge.endswith(" + 6") and precharge.count("cpu_region_speed(") == 3 + table
    for line in body:
        if "interp_tier_" in line:
            assert "_paced(" not in line and "cpu_add_aot_master_cycles" not in line
    if opcode == 0xFC:
        assert sum(l.count("cpu_write8_paced(") for l in body) == 2   # the return frame
        assert mmio_guards(insn) == (None, "cpu->S >= 0x1FFBu && cpu->S < 0x6005u")
    else:
        assert mmio_guards(insn) == (None, None)


def test_terminal_or_live_dispatch_stays_unpaced():
    from v2.region_pacing import plan
    insn = _dispatch_insn(0xFC, "index", dispatch_terminal=True)
    assert plan(insn, _dispatch_lines(insn), 8) is None
    insn = _dispatch_insn(0x7C, "index")
    assert plan(insn, _dispatch_lines(insn), 6, live_operand=True) is None


@pytest.mark.parametrize("code", ["B1 10 60", "02 01 60", "54 7E 7F 60", "FB 60"])
def test_mmio_or_unmodeled_instruction_falls_back_before_charge(code):
    source = _emit(code)
    block = source.split("L_8000_M1X1:", 1)[1]
    guard = block.index("interp_tier_dispatch_tail")
    charge = block.find("cpu->cycles +=")
    assert charge < 0 or guard < charge
    assert "cpu_read16_paced(cpu, 0x00, (uint16)(cpu->D" not in block
    assert "interp_tier_dispatch_balanced" not in source


def _c_function(source, name):
    start = re.search(r"(?m)^(?:static\s+)?(?:inline\s+)?[A-Za-z_]\w*\s+\**" + re.escape(name) + r"\(", source).start()
    brace = source.index("{", start)
    depth = 1
    end = brace + 1
    while depth:
        depth += (source[end] == "{") - (source[end] == "}")
        end += 1
    return source[start:end] + "\n"


def run_region_cases(tmp_path, cases=None, *, extra_main="", extra_emitted="", check_read_counts=False,
                     harness_transform=None):
    import test_hle_func_seam as seam
    compiler = seam._compiler()
    if not compiler:
        pytest.skip("C compiler required")
    runtime = (REPO / "runner/src/cpu_state.c").read_text(encoding="utf-8")
    paced = "static inline bool snes_set_cpu_read_clocked(Snes *snes, bool clocked);\n"
    paced += _c_function(runtime, "is_hw_reg")
    paced += "void (*g_cpu_aot_master_credit_hook)(CpuState *cpu, uint64 clocks);\n"
    paced += "void (*g_cpu_aot_instruction_boundary_hook)(CpuState *cpu);\n"
    paced += "const CpuAotIoBus *g_cpu_aot_io;\nuint64 g_cpu_aot_io_deferred;\n"
    paced += "\n".join(_c_function(runtime, name) for name in (
        "cpu_aot_instruction_boundary", "cpu_add_aot_master_cycles", "cpu_region_speed", "cpu_read8_paced", "cpu_read16_paced",
        "cpu_write8_paced", "cpu_write16_paced"))
    harness = seam._HARNESS.split("/* The C helpers.")[0]
    harness = harness.replace("return g_ram[addr];", "return cpu->open_bus = g_ram[addr];")
    harness = harness.replace("g_ram[addr] = v;", "g_ram[addr] = v; cpu->open_bus = v;")
    harness = harness.replace("g_ram[addr]", "g_ram[(bank == 0x7f ? 0x10000u : 0u) + addr]")
    harness = "static unsigned g_mmio_reads, g_probe_reads[0x40];\n" + harness
    harness = harness.replace(_c_function(harness, "interp_tier_dispatch_tail"), "")
    harness = harness.replace("(void)cpu; (void)bank; return cpu->open_bus",
        "if (bank == 0 && addr >= 0x100 && addr < 0x120) g_probe_reads[addr-0x100]++; "
        "if (bank == 0 && addr >= 0x200 && addr < 0x220) g_probe_reads[addr-0x200+0x20]++; "
        "if ((bank & 0x7f) < 0x40 && addr >= 0x2000 && addr < 0x6000) g_mmio_reads++; return cpu->open_bus")
    extra = r'''
#include "snes/interp816.h"
int snes_frame_counter;
static int g_balanced_calls, s_interp_bounce_owner_depth;
#define FAIL() (fprintf(stderr, "region harness check at line %d failed: exits %d to %06x, cycles %llu, S %04x\n", \
  __LINE__, g_other_exits, (unsigned)g_other_target, (unsigned long long)cpu.cycles, cpu.S), fails++)
static uint64 credited_master;
static void record_credit(CpuState *cpu, uint64 clocks) { (void)cpu; credited_master += clocks; }
int cpu_interrupt_context_active(void) { return 0; }
/* The per-instruction report of region-paced code (interp_bridge.c): no hook here. */
void cpu_aot_insn_begin(const CpuState *cpu, uint32_t pc16) { (void)cpu; (void)pc16; }
/* No DMA waits in these cases. */
uint8 g_cpu_dma_pending;
/* Compiled resume's bookkeeping in the tail helper: nothing resumes here. */
static void aot_resume_note_handback(uint32 target, uint32 site) { (void)target; (void)site; }
static void aot_resume_capture_tail(const CpuState *cpu, uint32 pc, uint16 entry, uint8 hrv) {
  (void)cpu; (void)pc; (void)entry; (void)hrv;
}
RecompReturn interp_tier_dispatch_interrupt(CpuState *cpu, uint32 pc) {
  (void)cpu; (void)pc; return 0;
}
int interp816_opcode_hook(uint32_t address) { (void)address; return 0; }
RecompReturn interp_tier_dispatch_balanced(CpuState *cpu, uint32 pc,
  uint32 site, uint16 entry, uint8 hrv, bool tail) {
  (void)cpu; (void)site; (void)entry; (void)hrv; (void)tail;
  g_other_exits++; g_other_target = pc; g_balanced_calls++; return 0;
}
/* The bridge's I/O bus (interp_bridge.c): here it counts, and charges each
 * data byte at the I/O speed, as the interpreter's bus does for $2140. */
static int g_io_begins, g_io_ends; static uint64 g_io_bytes;
static uint8 io_read8(CpuState *c, uint8 b, uint16 a) { (void)b; (void)a; g_mmio_reads++; g_io_bytes++; return c->open_bus; }
static uint16 io_read16(CpuState *c, uint8 b, uint16 a) { (void)b; (void)a; g_mmio_reads++; g_io_bytes += 2; return c->open_bus; }
static void io_write8(CpuState *c, uint8 b, uint16 a, uint8 v) { (void)c; (void)b; (void)a; (void)v; g_io_bytes++; }
static void io_write16(CpuState *c, uint8 b, uint16 a, uint16 v) { (void)c; (void)b; (void)a; (void)v; g_io_bytes += 2; }
static const CpuAotIoBus io_bus = { io_read8, io_read16, io_write8, io_write16 };
/* As the bridge: no window unless a bridge owns the code (here the owner depth). */
int interp_bridge_aot_io_begin(CpuState *cpu, uint32 fetch, unsigned n) {
  (void)cpu; (void)fetch; (void)n;
  if (!s_interp_bounce_owner_depth) return 0;
  g_io_begins++; g_io_bytes = 0; g_cpu_aot_io_deferred = 0; g_cpu_aot_io = &io_bus; return 1;
}
void interp_bridge_aot_io_end(CpuState *cpu) {
  g_io_ends++; g_cpu_aot_io = NULL; cpu_add_aot_master_cycles(cpu, g_cpu_aot_io_deferred + 6u * g_io_bytes);
}
static unsigned bus_count; static uint64_t bus_master;
static uint8_t reference_read(void *opaque, uint32_t address) {
  bus_count++; bus_master += cpu_region_speed(address);
  return cpu_read8(opaque, address >> 16, (uint16)address);
}
static void reference_write(void *opaque, uint32_t address, uint8_t value) {
  bus_count++; bus_master += cpu_region_speed(address);
  cpu_write8(opaque, address >> 16, (uint16)address, value);
}
static uint8 expected_ram[sizeof g_ram];
static unsigned expected_reads[0x40];
static void prepare(CpuState *cpu, const uint8_t *code, unsigned length,
                    int m, int x, int fast) {
  memset(cpu, 0, sizeof *cpu); memset(g_ram, 0, sizeof g_ram);
  memcpy(g_ram + 0x8000, code, length);
  g_ram[0x0100] = 0x56; g_ram[0x0101] = 0x78;
  g_ram[0x10000] = 0xAB; g_ram[0x10001] = 0xCD; g_ram[0x10002] = 0xEF;
  cpu->ram = g_ram; cpu->S = 0x01FF; cpu->A = 0x1234;
  cpu->X = 1; cpu->Y = 2; cpu->D = 0; cpu->DB = 0x7E;
  cpu->P = (m ? 0x20 : 0) | (x ? 0x10 : 0); cpu_p_to_mirrors(cpu);
  cpu->PB = fast ? 0x80 : 0; g_memsel = fast;
  g_other_exits = 0; g_tc_valid = 0; g_recomp_stack_top = 0; g_mmio_reads = 0; g_balanced_calls = 0;
  credited_master = 0; g_cpu_aot_master_credit_hook = record_credit;
  memset(g_probe_reads, 0, sizeof g_probe_reads);
  cpu_push_jsr_return_frame(cpu);
}
static int check(const char *name, RecompReturn (*fn)(CpuState *),
                 const uint8_t *code, unsigned len, int m, int x, int dp, int fast) {
  CpuState native, memory;
  prepare(&native, code, len, m, x, fast); native.D = dp;
  fn(&native); cpu_mirrors_to_p(&native); memcpy(expected_ram, g_ram, sizeof g_ram);
  memcpy(expected_reads, g_probe_reads, sizeof g_probe_reads);
  if (credited_master != native.master_cycles) {
    fprintf(stderr, "%s native credit missing/doubled\n", name); return 1;
  }
  if (g_other_exits) { fprintf(stderr, "%s unexpectedly fell back at %06x\n", name, g_other_target); return 1; }
  prepare(&memory, code, len, m, x, fast);
  Interp816 ref; memset(&ref, 0, sizeof ref);
  ref.mem = &memory; ref.read = reference_read; ref.write = reference_write;
  ref.a = memory.A; ref.x = memory.X; ref.y = memory.Y; ref.sp = memory.S;
  ref.pc = 0x8000; ref.k = memory.PB; ref.db = memory.DB; ref.dp = dp;
  interp816_setFlags(&ref, memory.P); ref.e = false;
  uint64_t cycles = 0, master = 0;
  for (unsigned n = 0; n < 256 && ref.pc != 1; n++) {
    bus_count = 0; bus_master = 0;
    unsigned c = interp816_runOpcode(&ref);
    cycles += c; master += bus_master + (c > bus_count ? c - bus_count : 0) * 6u;
  }
  if (ref.pc != 1 || native.cycles != cycles || native.master_cycles != master ||
      native.A != ref.a || native.X != ref.x || native.Y != ref.y ||
      native.S != ref.sp || native.D != ref.dp || native.DB != ref.db ||
      native.P != interp816_getFlags(&ref) || native.open_bus != memory.open_bus ||
      credited_master || memcmp(expected_ram, g_ram, sizeof g_ram) ||
      (CHECK_READ_COUNTS && memcmp(expected_reads, g_probe_reads, sizeof g_probe_reads))) {
    fprintf(stderr, "%s failed: cycles %llu/%llu master %llu/%llu S %04x/%04x P %02x/%02x bus %02x/%02x\n", name,
      (unsigned long long)native.cycles, (unsigned long long)cycles,
      (unsigned long long)native.master_cycles, (unsigned long long)master,
      native.S, ref.sp, native.P, interp816_getFlags(&ref), native.open_bus, memory.open_bus);
    return 1;
  }
  return 0;
}
'''
    cases = cases if cases is not None else [
        ("Immediate", "A9 05 EA 60", 1, 1, 0),
        ("Wide", "A9 34 12 EA 60", 0, 0, 0),
        ("Dp", "A5 00 85 04 60", 1, 1, 0x100),
        ("DpPenalty", "A5 00 85 04 60", 1, 1, 0x101),
        ("WideDp", "A5 00 85 04 60", 0, 0, 0x100),
        ("PageRead", "BD FF 00 60", 1, 1, 0),
        ("WideIndex", "BD FF 00 60", 1, 0, 0),
        ("PageStore", "9D FF 00 60", 1, 1, 0),
        ("Rmw", "EE 00 01 60", 1, 1, 0),
        ("WideRmw", "EE 00 01 60", 0, 0, 0),
        ("Stack", "48 68 DA FA 5A 7A 08 28 8B AB 0B 2B 60", 1, 1, 0),
        ("WideStack", "48 68 DA FA 5A 7A 0B 2B 60", 0, 0, 0),
        ("Effective", "F4 34 12 68 68 60", 1, 1, 0),
        ("BranchTaken", "A9 01 D0 01 EA 60", 1, 1, 0),
        ("BranchNotTaken", "A9 00 D0 01 EA 60", 1, 1, 0),
        ("DirectCall", "20 10 80 60 " + "EA " * 12 + "EA 60", 1, 1, 0),
        ("LongCall", "22 20 80 00 60 " + "EA " * 27 + "EA 6B", 1, 1, 0),
    ]
    exits = {(pc, m, x): (m, x) for pc in (0x008010, 0x008020) for m in (0, 1) for x in (0, 1)}
    emitted = "".join(f"RecompReturn bank_00_{pc:04X}_M{m}X{x}(CpuState *cpu);\n"
                      for pc in (0x8010, 0x8020) for m in (0, 1) for x in (0, 1))
    emitted += "".join(_emit(code, name, m, x, callee_exit_mx=exits) for name, code, m, x, dp in cases)
    for name, code, m, x, dp in (case for case in cases if case[0] in {"DirectCall", "LongCall"}):
        rom = make_lorom_bank0({0x8000: bytes.fromhex(code)})
        for m in (0, 1):
            for x in (0, 1):
                pc = 0x8010 if name == "DirectCall" else 0x8020
                emitted += emit_function(rom, 0, pc, m, x, instruction_blocks=True, region_paced=True)
    emitted += _emit("AD 40 21 60", "Mmio") + _emit("A5 00 60", "DpMmio")
    emitted += _emit("BD FF FF 60", "WrapAbsX", 0) + _emit("AF FF FF 7E 60", "WrapLong", 0)
    emitted += _emit("EE 40 21 60", "WideIoRmw", 0) + _emit("48 6B", "PushTop")
    emitted += _emit("A9 05 6B", "Frame3") + _emit("A9 05 60", "Frame2")
    emitted += extra_emitted
    bridge = (REPO / "runner/src/snes/interp_bridge.c").read_text(encoding="utf-8")
    # Compile the actual owner-aware tail helper, rather than a stub that
    # would conceal accidentally starting a new nested interpreter frame.
    tail_helpers = (_c_function(bridge, "interp_tier_dispatch_tail_ex") +
                    _c_function(bridge, "interp_tier_dispatch_tail"))
    timeline = _c_function((REPO / "runner/src/snes/interp_bridge.h").read_text(encoding="utf-8"),
                           "interp_bridge_use_absolute_apu_timeline")
    credit_fixture = r'''
typedef struct { int portTimeValid; } FakeApu;
struct Snes { void *cart; FakeApu *apu; bool cpuReadClocked; };
Snes *g_snes;
static int s_interp_bridge_depth;
static uint64 s_apu_pending_master;
static int timeline_on, extended_on, sa1_on, shared_on;
bool rtl_apu_frame_timeline_active(void) { return timeline_on; }
bool rtl_apu_extended_frame_timing(void) { return extended_on; }
bool cart_has_sa1(void *cart) { (void)cart; return sa1_on; }
int cosim_apu_shared_clock(void) { return shared_on; }
#define SNES_COSIM 1
'''
    credit_fixture += _c_function((REPO / "runner/src/snes/snes.h").read_text(encoding="utf-8"),
                                  "snes_set_cpu_read_clocked")
    credit_fixture += timeline + _c_function(bridge, "bridge_aot_credit_master")
    credit_fixture += "\n#undef SNES_COSIM\n"
    main = ["int main(void) { int fails = 0;"]
    for name, code, m, x, dp in cases:
        values = ",".join(f"0x{b:02x}" for b in bytes.fromhex(code))
        main += [f"{{ const uint8 code[] = {{{values}}};",
                 f' for (int fast=0; fast<2; fast++) fails += check("{name}", {name}_M{m}X{x}, code, sizeof code, {m}, {x}, {dp}, fast); }}']
    main += [r'''
  { CpuState cpu; const uint8 code[] = {0xad,0x40,0x21,0x60};
    /* An I/O access stays compiled: one window on the bridge's bus, its
     * clocks charged once, at the instruction's end. */
    s_interp_bounce_owner_depth = 1;
    prepare(&cpu, code, sizeof code, 1, 1, 0); cpu.DB = 0; g_io_begins = g_io_ends = 0;
    Mmio_M1X1(&cpu);
    if (g_other_exits || g_balanced_calls || g_mmio_reads != 1 || g_io_begins != 1 || g_io_ends != 1 ||
        g_cpu_aot_io || !cpu.cycles || credited_master != cpu.master_cycles) fails++;
    prepare(&cpu, code, sizeof code, 1, 1, 0); cpu.D = 0x2140; g_io_begins = g_io_ends = 0;
    DpMmio_M1X1(&cpu);
    if (g_other_exits || g_mmio_reads != 1 || g_io_begins != 1 || g_io_ends != 1) fails++;
    /* Off the I/O window both stay off the bus. */
    prepare(&cpu, code, sizeof code, 1, 1, 0); g_io_begins = g_io_ends = 0;
    Mmio_M1X1(&cpu);
    if (g_other_exits || g_mmio_reads || g_io_begins || g_io_ends) fails++;
    prepare(&cpu, code, sizeof code, 1, 1, 0); cpu.emulation = 1;
    Mmio_M1X1(&cpu);
    if (cpu.cycles || cpu.master_cycles || g_mmio_reads || g_balanced_calls || g_other_exits != 1) fails++;
    /* A word whose high byte crosses $7E:FFFF goes to the interpreter before
     * any charge (abs,X and long carry into $7F), also off the I/O window. */
    { const uint8 wrap[] = {0xbd,0xff,0xff,0x60};
      prepare(&cpu, wrap, sizeof wrap, 0, 1, 0); cpu.X = 0; g_io_begins = 0;
      WrapAbsX_M0X1(&cpu);
      if (g_other_exits != 1 || g_other_target != 0x008000 || cpu.cycles || g_io_begins) FAIL();
      prepare(&cpu, wrap, sizeof wrap, 0, 1, 0); cpu.X = 1;   /* $7F:0000: no crossing */
      WrapAbsX_M0X1(&cpu);
      if (g_other_exits || !cpu.cycles) FAIL(); }
    { const uint8 wrap[] = {0xaf,0xff,0xff,0x7e,0x60};
      prepare(&cpu, wrap, sizeof wrap, 0, 1, 0); g_io_begins = 0;
      WrapLong_M0X1(&cpu);
      if (g_other_exits != 1 || g_other_target != 0x008000 || cpu.cycles || g_io_begins) FAIL(); }
    /* 16-bit INC $2140 keeps the interpreter: under an owner it unwinds there. */
    { const uint8 rmw[] = {0xee,0x40,0x21,0x60};
      prepare(&cpu, rmw, sizeof rmw, 0, 1, 0); cpu.DB = 0; g_io_begins = 0;
      WideIoRmw_M0X1(&cpu);
      if (g_other_exits != 1 || g_balanced_calls || cpu.cycles || g_io_begins) FAIL(); }
    /* The prologue reads the paired frame (entry S + 1 .. + hrv) unpaced: it
     * falls back only when those bytes reach $2000-$5FFF. */
    { const uint8 rtl[] = {0xa9,0x05,0x6b}, rts[] = {0xa9,0x05,0x60};
      prepare(&cpu, rtl, sizeof rtl, 1, 1, 0); cpu.S = 0x1FFD; cpu.host_return_valid = 3;
      Frame3_M1X1(&cpu);   /* frame $1FFE-$2000 */
      if (g_other_exits != 1 || g_other_target != 0x008000 || cpu.cycles) FAIL();
      prepare(&cpu, rtl, sizeof rtl, 1, 1, 0); cpu.S = 0x1FFC; cpu.host_return_valid = 3;
      Frame3_M1X1(&cpu);   /* frame $1FFD-$1FFF: the body runs compiled; the RTL's own guard hands it back */
      if (g_other_exits != 1 || g_other_target != 0x008002 || cpu.cycles != 2 || cpu.S != 0x1FFC) FAIL();
      prepare(&cpu, rts, sizeof rts, 1, 1, 0); cpu.S = 0x5FFE; cpu.host_return_valid = 2;
      Frame2_M1X1(&cpu);   /* frame $5FFF-$6000 */
      if (g_other_exits != 1 || cpu.cycles) FAIL();
      prepare(&cpu, rts, sizeof rts, 1, 1, 0); cpu.S = 0x5FFF; cpu.host_return_valid = 2;
      Frame2_M1X1(&cpu);   /* frame $6000-$6001: as above, up to the RTS's guard */
      if (g_other_exits != 1 || g_other_target != 0x008002 || cpu.cycles != 2) FAIL();
      prepare(&cpu, rts, sizeof rts, 1, 1, 0); cpu.S = 0xFFFF; cpu.host_return_valid = 2;
      Frame2_M1X1(&cpu);   /* frame wraps to $0000-$0001 in bank 0: all compiled */
      if (g_other_exits || cpu.cycles != 8 || cpu.S != 0x0001) FAIL(); }
    /* Dispatch ABI (hrv 0) with S at $1FFE: the prologue samples nothing and
     * stays compiled; the PHA's own stack guard hands it back before charging. */
    { const uint8 pha[] = {0x48,0x6b};
      prepare(&cpu, pha, sizeof pha, 1, 1, 0); cpu.S = 0x1FFE; cpu.host_return_valid = 0;
      PushTop_M1X1(&cpu);
      if (g_other_exits != 1 || g_other_target != 0x008000 || cpu.cycles || cpu.S != 0x1FFE) FAIL(); }
    s_interp_bounce_owner_depth = 0;
    /* No bridge owns the code: the window stays shut and the instruction runs
     * interpreted through the balanced dispatch, as on main. */
    prepare(&cpu, code, sizeof code, 1, 1, 0); cpu.DB = 0; g_io_begins = g_io_ends = 0;
    Mmio_M1X1(&cpu);
    if (g_balanced_calls != 1 || g_other_target != 0x008000 || g_io_begins || g_mmio_reads || cpu.cycles) FAIL();
    { const uint8 rmw[] = {0xee,0x40,0x21,0x60};
      prepare(&cpu, rmw, sizeof rmw, 0, 1, 0); cpu.DB = 0;
      WideIoRmw_M0X1(&cpu);
      if (g_balanced_calls != 1 || cpu.cycles) FAIL(); }
  }
  { CpuState cpu; memset(&cpu, 0, sizeof cpu);
    FakeApu apu = {0}; Snes snes = {0, &apu}; g_snes = &snes;
    g_cpu_aot_master_credit_hook = bridge_aot_credit_master;
    s_interp_bridge_depth = 1; s_apu_pending_master = 0;
    cpu_add_aot_master_cycles(&cpu, 11);       /* outer AOT instruction */
    cpu.master_cycles += 7; s_apu_pending_master += 7; /* nested LLE opcode */
    s_interp_bridge_depth = 2;
    cpu_add_aot_master_cycles(&cpu, 13);       /* nested AOT instruction */
    s_interp_bridge_depth = 1;
    if (cpu.master_cycles != 31 || s_apu_pending_master != 31) fails++;
    s_interp_bridge_depth = 0; cpu_add_aot_master_cycles(&cpu, 5);
    if (s_apu_pending_master != 31) fails++;
    s_interp_bridge_depth = 1; g_snes = NULL; cpu_add_aot_master_cycles(&cpu, 5);
    if (s_apu_pending_master != 31) fails++;
    g_snes = &snes; timeline_on = 1; sa1_on = 1; s_apu_pending_master = 0;
    cpu_add_aot_master_cycles(&cpu, 6); /* existing SA-1 absolute clock */
    if (s_apu_pending_master) fails++;
    sa1_on = 0; extended_on = 1; apu.portTimeValid = 1;
    cpu_add_aot_master_cycles(&cpu, 6); /* absolute mode still schedules sync */
    if (s_apu_pending_master != 6) fails++;
    timeline_on = 0; cpu_add_aot_master_cycles(&cpu, 7);
    if (s_apu_pending_master != 13) fails++;
    shared_on = 1; cpu_add_aot_master_cycles(&cpu, 8);
    if (s_apu_pending_master != 13) fails++;
    g_cpu_aot_master_credit_hook = NULL;
    /* Real #247 scope helper must restore both unclocked and nested reads. */
    snes.cpuReadClocked = false;
    cpu_read8_paced(&cpu, 0, 0x4212);
    if (snes.cpuReadClocked) fails++;
    snes.cpuReadClocked = true;
    cpu_read16_paced(&cpu, 0, 0x4212);
    if (!snes.cpuReadClocked) fails++;
    uint64 before = cpu.master_cycles; cpu_add_aot_master_cycles(&cpu, 9);
    if (cpu.master_cycles != before + 9 || s_apu_pending_master != 13) fails++;
  }
''']
    main += [extra_main]
    main += [f'if (!fails) puts("{len(cases) * 2} synthetic native/interpreter timing cases passed"); return fails != 0; }}']
    c_file = tmp_path / "region.c"
    source = f"#define CHECK_READ_COUNTS {int(check_read_counts)}\n" + harness + paced + extra + tail_helpers + credit_fixture + emitted + "\n".join(main)
    c_file.write_text(harness_transform(source) if harness_transform else source)
    exe = tmp_path / ("region.exe" if os.name == "nt" else "region")
    build = subprocess.run([compiler, "-std=c11", "-O1", "-I", str(REPO / "runner/src"),
                            str(c_file), str(REPO / "runner/src/snes/interp816.c"), "-o", str(exe)],
                           capture_output=True, text=True)
    assert build.returncode == 0, build.stdout + build.stderr
    run = subprocess.run([str(exe)], capture_output=True, text=True)
    assert run.returncode == 0, run.stdout + run.stderr
    assert f"{len(cases) * 2} synthetic" in run.stdout


def test_executed_native_pacing_matches_interpreter_bus_costs(tmp_path):
    run_region_cases(tmp_path)
