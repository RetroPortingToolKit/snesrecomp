"""A synthetic two-chip program. Each bank must fetch its own routine."""
import json
from pathlib import Path
import subprocess
import sys

import pytest
from v2.coverage_profile import canonical_pc, execution_pc

from snes65816 import (get_rom_mapping, load_rom, rom_bank_aliases,
                      rom_bank_mirror, rom_offset, set_rom_mapping,
                      vector_table_offset)


@pytest.fixture
def exhirom(tmp_path):
    previous = get_rom_mapping()
    image = bytearray(0x600000)
    image[0xffd5] = 0x31
    image[0xfffd] = 0x90
    image[0x40ffd5] = 0x35
    image[0x40fffd] = 0x80
    # Reset calls a full-bank routine below $8000 on the first chip.
    image[0x408000:0x408005] = bytes.fromhex("223412c060")
    image[0x1234:0x1237] = bytes.fromhex("a92a6b")
    path = tmp_path / "synthetic.smc"
    path.write_bytes(bytes(512) + image)
    try:
        yield path, load_rom(path)
    finally:
        set_rom_mapping(previous)


def test_chip_select_and_bank_aliases(exhirom):
    _, image = exhirom
    assert get_rom_mapping() == "exhirom"
    assert vector_table_offset(image) == 0x40ffe0
    assert rom_offset(0x20, 0x8000) == 0x408000  # 2 MiB tail repeated
    assert rom_offset(0xa0, 0x8000) == 0x208000
    assert rom_bank_aliases(0, 0x8000) == (0, 0x40)
    assert rom_bank_aliases(0x80, 0x8000) == (0x80, 0xc0)
    assert rom_bank_mirror(0) is None
    assert canonical_pc(0x008000, "exhirom") == 0x408000
    assert canonical_pc(0x808000, "exhirom") == 0xc08000
    assert canonical_pc(0x3e8000, "exhirom") == 0x3e8000
    assert execution_pc(0x808000, "exhirom") == 0x808000


def test_second_chip_reset_calls_first_chip(exhirom, tmp_path):
    path, _ = exhirom
    cfg = tmp_path / "cfg"
    cfg.mkdir()
    (cfg / "bank00.cfg").write_text("bank = 00\nauto_vectors\nram_routine 7F8000 M1X1 EA60\n")
    output = tmp_path / "generated"
    tool = Path(__file__).resolve().parents[1] / "tools/v2_emit.py"
    subprocess.run([sys.executable, str(tool), "--rom", str(path),
                    "--cfg-dir", str(cfg), "--out-dir", str(output),
                    "--no-host-root-scan"], check=True)
    nodes = json.loads((output / "program_manifest.json").read_text())["nodes"]
    assert nodes["008000:M1X1"]["disposition"] == "aot_eligible"
    assert nodes["C01234:M1X1"]["disposition"] == "aot_eligible"
    assert nodes["7F8000:M1X1"]["disposition"] == "aot_eligible"
    assert "009000:M1X1" not in nodes  # decoy first-chip reset
