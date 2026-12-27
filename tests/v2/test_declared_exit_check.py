"""A call to a routine whose exit widths a cfg declared checks the live ones.

The code after the call was decoded for the declared widths. The analyzer
cannot check a declaration, so a wrong one must not run instructions of the
wrong length (docs/EXIT_WIDTH_CONTRACTS.md).
"""
import os
from pathlib import Path
import subprocess
from types import SimpleNamespace

import pytest

from _helpers import make_lorom_bank0
from snes65816 import get_rom_mapping, set_rom_mapping, ROM_MAP_LOROM
from v2.codegen import set_declared_exits
from v2.emit_function import emit_function

CALLER = "20 00 90 A9 05 85 10 60"   # JSR $9000; LDA #$05; STA $10; RTS


def _emit(declared, instruction_blocks=True, exits=((1, 1),), hle=()):
    old = get_rom_mapping()
    try:
        set_rom_mapping(ROM_MAP_LOROM)
        set_declared_exits([SimpleNamespace(
            exit_mx_at=[(0, 0x9000, 1, 1)] if declared else [],
            hle_func={pc: "Helper" for pc in hle})])
        rom = make_lorom_bank0({0x8000: bytes.fromhex(CALLER), 0x9000: b"\x60"})
        key = (0x009000, 1, 1)
        return emit_function(
            rom, 0, 0x8000, 1, 1, func_name="Caller", instruction_blocks=instruction_blocks,
            callee_exit_mx={key: exits[0]} if len(exits) == 1 else {},
            callee_exit_mx_modes={key: frozenset(exits)} if len(exits) > 1 else {})
    finally:
        set_declared_exits(())
        set_rom_mapping(old)


@pytest.mark.parametrize("instruction_blocks", [False, True])
def test_only_declared_exits_are_checked(instruction_blocks):
    assert "cpu_declared_exit_miss(cpu, 0x009000u, 0x008003u);" in _emit(True, instruction_blocks)
    assert "cpu_declared_exit_miss" not in _emit(False, instruction_blocks)
    # A host replacement's widths are its own contract.
    assert "cpu_declared_exit_miss" not in _emit(True, instruction_blocks, hle=(0x9000,))


def test_a_declared_set_has_no_fallback_width():
    body = _emit(True, exits=((1, 1), (0, 1)))
    default = body.rsplit("default:", 1)[1]
    assert default.split("}")[0].count("cpu_declared_exit_miss") == 1
    assert "goto" not in default.split("return interp_tier_dispatch_tail")[0]


@pytest.mark.parametrize("instruction_blocks", [False, True])
def test_executed_call_that_returns_other_widths(tmp_path, instruction_blocks):
    import test_hle_func_seam as seam
    compiler = seam._compiler()
    if not compiler:
        pytest.skip("C compiler required")
    harness = seam._HARNESS.split("/* The C helpers.")[0]
    callee = """
static RecompReturn callee(CpuState *cpu) {
  cpu->S = (uint16)(cpu->S + 2); cpu->m_flag = g_exit_m; return RECOMP_RETURN_NORMAL;
}
""" + "".join(f"RecompReturn bank_00_9000_M{m}X{x}(CpuState *cpu) {{ return callee(cpu); }}\n"
              for m in (0, 1) for x in (0, 1))
    main = r'''
static int g_misses;
void cpu_declared_exit_miss(CpuState *cpu, uint32 callee, uint32 next) {
  (void)cpu; g_misses += callee == 0x009000 && next == 0x008003;
}
static void run(CpuState *cpu, int exit_m) {
  memset(cpu, 0, sizeof *cpu); memset(g_ram, 0, sizeof g_ram);
  cpu->ram = g_ram; cpu->S = 0x01FF; cpu->m_flag = 1; cpu->x_flag = 1; cpu->P = 0x30;
  g_exit_m = exit_m; g_other_exits = 0; g_other_target = 0; g_misses = 0; g_recomp_stack_top = 0;
  cpu_push_jsr_return_frame(cpu);
  Caller_M1X1(cpu);
}
int main(void) {
  CpuState cpu;
  run(&cpu, 1);   /* as declared: stays compiled */
  if (g_misses || g_ram[0x10] != 5 || g_other_target == 0x008003) return 1;
  run(&cpu, 0);   /* LDA #$05 would be a three-byte instruction now */
  if (g_misses != 1 || g_ram[0x10] || g_other_target != 0x008003 || g_recomp_stack_top) return 2;
  return 0;
}
'''
    c_file = tmp_path / "exits.c"
    c_file.write_text("static int g_exit_m;\n" + harness + callee + _emit(True, instruction_blocks) + main)
    exe = tmp_path / ("exits.exe" if os.name == "nt" else "exits")
    runner = Path(__file__).resolve().parents[2] / "runner" / "src"
    build = subprocess.run([compiler, "-std=c11", "-O1", "-I", str(runner), str(c_file), "-o", str(exe)],
                           capture_output=True, text=True)
    assert build.returncode == 0, build.stdout + build.stderr
    run = subprocess.run([str(exe)], capture_output=True, text=True)
    assert run.returncode == 0, (run.returncode, run.stdout + run.stderr)
