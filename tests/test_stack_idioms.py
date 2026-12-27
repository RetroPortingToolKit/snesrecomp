"""tools/compile_list/stack_idioms.py: flags compiled routines whose control flow depends on the stack or RAM code.

The ROM and the generated C are synthetic: a LoROM image with a few routines and a src/gen file in the shape the
generator writes (function header, entry trace, block labels and block trace calls)."""
import importlib.util
import pathlib
import struct
import subprocess
import sys

import pytest

CL = pathlib.Path(__file__).resolve().parent.parent / "tools" / "compile_list"


def _load(name):
    spec = importlib.util.spec_from_file_location("compile_list_" + name, CL / (name + ".py"))
    mod = importlib.util.module_from_spec(spec)
    sys.modules[spec.name] = mod
    sys.path.append(str(CL))
    try:
        spec.loader.exec_module(mod)
    finally:
        sys.path.remove(str(CL))
    return mod


si = _load("stack_idioms")

ROUTINES = {
    0x8000: bytes([0x48, 0x68, 0x60]),                # PHA PLA RTS: harmless
    0x8100: bytes([0x83, 0x05, 0x60]),                # STA $05,S: rewrites a caller's frame            (B)
    0x8200: bytes([0x4C, 0x00, 0x03]),                # JMP $0300: code built in RAM                    (D)
    0x8300: bytes([0xA2, 0x00, 0x9A, 0x28, 0x60]),   # LDX #$00 TXS PLP RTS: a stack switch     (E)
    0x8400: bytes([0x7A, 0x7A, 0x6C, 0x00, 0x00]),    # PLY PLY JMP ($0000): caller-frame pull + jump   (C)
}


def rom():
    r = bytearray(0x10000)
    r[0x7FC0 + 0x15] = 0x20
    r[0x7FDC:0x7FDE] = struct.pack("<H", 0xFFFF ^ 0x1234)
    r[0x7FDE:0x7FE0] = struct.pack("<H", 0x1234)
    r[0x7FFC:0x7FFE] = struct.pack("<H", 0x8000)
    for addr, b in ROUTINES.items():
        r[addr - 0x8000:addr - 0x8000 + len(b)] = b
    return bytes(r)


def gen_c(m=1, x=1):
    out = []
    for addr in ROUTINES:
        out += [f"RecompReturn stat_{addr:06X}_M{m}X{x}(CpuState *cpu) {{",
                f"    cpu_trace_func_entry(cpu, 0x{addr:06X}, {m}, {x});",
                f"  L_{addr:04X}_M{m}X{x}:",
                f"    cpu_trace_block(cpu, 0x{addr:06X});", "}", ""]
    return "\n".join(out)


def project(tmp_path):
    (tmp_path / "src" / "gen").mkdir(parents=True)
    (tmp_path / "src" / "gen" / "f.c").write_text(gen_c())
    (tmp_path / "recomp").mkdir()
    sym = "".join(f'\n[[func]]\nname = "stat_{a:06X}"\naddr = "{a & 0xFFFF:x}"\nbank = 0\nemit = true\n' for a in ROUTINES)
    (tmp_path / "recomp" / "symbols.toml").write_text(sym)
    (tmp_path / "game.sfc").write_bytes(rom())
    return tmp_path


def test_scan_finds_rules_b_c_d_e(tmp_path):
    p = project(tmp_path)
    funcs = si.compiled_functions(str(p / "src" / "gen"))
    assert len(funcs) == len(ROUTINES)
    found = si.scan(funcs, si.RomMap(rom()))
    by = {entry: why[0][0] for (_, entry), (_, _, why) in found.items()}
    assert by == {0x8100: "B", 0x8200: "D", 0x8300: "E", 0x8400: "C"}


def test_cli_apply_sets_emit_false_and_is_idempotent(tmp_path):
    p = project(tmp_path)
    run = lambda: subprocess.run([sys.executable, "-I", str(CL / "stack_idioms.py"), str(p), str(p / "game.sfc"), "--apply"],
                                 capture_output=True, text=True, check=True).stdout
    out = run()
    assert "4 routine(s) set to interpreted" in out
    text = (p / "recomp" / "symbols.toml").read_text()
    assert text.count("emit = false") == 4 and text.count("emit = true") == 1
    assert "0 routine(s) set to interpreted" in run()          # nothing left to demote on the next pass


@pytest.mark.parametrize("spelling", ["e83", "0e83", "0E83"])
def test_apply_matches_an_address_below_1000_however_it_is_written(tmp_path, spelling):
    """HiROM code can sit below $1000; a missed match used to add a second, conflicting entry."""
    entry = '[[func]]\nname = "f%d"\naddr = "%s"\nbank = %d\nentry_m = 1\nentry_x = 1\nemit = true\n\n'
    toml = tmp_path / "symbols.toml"
    toml.write_text(entry % (0, "1e83", 0x40) + entry % (1, spelling, 0x40) + entry % (2, spelling, 0x41))
    found = {("f1", 0x400E83): (1, 1, ["E 400E83 pulls the return address"])}
    assert len(si.apply(str(toml), found)) == 1
    text = toml.read_text()
    assert text.count("[[func]]") == 3 and text.count("emit = false") == 1
    assert "emit = false" in text.split("[[func]]")[2]
    assert si.apply(str(toml), found) == [] and toml.read_text() == text


def test_unhandled_mapping_is_not_screened(tmp_path):
    p = project(tmp_path)
    (p / "tiny.sfc").write_bytes(b"\0" * 64)
    out = subprocess.run([sys.executable, "-I", str(CL / "stack_idioms.py"), str(p), str(p / "tiny.sfc"), "--apply"],
                         capture_output=True, text=True, check=True).stdout
    assert "0 routine(s) set to interpreted" in out
