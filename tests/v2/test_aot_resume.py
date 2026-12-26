"""Compiled resume (generate --aot-resume): every region-paced instruction is also an entry."""
import re
from pathlib import Path
import subprocess

import pytest

from _helpers import make_lorom_bank0
from snes65816 import get_rom_mapping, set_rom_mapping, ROM_MAP_LOROM
from v2.emit_function import emit_function
from v2.program_emit import emit_aot_resume_table


def _emit(code, m=1, x=1, **options):
    old = get_rom_mapping()
    try:
        set_rom_mapping(ROM_MAP_LOROM)
        rom = make_lorom_bank0({0x8000: bytes.fromhex(code)})
        return emit_function(rom, 0, 0x8000, m, x, func_name="Case",
                             instruction_blocks=True, region_paced=True, **options)
    finally:
        set_rom_mapping(old)


# LDA $00 / INC A / STA $02 / RTS
_CODE = "A5 00 1A 85 02 60"


def test_every_instruction_is_a_resume_entry():
    source = _emit(_CODE, aot_resume=True)
    assert "cpu_take_aot_resume(&_entry_s, &_hrv)" in source
    cases = re.findall(r"/\* aot-resume \$([0-9A-F]{6}) m1x1 \*/", source)
    assert cases == ["008000", "008002", "008003", "008005"]


def test_off_by_default():
    source = _emit(_CODE)
    assert "cpu_take_aot_resume" not in source
    assert "aot-resume $" not in source
    assert "g_cpu_entry_fn" not in source


def test_prologue_records_its_variant():
    # A deadline unwind records which variant each frame was running.
    source = _emit(_CODE, aot_resume=True)
    assert "g_cpu_entry_fn[g_recomp_stack_top - 1] = Case_M1X1;" in source


def test_setup_host_defines_empty_resume_table(tmp_path):
    from test_hle_func_seam import _compiler
    cc = _compiler()
    if not cc:
        pytest.skip("C compiler required")
    repo = Path(__file__).resolve().parents[2]
    main = tmp_path / "setup.c"
    main.write_text('#include "cpu_state.h"\n'
                    'int main(void) { return g_aot_resume_count || '
                    'g_aot_resume_table[0].fn != 0; }\n')
    exe = tmp_path / "setup.exe"
    subprocess.run([cc, '-std=c11', '-DSNESRECOMP_SETUP_HOST=1',
                    '-I', str(repo / 'runner/src'), str(main),
                    str(repo / 'runner/src/setup_host_dispatch.c'), '-o', str(exe)], check=True)
    subprocess.run([str(exe)], check=True)


def test_mirrored_handback_uses_the_dispatch_identity_provider(tmp_path):
    from test_hle_func_seam import _compiler
    from test_region_pacing import _c_function
    cc = _compiler()
    if not cc:
        pytest.skip('C compiler required')
    repo = Path(__file__).resolve().parents[2]
    bridge = (repo / 'runner/src/snes/interp_bridge.c').read_text(encoding='utf-8')
    source = r'''
#include <stdint.h>
#include <assert.h>
static uint32_t s_aot_resume_skip = 0xffffffffu, target, site;
static int enabled = 1, same, queried;
static int aot_resume_on(void) { return enabled; }
int cpu_dispatch_pc_matches(uint32_t a, uint32_t b) {
  assert(a == target && b == site); queried++; return same;
}
'''
    source += _c_function(bridge, 'aot_resume_note_handback')
    source += r'''
int main(void) {
  target=0x808100; site=0x008100; same=1;
  aot_resume_note_handback(target,site);
  assert(s_aot_resume_skip==target && queried==1);
  s_aot_resume_skip=0xffffffffu; target=0x7e8100; site=0xfe8100; same=0;
  aot_resume_note_handback(target,site);
  assert(s_aot_resume_skip==0xffffffffu && queried==2);
  target=site=0x008100; same=1; enabled=0;
  aot_resume_note_handback(target,site);
  assert(s_aot_resume_skip==0xffffffffu && queried==2);
  return 0;
}
'''
    main = tmp_path / 'handback.c'; main.write_text(source)
    exe = tmp_path / 'handback.exe'
    subprocess.run([cc, '-std=c11', str(main), '-o', str(exe)], check=True)
    subprocess.run([str(exe)], check=True)


