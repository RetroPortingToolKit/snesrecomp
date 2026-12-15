"""`expect_bytes`: a cfg pins the ROM bytes a hook or patch relies on, and
generation stops when the ROM differs (docs/MOD_HOOK.md)."""
from pathlib import Path
import sys

import pytest

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "recompiler"))
from snes65816 import ROM_MAP_LOROM, get_rom_mapping, set_rom_mapping  # noqa: E402
from v2.cfg_loader import load_bank_cfg, verify_expected_bytes  # noqa: E402


@pytest.fixture(autouse=True)
def lorom():
    before = get_rom_mapping()
    set_rom_mapping(ROM_MAP_LOROM)
    yield
    set_rom_mapping(before)


def cfg(tmp_path, body, name="bank00.cfg"):
    path = tmp_path / name
    path.write_text("bank = 00\n" + body, encoding="utf-8")
    return path, load_bank_cfg(str(path))


def image():
    rom = bytearray(0x10000)                       # two LoROM banks
    rom[0x0E54:0x0E5A] = bytes.fromhex("080BF400212B")   # $00:8E54
    rom[0x8000:0x8003] = bytes.fromhex("A90100")         # $01:8000
    return bytes(rom)


def test_expect_bytes_parses_hex_bytes_in_the_cfg_bank(tmp_path):
    _, parsed = cfg(tmp_path, "expect_bytes 8E54 08 0B $F4 00\nexpect_bytes 8000 a9\n")
    assert parsed.expect_bytes == [(0x8E54, bytes.fromhex("080BF400")), (0x8000, b"\xA9")]


@pytest.mark.parametrize("line, message", [
    ("expect_bytes 8E54", "needs <pc16> and 1-64 hex bytes"),
    ("expect_bytes 18E54 08", "16-bit PC"),
    ("expect_bytes 8E54 8", "two hex digits"),
    ("expect_bytes 8E54 0G", "two hex digits"),
    ("expect_bytes FFFF 00 00", "past the end of the bank"),
])
def test_malformed_expect_bytes_are_rejected(tmp_path, line, message):
    with pytest.raises(ValueError, match=message):
        cfg(tmp_path, line + "\n")


def test_matching_bytes_pass(tmp_path):
    path0, bank0 = cfg(tmp_path, "expect_bytes 8E54 08 0B F4 00 21 2B\n")
    path1, bank1 = cfg(tmp_path, "bank = 01\nexpect_bytes 8000 A9 01 00\n", "bank01.cfg")
    verify_expected_bytes([(0, path0, bank0), (1, path1, bank1)], image())


def test_a_shifted_routine_is_refused_with_what_the_rom_has(tmp_path):
    path, bank = cfg(tmp_path, "expect_bytes 8E54 F4 00 21 2B\n")
    with pytest.raises(ValueError) as error:
        verify_expected_bytes([(0, path, bank)], image())
    text = str(error.value)
    assert "$00:8E54 expects F4 00 21 2B, the ROM has 08 0B F4 00" in text
    assert str(path) in text


def test_every_mismatch_is_listed(tmp_path):
    path, bank = cfg(tmp_path, "expect_bytes 8E54 00\nexpect_bytes 8E55 00\nexpect_bytes 8E56 F4\n")
    with pytest.raises(ValueError) as error:
        verify_expected_bytes([(0, path, bank)], image())
    assert str(error.value).count("expect_bytes $00:") == 2


def test_bytes_past_the_end_of_the_image_are_a_mismatch(tmp_path):
    path, bank = cfg(tmp_path, "expect_bytes 8000 A9\n")
    with pytest.raises(ValueError, match=r"past the end of the ROM"):
        verify_expected_bytes([(2, path, bank)], image())
