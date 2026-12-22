"""A PLP that restores another M/X than the PHP history predicts leaves the body.

A task switcher pushes P, moves S to the next task's stack and pulls that
task's P (Demon's Crest $80:8295: TCS, PLB, PLP). The code after the PLP was
decoded for the pushed widths, so running it with others executes instructions
of the wrong length.
"""
import os
from pathlib import Path
import subprocess

import pytest

from _helpers import make_lorom_bank0
from snes65816 import get_rom_mapping, set_rom_mapping, ROM_MAP_LOROM
from v2.emit_function import emit_function

# PHP; REP #$20; LDA #$0140; TCS; PLP; CPY #$40; NOP
SWITCH = "08 C2 20 A9 40 01 1B 28 C0 40 EA 60"


def _emit(name, instruction_blocks=True):
    old = get_rom_mapping()
    try:
        set_rom_mapping(ROM_MAP_LOROM)
        rom = make_lorom_bank0({0x8000: bytes.fromhex(SWITCH)})
        return emit_function(rom, 0, 0x8000, 1, 1, func_name=name,
                             instruction_blocks=instruction_blocks)
    finally:
        set_rom_mapping(old)


@pytest.mark.parametrize("instruction_blocks", [False, True])
def test_check_is_between_the_plp_and_its_successor(instruction_blocks):
    body = _emit("Switch", instruction_blocks).split("L_8008_M1X1:", 1)[0]
    pull = body.rindex("cpu_p_to_mirrors")
    check = body.index("if ((cpu->m_flag & 1) != 1 || (cpu->x_flag & 1) != 1)")
    assert pull < check < body.index("goto L_8008_M1X1;")
    # The shadow stack is popped before the hand-over.
    assert body.index("RecompStackPop();", check) < body.index("interp_tier_dispatch_tail", check)


def test_no_check_before_a_return():
    old = get_rom_mapping()
    try:
        set_rom_mapping(ROM_MAP_LOROM)
        rom = make_lorom_bank0({0x8000: bytes.fromhex("08 C2 20 28 60")})  # PHP; REP; PLP; RTS
        body = emit_function(rom, 0, 0x8000, 1, 1, func_name="Leaf")
    finally:
        set_rom_mapping(old)
    assert "PLP restored other widths" not in body


@pytest.mark.parametrize("instruction_blocks", [False, True])
def test_executed_switch_to_a_task_with_other_widths(tmp_path, instruction_blocks):
    import test_hle_func_seam as seam
    compiler = seam._compiler()
    if not compiler:
        pytest.skip("C compiler required")
    main = r'''
static void prepare(CpuState *cpu, uint8 task_p) {
  memset(cpu, 0, sizeof *cpu); memset(g_ram, 0, sizeof g_ram);
  cpu->ram = g_ram; cpu->S = 0x01FF;
  cpu->m_flag = 1; cpu->x_flag = 1; cpu->P = 0x30;
  g_other_exits = 0; g_other_target = 0; g_tc_valid = 0; g_recomp_stack_top = 0;
  cpu_push_jsr_return_frame(cpu);
  g_ram[0x0141] = task_p;
}
int main(void) {
  CpuState cpu;
  prepare(&cpu, 0x20); Switch_M1X1(&cpu);   /* the task runs with X = 0 */
  if (g_other_exits != 1 || g_other_target != 0x008008 || cpu.x_flag || cpu.S != 0x0141 ||
      g_recomp_stack_top != 0) return 1;
  prepare(&cpu, 0x30); Switch_M1X1(&cpu);   /* same widths: stays compiled */
  if (g_other_target == 0x008008) return 2;
  puts("ok");
  return 0;
}
'''
    c_file = tmp_path / "plp.c"
    c_file.write_text(seam._HARNESS.split("/* The C helpers.")[0] + _emit("Switch", instruction_blocks) + main)
    exe = tmp_path / ("plp.exe" if os.name == "nt" else "plp")
    runner = Path(__file__).resolve().parents[2] / "runner" / "src"
    build = subprocess.run([compiler, "-std=c11", "-O1", "-I", str(runner), str(c_file), "-o", str(exe)],
                           capture_output=True, text=True)
    assert build.returncode == 0, build.stdout + build.stderr
    run = subprocess.run([str(exe)], capture_output=True, text=True)
    assert run.returncode == 0, (run.returncode, run.stdout + run.stderr)
