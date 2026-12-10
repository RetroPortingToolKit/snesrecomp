"""Execute aggregate AOT at the last address of the 24-bit bus."""
import pathlib
import subprocess

import pytest

from _helpers import make_lorom_bank0
from test_hle_func_seam import _HARNESS, _compiler
from v2.emit_function import emit_function


def test_aot_word_bus_carry(tmp_path):
    cc = _compiler()
    if not cc:
        pytest.skip("C compiler required")
    support = _HARNESS.split("/* The C helpers.")[0]
    support = support.replace("uint8 g_ram[0x20000];", """
uint8 g_ram[0x1000000];
static unsigned pointer_reads;
""")
    support = support.replace("(void)cpu; (void)bank; return g_ram[addr];", """
  if (!bank && addr >= 0x40 && addr <= 0x42) pointer_reads++;
  return g_ram[((uint32)bank << 16) | addr];""")
    support = support.replace("(void)cpu; (void)bank; g_ram[addr] = v;",
                              "g_ram[((uint32)bank << 16) | addr] = v;")
    cases = [
        # Each read operates with DB=$ff, X=Y=1. Both candidate high bytes differ.
        ("af ff ff ff", "cpu.A == 0xb75d"),          # long
        ("bf fe ff ff", "cpu.A == 0xb75d"),          # long,X
        ("ad ff ff", "cpu.A == 0xb75d"),             # absolute
        ("ae ff ff", "cpu.X == 0xb75d"),             # absolute, index width
        ("b9 fe ff", "cpu.A == 0xb75d"),             # absolute,Y
        ("a7 40", "cpu.A == 0xb75d && pointer_reads == 3"),  # [dp]
        ("b7 43", "cpu.A == 0xb75d"),                # [dp],Y
        ("b2 40", "cpu.A == 0xb75d && pointer_reads == 2"),  # (dp)
        ("a1 3f", "cpu.A == 0xb75d && pointer_reads == 2"),  # (dp,X)
        ("a5 ff", "cpu.A == 0xb733"),                # D=$ff00, bank-local DP wrap
        ("8f ff ff ff", "g_ram[0xffffff] == 0xcd && g_ram[0] == 0xab && g_ram[0xff0000] == 0x16"),
        ("97 43", "g_ram[0xffffff] == 0xcd && g_ram[0] == 0xab && g_ram[0xff0000] == 0x16"),
    ]
    functions, checks = [], []
    for i, (hex_code, assertion) in enumerate(cases):
        code = bytes.fromhex(hex_code) + b"\x60"
        functions.append(emit_function(make_lorom_bank0({0x8000: code}), 0, 0x8000,
                                       0, 0, func_name=f"Probe{i}"))
        checks.append(f"""
    prepare(&cpu);
    cpu.D = {0xff00 if hex_code == 'a5 ff' else 0};
    Probe{i}_M0X0(&cpu);
    if (!({assertion})) {{
        fprintf(stderr, "opcode {hex_code} failed: A=%04x X=%04x reads=%u\\n",
                cpu.A, cpu.X, pointer_reads);
        return 1;
    }}
""")
    main = """
static void prepare(CpuState *cpu) {
    memset(cpu, 0, sizeof *cpu);
    cpu->ram = g_ram;
    cpu->DB = 0xff; cpu->A = 0xabcd; cpu->X = cpu->Y = 1; cpu->S = 0x1ff;
    cpu_p_to_mirrors(cpu);
    cpu_push_jsr_return_frame(cpu);
    g_ram[0xffffff] = 0x5d; g_ram[0] = 0xb7; g_ram[0xff0000] = 0x16;
    g_ram[0xffff] = 0x33; g_ram[0x10000] = 0x77;
    g_ram[0x40] = g_ram[0x41] = g_ram[0x42] = 0xff;
    g_ram[0x43] = 0xfe; g_ram[0x44] = g_ram[0x45] = 0xff;
    pointer_reads = 0;
}
int main(void) {
    CpuState cpu;
""" + "".join(checks) + "return 0; }"
    source = tmp_path / "word.c"
    source.write_text(support + "".join(functions) + main)
    exe = tmp_path / "word"
    include = pathlib.Path(__file__).resolve().parents[2] / "runner/src"
    subprocess.run([cc, "-std=c11", "-O1", "-I", str(include), str(source), "-o", str(exe)],
                   check=True)
    subprocess.run([str(exe)], check=True)