def test_needs_region_pacing():
    old = get_rom_mapping()
    try:
        set_rom_mapping(ROM_MAP_LOROM)
        source = emit_function(make_lorom_bank0({0x8000: bytes.fromhex(_CODE)}), 0, 0x8000, 1, 1,
                               func_name="Case", instruction_blocks=True, aot_resume=True)
    finally:
        set_rom_mapping(old)
    assert "cpu_take_aot_resume" not in source


def test_whole_variant_fallback_hands_back_the_resume_point():
    # The prologue's stack-window guard hands the variant to the interpreter;
    # a resumed frame has run past the entry and goes on where it stopped.
    source = _emit(_CODE, aot_resume=True)
    guard = source.index("native-mode pacing only")
    take = source.index("cpu_take_aot_resume")
    resume = source.index("if (_aot_resume) return interp_tier_dispatch_tail(cpu, _aot_resume, _aot_resume,")
    assert take < resume < guard


def test_prologue_look_at_the_return_frame_starts_no_dma():
    # A frame resumed right after a $420B write has a DMA waiting for the next
    # instruction's first fetch. The host's read of the return frame is not a
    # CPU cycle: it puts the request aside and gives it back.
    source = _emit(_CODE, aot_resume=True)
    aside = source.index("uint8 _host_entry_dma = g_cpu_dma_pending; g_cpu_dma_pending = 0;")
    back = source.index("g_cpu_dma_pending = _host_entry_dma;")
    assert aside < source.index("_host_rpcl = cpu_read8") < source.index("_host_rpb = (_hrv == 3)") < back


def test_compiled_instructions_report_themselves():
    source = _emit(_CODE, aot_resume=True)
    for pc16 in ("8000", "8002", "8003", "8005"):
        assert f"cpu_aot_insn_begin(cpu, 0x{pc16}u);" in source


def test_resume_table_lists_every_variant_longest_first(tmp_path):
    a = tmp_path / "a.c"
    a.write_text("RecompReturn Short(CpuState *cpu) {\n"
                 "      case 1u: goto L;  /* aot-resume $008002 m1x1 */\n")
    b = tmp_path / "b.c"
    b.write_text("RecompReturn Long(CpuState *cpu) {\n"
                 "      case 1u: goto L;  /* aot-resume $008000 m1x1 */\n"
                 "      case 2u: goto L;  /* aot-resume $008002 m1x1 */\n")
    table = emit_aot_resume_table([a, b])
    assert "{ 0x008000u, 3, Long }," in table
    # Every variant that holds an instruction is listed, the longest first: a
    # suspended frame resumes in its own variant.
    assert "{ 0x008002u, 3, Long },\n    { 0x008002u, 3, Short }," in table
    assert "g_aot_resume_count = 3u;" in table


@pytest.mark.parametrize("flags,message", [
    (["--aot-resume"], "--aot-resume requires --region-paced"),
])
def test_v2_emit_refuses_resume_without_region_pacing(flags, message, capsys):
    import sys
    from tools import v2_emit
    old = sys.argv
    sys.argv = ["v2_emit", "--rom", "x", "--cfg-dir", "y", "--out-dir", "z", *flags]
    try:
        with pytest.raises(SystemExit):
            v2_emit.main()
    finally:
        sys.argv = old
    assert message in capsys.readouterr().err


