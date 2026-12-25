"""`JMP (abs)` and `JML [abs]` read their pointer from bank 0.

The program bank only supplies the target bank of the short form. The two
differ for code in banks $40-$7D / $C0-$FF (no low RAM there) and for any
pointer kept in ROM.
"""
import pytest

from _helpers import make_lorom_bank0  # noqa: E402

import snes65816  # noqa: E402
from v2.decoder import DecodeKey, addr24, decode_function  # noqa: E402
from v2.emit_function import emit_function  # noqa: E402

BANK0_READ = "uint16 _target = cpu_read16(cpu, 0x00, (uint16)0x{:04x})"


def _two_bank_rom(opcode):
    bank0 = bytearray(make_lorom_bank0({0x9000: bytes([0x00, 0xA0, 0x01])}))
    bank1 = bytearray(make_lorom_bank0({
        0x8000: bytes([opcode, 0x00, 0x90]),
        0x9000: bytes([0x00, 0xB0, 0x01]),  # decoy: what $01:9000 holds
        0xA000: bytes([0x60]),
        0xB000: bytes([0x60]),
    }))
    return bytes(bank0 + bank1)


@pytest.mark.parametrize("opcode", [0x6C, 0xDC])
def test_rom_pointer_is_read_from_bank_zero(opcode):
    graph = decode_function(
        _two_bank_rom(opcode), bank=1, start=0x8000, entry_m=1, entry_x=1)
    insn = graph.insns[DecodeKey(addr24(1, 0x8000), 1, 1, ())].insn
    assert insn.dispatch_entries == [0x01A000]


def test_rom_pointer_dispatch_matches_the_bank_zero_value():
    src = emit_function(rom=_two_bank_rom(0x6C), bank=1, start=0x8000,
                        entry_m=1, entry_x=1, func_name="RomPointer")
    assert BANK0_READ.format(0x9000) in src
    assert "case 0xa000:" in src
    assert "case 0xb000:" not in src


def test_ram_pointer_from_a_bank_without_low_ram():
    """HiROM bank $C0 has ROM at $0010; the pointer is in work RAM."""
    rom = bytearray(0x10000)
    rom[0x8000:0x8003] = bytes([0x6C, 0x10, 0x00])  # $C0:8000 JMP ($0010)
    rom[0x9000] = 0x60
    before = snes65816.get_rom_mapping()
    snes65816.set_rom_mapping("hirom")
    try:
        src = emit_function(
            rom=bytes(rom), bank=0xC0, start=0x8000, entry_m=1, entry_x=1,
            func_name="RamPointer",
            indirect_dispatch={0xC08000: {
                'count': 1, 'idx_reg': 'X', 'table_bases': (),
                'pointer_match': True, 'targets': (0xC09000,)}})
    finally:
        snes65816.set_rom_mapping(before)
    assert BANK0_READ.format(0x0010) in src
    assert "cpu_read16(cpu, cpu->PB" not in src
    assert "case 0x9000:" in src


def test_indexed_form_still_reads_the_program_bank():
    rom = _two_bank_rom(0x7C)
    src = emit_function(
        rom=rom, bank=1, start=0x8000, entry_m=1, entry_x=1,
        func_name="IndexedPointer",
        indirect_dispatch={0x018000: {
            'count': 1, 'idx_reg': 'X', 'table_bases': (),
            'pointer_match': True, 'targets': (0x01B000,)}})
    assert "uint16 _target = cpu_read16(cpu, cpu->PB, _ptr)" in src
