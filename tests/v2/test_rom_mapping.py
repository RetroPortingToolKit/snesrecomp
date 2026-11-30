from snes65816 import (
    ROM_MAP_HIROM,
    ROM_MAP_LOROM,
    detect_rom_mapping,
    get_rom_mapping,
    is_rom_address,
    rom_offset,
    set_rom_mapping,
    vector_table_offset,
)


def _hirom_fixture():
    rom = bytearray([0xFF] * 0x10000)
    header = 0xFFC0
    rom[header + 0x15] = 0x31
    rom[header + 0x1C:header + 0x20] = bytes(
        [0xCB, 0xED, 0x34, 0x12])
    rom[header + 0x3C:header + 0x3E] = bytes([0xF7, 0x83])
    return bytes(rom)


def test_hirom_header_selects_vector_table_and_full_bank_mapping():
    previous = get_rom_mapping()
    try:
        rom = _hirom_fixture()
        assert detect_rom_mapping(rom) == ROM_MAP_HIROM
        assert vector_table_offset(rom) == 0xFFE0

        set_rom_mapping(ROM_MAP_HIROM)
        assert rom_offset(0x00, 0x83F7) == 0x83F7
        assert rom_offset(0x80, 0x83F7) == 0x83F7
        assert rom_offset(0xC0, 0x83F7) == 0x83F7
        assert rom_offset(0xC1, 0x1234) == 0x11234
        assert is_rom_address(0xC1, 0x1234)
        assert is_rom_address(0xFE, 0x1234)
        assert not is_rom_address(0x01, 0x1234)
        assert not is_rom_address(0x7E, 0x8000)
        assert not is_rom_address(0x7F, 0xFFFF)
    finally:
        set_rom_mapping(previous)


def test_ambiguous_header_preserves_lorom_compatibility_default():
    rom = bytes([0xFF] * 0x10000)
    assert detect_rom_mapping(rom) == ROM_MAP_LOROM
    assert vector_table_offset(rom) == 0x7FE0


def test_sa1_emission_checks_each_fetch_after_a_possible_mapper_write():
    from snes65816 import ROM_MAP_SA1
    from v2.emit_function import emit_function
    from _helpers import make_lorom_bank0

    previous = get_rom_mapping()
    try:
        set_rom_mapping(ROM_MAP_SA1)
        # An MMC write can remap even the following instruction in this body.
        rom = make_lorom_bank0({0x8000: bytes.fromhex("a9018d2022ea60")})
        source = emit_function(rom, bank=0, start=0x8000, entry_m=1, entry_x=1)
        for pc, offset, size in ((0x8000, 0, 2), (0x8002, 2, 3), (0x8005, 5, 1), (0x8006, 6, 1)):
            assert f"cpu_aot_rom_mapping_matches(0x00{pc:04X}u, 0x{offset:X}u, {size}u)" in source
    finally:
        set_rom_mapping(previous)


def test_sa1_super_mmc_registers_remap_lorom_and_hirom_windows(monkeypatch):
    import snes65816
    from snes65816 import ROM_MAP_SA1
    previous = get_rom_mapping()
    monkeypatch.setattr(snes65816, "_sa1_mmc_cache", False)
    monkeypatch.setenv("SNESRECOMP_SA1_MMC", "80,82,80,81")
    set_rom_mapping(ROM_MAP_SA1)
    try:
        # CXB=$80: bank $00 is block 0 (unchanged).
        assert rom_offset(0x00, 0x8000) == 0x000000
        # DXB=$82: bank $20 maps block 2 instead of the power-on block 1.
        assert rom_offset(0x20, 0x8000) == 0x200000
        # EXB=$80: bank $80 maps block 0 instead of the power-on block 2.
        assert rom_offset(0x80, 0x8000) == 0x000000
        # FXB=$81: bank $A0 maps block 1.
        assert rom_offset(0xA0, 0x8000) == 0x100000
        # HiROM banks $C0-$FF follow the registers' low 3 bits too.
        assert rom_offset(0xD0, 0x1234) == 0x201234
        assert rom_offset(0xF0, 0x0000) == 0x100000
    finally:
        set_rom_mapping(previous)
        monkeypatch.setattr(snes65816, "_sa1_mmc_cache", False)


def test_recipe_rejects_a_malformed_sa1_mmc(tmp_path):
    import pytest
    from tools.generation_recipe import load_recipe
    cfg = tmp_path / "recomp"
    cfg.mkdir()
    (cfg / "generate.toml").write_text("schema = 1\nsa1_mmc = [0x80, 0x82]\n")
    with pytest.raises(ValueError, match="sa1_mmc"):
        load_recipe(cfg)