def test_generated_resume_after_deadline_and_current_cpu_restore(tmp_path):
    """Execute emitted instructions and the real arm/take/paired APIs.

    The bridge's automatic abandoned-frame discovery is a separate gate;
    this pins the generated prologue/continuation contract it calls.
    """
    from test_region_pacing import _c_function, run_region_cases
    repo = Path(__file__).resolve().parents[2]
    infra = (repo / "runner/src/common_cpu_infra.c").read_text(encoding="utf-8")
    runtime = (repo / "runner/src/cpu_state.c").read_text(encoding="utf-8")
    helpers = r'''
static uint32_t g_aot_resume_pc;
static uint16_t g_aot_resume_entry_s;
static uint8_t g_aot_resume_hrv, g_cpu_entry_hrv[64];
RecompReturn (*g_cpu_entry_fn[64])(CpuState *);
'''
    helpers += _c_function(infra, "cpu_arm_aot_resume")
    helpers += _c_function(infra, "cpu_take_aot_resume")
    helpers += _c_function(runtime, "cpu_dispatch_resume_paired")
    helpers += r'''
void cpu_aot_resume_miss(CpuState *cpu, uint32 key) {
  (void)cpu; (void)key; abort();
}
'''
    helpers += _emit(_CODE, aot_resume=True).replace("Case_M1X1", "ResumeCase_M1X1")
    def instrument(source):
        source = "static unsigned long long resume_deadline;\n" + source
        old = "(void)cpu; return 0;\n}\nint interp_bridge_lle_unwind_pending"
        assert old in source
        return source.replace(old, "return resume_deadline && cpu->master_cycles >= resume_deadline;\n}\nint interp_bridge_lle_unwind_pending")
    main = r'''
  {
    CpuState cpu, expected, suspended;
    static uint8_t expected_memory[sizeof g_ram], suspended_memory[sizeof g_ram];
    const uint8_t code[] = {0xa5,0x00,0x1a,0x85,0x02,0x60};
    prepare(&cpu, code, sizeof code, 1, 1, 0); g_ram[0] = 0x2a;
    ResumeCase_M1X1(&cpu); cpu_mirrors_to_p(&cpu); expected = cpu;
    memcpy(expected_memory, g_ram, sizeof g_ram);
    prepare(&cpu, code, sizeof code, 1, 1, 0); g_ram[0] = 0x2a;
    resume_deadline = 1;
    ResumeCase_M1X1(&cpu);
    if (g_other_exits != 1 || g_other_target != 0x008002 ||
        cpu.A != 0x122a || cpu.S != 0x1fd || g_ram[2] != 0) fails++;
    suspended = cpu; memcpy(suspended_memory, g_ram, sizeof g_ram);
    resume_deadline = 0;
    for (int restored = 0; restored < 2; restored++) {
      cpu = suspended; memcpy(g_ram, suspended_memory, sizeof g_ram);
      g_other_exits = 0;
      cpu_dispatch_resume_paired(&cpu, 0x008002, cpu.S, 2, ResumeCase_M1X1);
      cpu_mirrors_to_p(&cpu);
      if (g_other_exits || cpu.A != expected.A || cpu.S != expected.S ||
          cpu.P != expected.P || cpu.X != expected.X || cpu.Y != expected.Y ||
          cpu.cycles != expected.cycles || cpu.master_cycles != expected.master_cycles ||
          cpu.open_bus != expected.open_bus || memcmp(expected_memory, g_ram, sizeof g_ram)) fails++;
    }
  }
'''
    run_region_cases(tmp_path, cases=[], extra_emitted=helpers, extra_main=main,
                     harness_transform=instrument)


