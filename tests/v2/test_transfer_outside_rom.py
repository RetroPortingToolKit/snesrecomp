"""A compiled JMP/JML/JSR/JSL to an address outside the ROM (code the game copied
to work RAM) must run there, on the interpreter, and never be skipped."""
import os
import pathlib
import shutil
import subprocess

import pytest

import test_callee_stack_cleanup as harness
from _helpers import make_lorom_bank0
from v2 import codegen
from v2.emit_function import emit_function

ROUTINES = {
    "Jml": (0x8000, "5C00207E"),    # JML $7E2000
    "Jmp": (0x8100, "4C0002"),      # JMP $0200
    "Jsr": (0x8200, "200002E860"),  # JSR $0200; INX; RTS
    "Jsl": (0x8300, "2200207EE86B"),  # JSL $7E2000; INX; RTL
    "PastEnd": (0x8400, "5C008024"),  # JML $248000, beyond this ROM
}

RUNTIME = harness._RUNTIME[:harness._RUNTIME.index("RecompReturn interp_tier_dispatch_tail")] + r'''
/* The interpreter runs the target: record it, then return from it. */
static unsigned ran, ran_from_call;
RecompReturn interp_tier_dispatch_tail(CpuState *cpu, uint32 pc,
    uint32 site, uint16 entry_s, uint8 hrv) {
  (void)site; ran = pc; cpu->S = (uint16)(entry_s + hrv); return 0;
}
RecompReturn interp_tier_run_call_frame(CpuState *cpu, uint32 pc,
    uint32 site, uint8 frame, uint32 *ret) {
  (void)site; (void)ret; ran_from_call = pc; cpu->S = (uint16)(cpu->S + frame); return 0;
}
RecompReturn cpu_dispatch_pc_from(CpuState *cpu, uint32 pc,
    uint16 restore, uint32 site) {
  (void)site; other_exits++; other_target = pc; cpu->S = restore; return 0;
}
RecompReturn cpu_unresolved_abandon_balanced(CpuState *cpu, uint32 site,
    uint16 entry_s, uint8 hrv) {
  (void)site; cpu->S = (uint16)(entry_s + hrv); return 0;
}

GENERATED

static int check(const char *name, RecompReturn (*fn)(CpuState *), unsigned frame,
                 unsigned tail, unsigned call) {
  CpuState cpu = {0};
  memset(g_ram, 0, sizeof g_ram);
  cpu.ram = g_ram; cpu.S = 0x1fe0; cpu.host_return_valid = frame; cpu.PB = 0;
  cpu_write16(&cpu, 0, 0x1fe1, 0x1234);
  ran = ran_from_call = 0; other_exits = 0;
  RecompReturn result = fn(&cpu);
  int ok = !result && ran == tail && ran_from_call == call && !other_exits &&
           cpu.S == 0x1fe0 + frame && cpu.X == (call != 0) && !g_recomp_stack_top;
  printf("%s %s: jump %06X call %06X S=%04X X=%X exits=%d\n", ok ? "ok" : "BAD",
         name, ran, ran_from_call, cpu.S, cpu.X, other_exits);
  return ok ? 0 : 1;
}
int main(void) {
  return check("Jml", Jml_M0X0, 3, 0x7E2000, 0) + check("Jmp", Jmp_M0X0, 2, 0x000200, 0) +
         check("Jsr", Jsr_M0X0, 2, 0, 0x000200) + check("Jsl", Jsl_M0X0, 3, 0, 0x7E2000) +
         check("PastEnd", PastEnd_M0X0, 3, 0x248000, 0);
}
'''


@pytest.fixture
def emitted():
    saved = dict(codegen._NAME_RESOLVER), codegen._ROM_SIZE
    codegen.set_name_resolver({})
    codegen.set_rom_size(0x8000)
    try:
        rom = make_lorom_bank0({at: bytes.fromhex(code) for at, code in ROUTINES.values()})
        codegen.take_unresolved_call_targets()
        text = "\n".join(emit_function(rom, 0, at, 0, 0, end=at + len(code) // 2, func_name=name)
                         for name, (at, code) in ROUTINES.items())
        yield text, codegen.take_unresolved_call_targets()
    finally:
        codegen.set_name_resolver(saved[0])
        codegen.set_rom_size(saved[1])


def test_no_body_is_demanded_outside_the_rom(emitted):
    assert not {pc for pc, _, _ in emitted[1]} & {0x7E2000, 0x000200, 0x248000}


def test_target_outside_the_rom_runs_on_the_interpreter(tmp_path, emitted):
    compiler = os.environ.get("CC") or shutil.which("gcc") or shutil.which("cc")
    if not compiler:
        pytest.skip("C compiler required")
    source = tmp_path / "outside_rom.c"
    source.write_text(RUNTIME.replace("GENERATED", emitted[0]), encoding="utf-8")
    repo = pathlib.Path(__file__).resolve().parents[2]
    exe = tmp_path / "outside_rom.exe"
    build = subprocess.run([compiler, "-std=c11", "-O1", "-I", str(repo / "runner/src"),
                            str(source), "-o", str(exe)], capture_output=True, text=True)
    assert build.returncode == 0, build.stderr
    run = subprocess.run([str(exe)], capture_output=True, text=True)
    assert run.returncode == 0, run.stdout + run.stderr