def test_jsr_cross_bank_resume_rtl_uses_hardware_bank_and_stack(tmp_path):
    """PHK; JSR trampoline; JML bank 3; deadline loop; resumed RTL.

    The interpreter supplies the entry and the expected return. Exercise the
    generated body and real resume API, then the bridge's continuation helper.
    The JSR contract describes entry, not how many bytes RTL actually pops.
    """
    from test_region_pacing import _c_function, run_region_cases
    repo = Path(__file__).resolve().parents[2]
    infra = (repo / 'runner/src/common_cpu_infra.c').read_text(encoding='utf-8')
    runtime = (repo / 'runner/src/cpu_state.c').read_text(encoding='utf-8')
    bridge = (repo / 'runner/src/snes/interp_bridge.c').read_text(encoding='utf-8')
    rom = bytearray(0x20000)
    rom[0x19000:0x19006] = bytes.fromhex('A2 03 CA D0 FD 6B')
    old = get_rom_mapping()
    try:
        set_rom_mapping(ROM_MAP_LOROM)
        emitted = emit_function(bytes(rom), 3, 0x9000, 1, 1, func_name='CrossBank',
                                instruction_blocks=True, region_paced=True, aot_resume=True)
    finally:
        set_rom_mapping(old)
    helpers = r'''
static uint32_t g_aot_resume_pc;
static uint16_t g_aot_resume_entry_s;
static uint8_t g_aot_resume_hrv, g_cpu_entry_hrv[64];
RecompReturn (*g_cpu_entry_fn[64])(CpuState *);
'''
    helpers += _c_function(infra, 'cpu_arm_aot_resume')
    helpers += _c_function(infra, 'cpu_take_aot_resume')
    helpers += _c_function(runtime, 'cpu_dispatch_resume_paired')
    definition = bridge.index('static uint32_t aot_resume_return_pc(',
                              bridge.index('static uint32_t aot_resume_return_pc(') + 1)
    helpers += _c_function(bridge[definition:], 'aot_resume_return_pc')
    helpers += 'void cpu_aot_resume_miss(CpuState *cpu, uint32 key) { (void)cpu; (void)key; abort(); }\n'
    helpers += emitted

    def instrument(source):
        source = 'static unsigned long long resume_deadline;\n' + source
        old = '(void)cpu; return 0;\n}\nint interp_bridge_lle_unwind_pending'
        assert old in source
        source = source.replace(old, 'return resume_deadline && cpu->master_cycles >= resume_deadline;\n}\nint interp_bridge_lle_unwind_pending')
        # The fixture's dispatch double must publish PB like the real miss path.
        old = '(void)site; g_other_exits++; g_other_target = pc24; cpu->S = restore;'
        return source.replace(old, old + ' cpu->PB = (uint8)(pc24 >> 16);')

    main = r'''
  {
    const uint8_t program[] = {0x4b,0x20,0x10,0x80,0xea};
    const uint8_t jump[] = {0x5c,0x00,0x90,0x03};
    const uint8_t loop[] = {0xa2,0x03,0xca,0xd0,0xfd,0x6b};
    CpuState memory, native; Interp816 ref = {0};
    prepare(&memory, program, sizeof program, 1, 1, 0); memory.S=0x01ff;
    memcpy(g_ram+0x8010,jump,sizeof jump); memcpy(g_ram+0x9000,loop,sizeof loop);
    ref.mem=&memory; ref.read=reference_read; ref.write=reference_write;
    ref.a=memory.A; ref.x=memory.X; ref.y=memory.Y; ref.sp=memory.S;
    ref.pc=0x8000; ref.k=0; ref.db=memory.DB; ref.dp=memory.D;
    interp816_setFlags(&ref,memory.P); ref.e=false;
    for (unsigned i=0;i<3;i++) interp816_runOpcode(&ref);
    if (ref.k!=3 || ref.pc!=0x9000 || ref.sp!=0x01fc) abort();
    native=memory; native.A=ref.a; native.X=ref.x; native.Y=ref.y;
    native.S=ref.sp; native.PB=ref.k; native.P=interp816_getFlags(&ref);
    native.host_return_valid=2; cpu_p_to_mirrors(&native);
    resume_deadline=1; g_other_exits=0;
    CrossBank_M1X1(&native);
    if (g_other_exits!=1 || g_other_target!=0x039002 || native.X!=3) fails++;
    resume_deadline=native.master_cycles+1; g_other_exits=0;
    cpu_dispatch_resume_paired(&native,0x039002,0x01fc,2,CrossBank_M1X1);
    if (g_other_exits!=1 || g_other_target!=0x039003 || native.X!=2) fails++;
    resume_deadline=0; g_other_exits=0;
    cpu_dispatch_resume_paired(&native,0x039003,0x01fc,2,CrossBank_M1X1);
    cpu_mirrors_to_p(&native);
    while (ref.k!=0 || ref.pc!=0x8004) interp816_runOpcode(&ref);
    uint32_t returned=aot_resume_return_pc(&native,0x01fc,2,0x039002);
    if (returned!=0x008004 || native.S!=ref.sp || native.PB!=ref.k ||
        native.A!=ref.a || native.X!=ref.x || native.Y!=ref.y || native.D!=ref.dp ||
        native.DB!=ref.db || native.P!=interp816_getFlags(&ref)) {
      fprintf(stderr,"cross-bank resumed return=%06x expected=%06x S=%04x/%04x\n",
              returned,((unsigned)ref.k<<16)|ref.pc,native.S,ref.sp); fails++;
    }
  }
'''
    run_region_cases(tmp_path, cases=[], extra_emitted=helpers, extra_main=main,
                     harness_transform=instrument)


def test_resume_walk_binds_actual_pop_instead_of_jsr_width(tmp_path):
    from test_hle_func_seam import _compiler
    from test_region_pacing import _c_function
    cc = _compiler()
    if not cc:
        pytest.skip('C compiler required')
    repo = Path(__file__).resolve().parents[2]
    bridge = (repo / 'runner/src/snes/interp_bridge.c').read_text(encoding='utf-8')
    source = r'''
#include <stdint.h>
#include <string.h>
#include <assert.h>
typedef int RecompReturn;
typedef struct CpuState CpuState;
typedef struct AotResumeRec {
  uint32_t pc; uint16_t s, entry_s; uint8_t hrv;
  RecompReturn (*fn)(CpuState *);
} AotResumeRec;
static RecompReturn (*cpu_entry_frame_fn(int slot))(CpuState *) {
  (void)slot; return NULL;
}
#define AOT_RESUME_RECS 64
static AotResumeRec s_aot_resume[64];
static int s_aot_resume_n, s_interp_bounce_recomp_base;
static int cpu_entry_frame(int slot, uint16_t *entry, uint8_t *hrv, int *tail) {
  if (slot<0 || slot>1) return 0;
  *entry=slot==1 ? 0x1fa : 0x1fd; *hrv=2; *tail=0; return 1;
}
'''
    # Skip the forward declaration when extracting the real implementation.
    at = bridge.index('static void aot_resume_push(', bridge.index('static void aot_resume_push(')+1)
    source += _c_function(bridge[at:], 'aot_resume_push')
    source += _c_function(bridge, 'aot_resume_walk')
    if 'static void aot_resume_note_return(' in bridge:
        source += _c_function(bridge, 'aot_resume_note_return')
    else:
        source += 'static void aot_resume_note_return(uint32_t pc, uint16_t sp) { (void)pc; (void)sp; }\n'
    source += r'''
int main(void) {
  AotResumeRec chain[64];
  aot_resume_walk(1,0x039002,0x1fa,chain,0);
  assert(s_aot_resume_n==2);
  /* The child resumes, yields again at its entry S, and is captured again.
   * Its pending caller must survive even though the bounds are equal. */
  --s_aot_resume_n;
  aot_resume_walk(1,0x039003,0x1fa,chain,0);
  assert(s_aot_resume_n==2);
  --s_aot_resume_n;
  /* An internal return below the child entry cannot bind the parent. */
  aot_resume_note_return(0x039004,0x1f9);
  assert(s_aot_resume_n==1 && !s_aot_resume[0].pc);
  /* PHK plus JSR is consumed by RTL: actual pop is three bytes. */
  aot_resume_note_return(0x008004,0x1fd);
  assert(s_aot_resume_n==1 && s_aot_resume[0].s==0x1fd);
  assert(s_aot_resume[0].pc==0x008004 && s_aot_resume[0].entry_s==0x1fd);
  return 0;
}
'''
    main = tmp_path / 'resume_walk.c'; main.write_text(source)
    exe = tmp_path / 'resume_walk.exe'
    subprocess.run([cc, '-std=c11', str(main), '-o', str(exe)], check=True)
    subprocess.run([str(exe)], check=True)


def _c_definition(source, head):
    """The C definition that starts with `head` (a function returning a function
    pointer, which _c_function's pattern does not cover)."""
    start = source.index(head)
    end = source.index("{", start) + 1
    depth = 1
    while depth:
        depth += (source[end] == "{") - (source[end] == "}")
        end += 1
    return source[start:end] + "\n"


# PHP / REP #$10 / LDX #$1234 / PLP / STX $02 / RTS. Entered with x=1 and with
# x=0 the routine has two variants that share the instruction keys after the
# REP ($8003 and $8006, both m1x0), but the PLP restores the entry's x: the x=1
# variant's STX is 8-bit, the x=0 one's 16-bit.
_PLP_CODE = "08 C2 10 A2 34 12 28 86 02 60"


def test_suspended_frame_resumes_in_its_own_variant(tmp_path):
    """A deadline suspends the x=1 variant at an instruction the x=0 variant
    also holds and the resume table lists first. The bridge records the frame
    (aot_resume_walk) with the variant it ran, and the resume continues there,
    as the uninterrupted run does; continuing in the other variant would not."""
    from test_region_pacing import _c_function, run_region_cases
    repo = Path(__file__).resolve().parents[2]
    infra = (repo / "runner/src/common_cpu_infra.c").read_text(encoding="utf-8")
    runtime = (repo / "runner/src/cpu_state.c").read_text(encoding="utf-8")
    bridge = (repo / "runner/src/snes/interp_bridge.c").read_text(encoding="utf-8")
    narrow = _emit(_PLP_CODE, 1, 1, aot_resume=True)
    wide = _emit(_PLP_CODE, 1, 0, aot_resume=True)
    assert "aot-resume $008003 m1x0" in narrow and "aot-resume $008003 m1x0" in wide
    helpers = r"""
static uint32_t g_aot_resume_pc;
static uint16_t g_aot_resume_entry_s;
static uint8_t g_aot_resume_hrv, g_cpu_entry_hrv[64];
RecompReturn (*g_cpu_entry_fn[64])(CpuState *);
RecompReturn (*cpu_entry_frame_fn(int slot))(CpuState *) { return g_cpu_entry_fn[slot]; }
int cpu_entry_frame(int slot, uint16_t *entry_s, uint8_t *hrv, int *tail) {
  *entry_s = g_cpu_entry_s[slot]; *hrv = 2; *tail = 0; return slot == 0;
}
static int s_interp_bounce_recomp_base;
"""
    helpers += _c_function(infra, "cpu_arm_aot_resume")
    helpers += _c_function(infra, "cpu_take_aot_resume")
    helpers += _c_function(runtime, "cpu_dispatch_resume_paired")
    helpers += r"""
void cpu_aot_resume_miss(CpuState *cpu, uint32 key) {
  (void)cpu; (void)key; abort();
}
"""
    helpers += narrow + wide
    # The table as the program emitter orders it: equal length, so by name.
    helpers += r"""
const AotResumeEntry g_aot_resume_table[] = {
  { 0x008003u, 2, Case_M1X0 }, { 0x008003u, 2, Case_M1X1 },
};
const unsigned g_aot_resume_count = 2u;
static const DispatchEntry *s_program_dispatch;
static const AotResumeEntry *s_program_resumes;
unsigned cpu_aot_resume_count(void) { return g_aot_resume_count; }
static int dispatch_has_rom_mirror(uint32 pc24) { (void)pc24; return 0; }
"""
    rec = bridge[bridge.index("typedef struct AotResumeRec {"):]
    helpers += rec[:rec.index("} AotResumeRec;") + len("} AotResumeRec;")] + "\n"
    helpers += "#define AOT_RESUME_RECS 64\nstatic AotResumeRec s_aot_resume[AOT_RESUME_RECS];\n"
    helpers += "static int s_aot_resume_n;\n"
    helpers += "static void aot_resume_push(const AotResumeRec *chain, int k);\n"
    helpers += _c_function(bridge, "aot_resume_walk")
    helpers += _c_definition(bridge, "static void aot_resume_push(const AotResumeRec *chain, int k) {")
    helpers += _c_definition(runtime, "static const AotResumeEntry *selected_resume_table(")
    for head in ("static RecompReturn (*aot_resume_lookup(", "static RecompReturn (*aot_resume_find(",
                 "RecompReturn (*cpu_aot_resume_fn(", "RecompReturn (*cpu_aot_resume_variant("):
        helpers += _c_definition(runtime, head)

    def instrument(source):
        source = "static int resume_poll_at, resume_polls;\n" + source
        old = "(void)cpu; return 0;\n}\nint interp_bridge_lle_unwind_pending"
        assert old in source
        return source.replace(old, "(void)cpu; return resume_poll_at && ++resume_polls == resume_poll_at;\n}\n"
                              "int interp_bridge_lle_unwind_pending")
    main = r"""
  {
    CpuState cpu, expected, suspended;
    static uint8_t expected_memory[sizeof g_ram], suspended_memory[sizeof g_ram];
    const uint8_t code[] = {0x08,0xc2,0x10,0xa2,0x34,0x12,0x28,0x86,0x02,0x60};
    prepare(&cpu, code, sizeof code, 1, 1, 0);
    Case_M1X1(&cpu); cpu_mirrors_to_p(&cpu); expected = cpu;
    memcpy(expected_memory, g_ram, sizeof g_ram);
    if (g_ram[2] != 0x34 || g_ram[3] != 0 || expected.X != 0x34) fails++;
    /* Polls: the prologue, then $8000, $8001, $8003: suspend before LDX. */
    prepare(&cpu, code, sizeof code, 1, 1, 0);
    resume_poll_at = 4; resume_polls = 0;
    Case_M1X1(&cpu);
    resume_poll_at = 0;
    if (g_other_exits != 1 || g_other_target != 0x008003 || g_recomp_stack_top != 0 ||
        cpu.m_flag != 1 || cpu.x_flag != 0) fails++;
    /* The unwind's record: the frame (popped slot 0) with its variant. */
    s_aot_resume_n = 0;
    AotResumeRec chain[AOT_RESUME_RECS];
    aot_resume_walk(0, 0x008003, cpu.S, chain, 0);
    if (s_aot_resume_n != 1 || s_aot_resume[0].pc != 0x008003 ||
        s_aot_resume[0].fn != Case_M1X1) fails++;
    const AotResumeRec r = s_aot_resume[0];
    /* The instruction alone names the other variant. */
    if (cpu_aot_resume_fn(&cpu, 0x008003) != Case_M1X0 ||
        cpu_aot_resume_variant(&cpu, 0x008003, r.fn) != Case_M1X1 ||
        cpu_aot_resume_variant(&cpu, 0x008006, r.fn) != NULL ||
        cpu_aot_resume_variant(&cpu, 0x008003, NULL) != NULL) fails++;
    suspended = cpu; memcpy(suspended_memory, g_ram, sizeof g_ram);
    g_other_exits = 0;
    cpu_dispatch_resume_paired(&cpu, r.pc, r.entry_s, r.hrv,
                               cpu_aot_resume_variant(&cpu, r.pc, r.fn));
    cpu_mirrors_to_p(&cpu);
    if (g_other_exits || cpu.A != expected.A || cpu.S != expected.S ||
        cpu.P != expected.P || cpu.X != expected.X || cpu.Y != expected.Y ||
        cpu.cycles != expected.cycles || cpu.master_cycles != expected.master_cycles ||
        memcmp(expected_memory, g_ram, sizeof g_ram)) fails++;
    /* The fixture's point: the other variant goes on differently. */
    cpu = suspended; memcpy(g_ram, suspended_memory, sizeof g_ram);
    cpu_dispatch_resume_paired(&cpu, r.pc, r.entry_s, r.hrv, Case_M1X0);
    if (cpu.cycles == expected.cycles) fails++;   /* a 16-bit STX */
  }
"""
    run_region_cases(tmp_path, cases=[], extra_emitted=helpers, extra_main=main,
                     harness_transform=instrument)



def test_frameless_entry_is_opt_in_and_reads_no_stale_frame(tmp_path):
    """Frameless entry (build option SNESRECOMP_AOT_FRAMELESS) is off by default. It
    enters with hrv 0, so an RTS/RTL hands its popped PC back through the LLE
    unwind; a NORMAL return is cpu_dispatch_pc_from's miss restore (S = entry_s
    + frame size, PB = the popped bank), whose frame starts at entry_s + 1."""
    from test_hle_func_seam import _compiler
    from test_region_pacing import _c_function
    cc = _compiler()
    if not cc:
        pytest.skip('C compiler required')
    repo = Path(__file__).resolve().parents[2]
    bridge = (repo / 'runner/src/snes/interp_bridge.c').read_text(encoding='utf-8')
    source = r'''
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <assert.h>
typedef struct { uint8_t *ram; uint16_t S; uint8_t PB; } CpuState;
#ifndef SNESRECOMP_AOT_FRAMELESS
#define SNESRECOMP_AOT_FRAMELESS 0
#endif
#ifndef EXPECT_ON
#define EXPECT_ON 0
#endif
'''
    source += _c_function(bridge, 'aot_resume_frameless_on')
    source += _c_function(bridge, 'aot_frameless_return_pc')
    source += r'''
int main(int argc, char **argv) {
  (void)argc; (void)argv;
  assert(aot_resume_frameless_on() == EXPECT_ON);
  static uint8_t ram[0x2000];
  CpuState cpu = { ram, 0, 0x8F };
  /* Entered at S=$1F00 as entry_s $1EFF; the RTS/RTL popped from $1F00 on. */
  ram[0x1F00] = 0x11; ram[0x1F01] = 0x22; ram[0x1F02] = 0x33;
  cpu.S = 0x1F01;   /* RTS miss restore: entry_s + 2, bank stays */
  assert(aot_frameless_return_pc(&cpu, 0x1F00, 0x1EFF) == 0x8F2212);
  cpu.S = 0x1F02; cpu.PB = 0x33;   /* RTL miss restore: entry_s + 3, PB popped */
  assert(aot_frameless_return_pc(&cpu, 0x1F00, 0x1EFF) == 0x332212);
  cpu.S = 0x1F05;   /* not a miss restore: reported, same frame */
  assert(aot_frameless_return_pc(&cpu, 0x1F00, 0x1EFF) == 0x332212);
  return 0;
}
'''
    main = tmp_path / 'frameless.c'; main.write_text(source)
    exe = tmp_path / 'frameless.exe'
    subprocess.run([cc, '-std=c11', str(main), '-o', str(exe)], check=True)
    subprocess.run([str(exe)], check=True)
    exe_on = tmp_path / 'frameless_on.exe'
    subprocess.run([cc, '-std=c11', '-DSNESRECOMP_AOT_FRAMELESS=1', '-DEXPECT_ON=1',
                    str(main), '-o', str(exe_on)], check=True)
    run = subprocess.run([str(exe_on)], check=True, capture_output=True, text=True)
    assert run.stderr.count('[aot_frameless]') == 1
