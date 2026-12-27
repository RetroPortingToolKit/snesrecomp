"""tools/compile_list: cartridge mapping detection and static compile-list seeding on tiny synthetic ROMs."""
import importlib.util
import json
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


rommap = _load("rommap")
static_seed = _load("static_seed")


def put_header(rom, base, map_mode, chip=0x00, reset=0x8000):
    rom[base + 0x15] = map_mode
    rom[base + 0x16] = chip
    rom[base + 0x1C:base + 0x1E] = struct.pack("<H", 0xFFFF ^ 0x1234)
    rom[base + 0x1E:base + 0x20] = struct.pack("<H", 0x1234)
    rom[base + 0x3C:base + 0x3E] = struct.pack("<H", reset)


def synth(kind):
    if kind == "lorom":
        rom = bytearray(0x10000); put_header(rom, 0x7FC0, 0x20)
    elif kind == "hirom":
        rom = bytearray(0x20000); put_header(rom, 0xFFC0, 0x21)
    elif kind == "exhirom":
        rom = bytearray(0x410000); put_header(rom, 0x40FFC0, 0x25)
    elif kind == "sa1":
        rom = bytearray(0x40000); put_header(rom, 0x7FC0, 0x23, chip=0x34)
    elif kind == "sdd1":
        rom = bytearray(0x80000); put_header(rom, 0x7FC0, 0x22, chip=0x43)
    elif kind == "gsu":
        rom = bytearray(0x40000); put_header(rom, 0x7FC0, 0x20, chip=0x15); rom[0x7FFD] = 0x80
    return rom


@pytest.mark.parametrize("kind,expect", [("lorom", rommap.LOROM), ("hirom", rommap.HIROM),
                                         ("exhirom", rommap.EXHIROM), ("sa1", rommap.SA1), ("sdd1", rommap.SDD1)])
def test_detect(kind, expect):
    assert rommap.detect(bytes(synth(kind))) == expect


def test_detect_refuses_too_small_and_exlorom():
    assert rommap.detect(b"\0" * 100) is None
    ex = bytearray(0x410000)
    put_header(ex, 0x407FC0, 0x32)
    ex[0x407FD5] = 0x32
    ex[0x7FD6] = 0x00
    with pytest.raises(ValueError):
        rommap.RomMap(bytes(ex))


def test_lorom_offsets_and_mirror():
    rom = synth("lorom"); rom[0x1234] = 0xAB; rom[0x8000 + 0x0010] = 0xCD
    m = rommap.RomMap(bytes(rom))
    assert m.offset(0x00A234) == 0x2234 - 0x0000 and m.byte(0x00A234) == rom[0x2234]
    assert m.offset(0x80A234) == m.offset(0x00A234)           # $80-$FF mirror $00-$7F
    assert m.offset(0x018010) == 0x8010 and m.byte(0x018010) == 0xCD
    assert m.offset(0x007000) is None                         # below $8000 is not ROM
    assert m.offset(0x7E8000) is None                         # work RAM
    assert m.offset(0x1F8000) is None                         # past the end of a 64 KB image
    assert m.canon(0x808000) == 0x008000


def test_hirom_offsets():
    rom = synth("hirom"); rom[0x12345] = 0x5A
    m = rommap.RomMap(bytes(rom))
    assert m.offset(0xC12345 & 0xFFFFFF) == 0x12345 and m.byte(0xC12345) == 0x5A
    assert m.offset(0x01A345) == 0x1A345                      # $00-$3F: upper half of the 64 KB page
    assert m.offset(0x019000) == 0x19000
    assert m.offset(0x011000) is None                         # lower half of $00-$3F is I/O and RAM
    assert m.offset(0x7E8000) is None


def test_exhirom_halves():
    rom = synth("exhirom"); rom[0x400100] = 1; rom[0x000100] = 2
    m = rommap.RomMap(bytes(rom))
    assert m.offset(0x400100 & 0xFFFFFF) is not None
    assert m.byte(0x400100) == 1                              # $40-$7D: second half
    assert m.byte(0xC00100) == 2                              # $C0-$FF: first half


def test_sa1_super_mmc_reset_state():
    rom = synth("sa1"); rom[0x8000] = 0x11; rom[0x30000] = 0x22
    m = rommap.RomMap(bytes(rom))
    assert m.byte(0x018000) == 0x11                           # LoROM-style window: bank 1 = file 0x8000
    assert m.byte(0xC30000) == 0x22                           # $C0-$FF: the whole ROM linearly
    assert m.is_ram(0x403000) and m.is_ram(0x003100) and not m.is_ram(0x008000)


def test_sdd1_high_banks_go_through_the_mmc():
    rom = synth("sdd1"); rom[0x70000] = 0x33
    m = rommap.RomMap(bytes(rom))
    assert m.byte(0xC70000) == 0x33


# --- static seeding -----------------------------------------------------------------------------------------------

def code(rom, addr, *b):
    off = (addr & 0x7FFF) + (((addr >> 16) & 0x7F) << 15)
    rom[off:off + len(b)] = bytes(b)


def tiny_game():
    """Reset code that calls two routines (one switches to 16-bit index registers), a table-driven routine, an NMI handler
    in RAM that the reset code builds (a JML trampoline) and a never-called routine."""
    rom = synth("lorom")
    code(rom, 0x8000, 0x78, 0x18, 0xFB,                   # SEI CLC XCE
         0xE2, 0x20,                                      # SEP #$20
         0xA9, 0x5C, 0x8D, 0x00, 0x03,                    # LDA #$5C   STA $0300  (JML $008400)
         0xA9, 0x00, 0x8D, 0x01, 0x03,
         0xA9, 0x84, 0x8D, 0x02, 0x03,
         0xA9, 0x00, 0x8D, 0x03, 0x03,
         0xC2, 0x10,                                      # REP #$10
         0x20, 0x00, 0x81,                                # JSR $8100
         0xE2, 0x30,                                      # SEP #$30
         0x20, 0x00, 0x82,                                # JSR $8200
         0x4C, 0x40, 0x80)                                # JMP $8040: wait
    code(rom, 0x8040, 0xDB)                               # STP: the start-up code waits for hardware
    code(rom, 0x8100, 0xA2, 0x00, 0x00, 0x60)             # LDX #$0000 RTS (16-bit index)
    code(rom, 0x8200, 0xA2, 0x00, 0xFC, 0x00, 0x85, 0x60)  # LDX #0; JSR ($8500,X); RTS
    code(rom, 0x8300, 0x60)                               # table entry 0
    code(rom, 0x8302, 0x60)                               # table entry 1
    rom[0x0500:0x0504] = struct.pack("<HH", 0x8300, 0x8302)
    code(rom, 0x8400, 0x40)                               # RTI: the NMI handler behind the RAM trampoline
    code(rom, 0x9000, 0x60)                               # unreachable
    rom[0x7FEA:0x7FEC] = struct.pack("<H", 0x0300)        # native NMI -> RAM $0300
    rom[0x7FEE:0x7FF0] = struct.pack("<H", 0x8040)        # native IRQ
    return bytes(rom)


def seeded(tmp_path, rom, *args):
    proj = tmp_path / "proj"
    (proj / "recomp").mkdir(parents=True, exist_ok=True)
    (proj / "recomp" / "symbols.toml").write_text("")
    romp = tmp_path / "game.sfc"
    romp.write_bytes(rom)
    r = subprocess.run([sys.executable, "-I", str(CL / "static_seed.py"), str(proj), str(romp), *args],
                       capture_output=True, text=True)
    assert r.returncode == 0, r.stderr
    text = (proj / "recomp" / "symbols.toml").read_text()
    funcs = {}
    for block in text.split("[[func]]")[1:]:
        d = dict(l.split(" = ", 1) for l in block.strip().splitlines() if " = " in l)
        funcs[int(d["bank"]) << 16 | int(d["addr"].strip('"'), 16)] = (int(d["entry_m"]), int(d["entry_x"]))
    return funcs, r.stdout


def test_static_seed_follows_calls_tables_and_the_ram_trampoline(tmp_path):
    funcs, out = seeded(tmp_path, tiny_game())
    assert 0x008000 in funcs and funcs[0x008000] == (1, 1)    # RESET is entered in emulation mode
    assert funcs[0x008100] == (1, 0)                          # called with 16-bit index registers
    assert funcs[0x008200] == (1, 1)
    assert 0x008300 in funcs and 0x008302 in funcs            # JSR (abs,X) table
    assert 0x008400 in funcs                                  # through the RAM trampoline the reset code built
    assert 0x009000 not in funcs                              # never reached
    assert all(pc < 0x400000 for pc in funcs)


def test_static_seed_without_reset_sim_misses_the_trampoline(tmp_path):
    funcs, _ = seeded(tmp_path, tiny_game(), "--no-reset-sim")
    assert 0x008400 not in funcs and 0x008100 in funcs


def test_static_seed_leaves_existing_entries_alone(tmp_path):
    proj = tmp_path / "proj"; (proj / "recomp").mkdir(parents=True)
    (proj / "recomp" / "symbols.toml").write_text('[[func]]\nname = "mine"\naddr = "8100"\nbank = 0\nemit = false\n')
    (tmp_path / "g.sfc").write_bytes(tiny_game())
    subprocess.run([sys.executable, "-I", str(CL / "static_seed.py"), str(proj), str(tmp_path / "g.sfc")],
                   check=True, capture_output=True)
    text = (proj / "recomp" / "symbols.toml").read_text()
    assert text.count('addr = "8100"') == 1 and "mine" in text


def dispatch_game():
    rom = bytearray(synth("lorom"))
    code(rom, 0x8000, 0x18, 0xFB, 0x22, 0x00, 0x86, 0x00,         # CLC XCE JSL $008600 (a dispatch helper)
         0x00, 0x83, 0x02, 0x83)                                   # inline pointers $8300 and $8302
    code(rom, 0x8600, 0x6B)                                        # the helper (RTL)
    code(rom, 0x8300, 0x60); code(rom, 0x8302, 0x60)
    return bytes(rom)


def test_dispatch_ptr_reads_the_inline_table(tmp_path):
    funcs, _ = seeded(tmp_path, dispatch_game())
    assert 0x008300 not in funcs
    (tmp_path / "d").mkdir()
    funcs, _ = seeded(tmp_path / "d", dispatch_game(), "--dispatch-ptr", "00:8600")
    assert 0x008300 in funcs and 0x008302 in funcs


def test_entries_file_and_write_entries_round_trip(tmp_path):
    base = tmp_path / "base.sfc"; base.write_bytes(tiny_game())
    ent = tmp_path / "entries.txt"
    subprocess.run([sys.executable, "-I", str(CL / "static_seed.py"), "--write-entries", str(base), str(ent)],
                   check=True, capture_output=True)
    lines = [l for l in ent.read_text().splitlines() if not l.startswith("#")]
    assert "008100 M1X0" in lines and not any("009000" in l for l in lines)
    other = bytearray(synth("lorom"))                     # a "patched" ROM that no longer calls anything
    code(other, 0x8000, 0xDB); code(other, 0x8100, 0x60); code(other, 0x8300, 0x60)
    (tmp_path / "e").mkdir()
    funcs, _ = seeded(tmp_path / "e", bytes(other), "--entries", str(ent))
    assert 0x008100 in funcs and 0x008300 in funcs


def test_gsu_board_is_seeded(tmp_path):
    rom = synth("gsu")
    rom[0x7FFC:0x7FFE] = struct.pack("<H", 0x8000)
    rom[0x0000:0x0006] = bytes([0x18, 0xFB, 0x20, 0x00, 0x90, 0xDB])   # CLC XCE JSR $9000 STP
    rom[0x1000] = 0x60
    funcs, _ = seeded(tmp_path, bytes(rom))
    assert 0x009000 in funcs


def test_hirom_seeds_keep_the_live_bank_and_match_either_mirror(tmp_path):
    """Filed under $40-$7D, a routine the game runs at $C0-$FD was generated once for each bank."""
    rom = synth("hirom")
    rom[0xFFFC:0xFFFE] = struct.pack("<H", 0x8000)
    rom[0x8000:0x8010] = bytes([0x18, 0xFB, 0x22, 0x00, 0x90, 0xC0, 0x22, 0x00, 0x90, 0x40,     # CLC XCE JSL $C09000 JSL $409000
                                0x22, 0x00, 0xA0, 0xC0, 0xDB, 0x00])                          # JSL $C0A000 STP
    rom[0x9000] = rom[0xA000] = 0x6B
    proj = tmp_path / "proj"
    (proj / "recomp").mkdir(parents=True)
    symbols = proj / "recomp" / "symbols.toml"
    symbols.write_text('[[func]]\nname = "old"\naddr = "a000"\nbank = 64\nemit = true\n')     # seeded by an older version
    (tmp_path / "game.sfc").write_bytes(bytes(rom))
    run = lambda tool, *args: subprocess.run([sys.executable, "-I", str(CL / tool), str(proj), str(tmp_path / "game.sfc"), *args],
                                             check=True)
    run("static_seed.py", "--no-reset-sim")
    text = symbols.read_text()
    assert text.count('addr = "9000"') == 1 and 'addr = "9000"\nbank = 192\n' in text
    assert text.count('addr = "a000"') == 1
    dyn, rm = _load("dyn_seed"), rommap.RomMap(bytes(rom))
    cap = tmp_path / "cap.json"
    cap.write_text(json.dumps({"discoveries": [
        {"site_kind": "call_gap", "target_pc24": pc, "entry_mx": mx} for pc, mx in
        (("0xC09000", "M1X1"), ("0x409000", "M1X0"), ("0xC0A000", "M1X1"))]}))
    assert dyn.targets([cap], rm) == {0xC09000: {(1, 1), (1, 0)}, 0xC0A000: {(1, 1)}}
    run("dyn_seed.py", str(cap))
    assert symbols.read_text() == text                      # both are listed, one of them under $40


def test_hirom_seeding(tmp_path):
    rom = synth("hirom")
    rom[0xFFFC:0xFFFE] = struct.pack("<H", 0x8000)
    rom[0x8000:0x8008] = bytes([0x18, 0xFB, 0x20, 0x00, 0x90, 0xDB, 0x00, 0x00])   # CLC XCE JSR $9000 STP
    rom[0x9000] = 0x60
    funcs, _ = seeded(tmp_path, bytes(rom))
    assert 0x009000 in funcs


def test_seeders_write_four_digit_addresses(tmp_path):
    """HiROM code below $1000 used to come out as "e83", which stack_idioms.py did not recognise."""
    rom = synth("hirom")
    rom[0xFFFC:0xFFFE] = struct.pack("<H", 0x8000)
    rom[0x8000:0x8008] = bytes([0x18, 0xFB, 0x22, 0x83, 0x0E, 0x40, 0xDB, 0x00])   # CLC XCE JSL $400E83 STP
    rom[0x0E83] = rom[0x0F00] = 0x6B
    seeded(tmp_path, bytes(rom))
    symbols = next(tmp_path.rglob("symbols.toml"))
    assert 'addr = "0e83"\nbank = 64\n' in symbols.read_text()
    (tmp_path / "low.sfc").write_bytes(bytes(rom))
    (tmp_path / "cap.json").write_text(json.dumps({"discoveries": [
        {"site_kind": "call_gap", "target_pc24": "0x400F00", "entry_mx": "M1X1"}]}))
    subprocess.run([sys.executable, "-I", str(CL / "dyn_seed.py"), str(symbols.parent.parent),
                    str(tmp_path / "low.sfc"), str(tmp_path / "cap.json")], check=True)
    assert 'addr = "0f00"\nbank = 64\n' in symbols.read_text()


def test_dyn_seed_adds_call_gaps_from_a_capture(tmp_path):
    dyn = _load("dyn_seed")
    rom = bytearray(tiny_game()); code(rom, 0xA000, 0x60)
    rm = rommap.RomMap(bytes(rom))
    cap = tmp_path / "cap.json"
    cap.write_text(json.dumps({"discoveries": [
        {"site_kind": "call_gap", "target_pc24": "0x00A000", "entry_mx": "M1X0"},
        {"site_kind": "call_gap", "target_pc24": "0x7E2000", "entry_mx": "M1X1"},      # work RAM: skipped
        {"site_kind": "other", "target_pc24": "0x00A100", "entry_mx": "M1X1"}]}))
    assert dyn.targets([cap], rm) == {0x00A000: {(1, 0)}}


def test_seed_coverage_lists_existing_entries_in_either_mirror_bank(tmp_path):
    sc = _load("seed_coverage")
    sym = tmp_path / "symbols.toml"
    sym.write_text('[[func]]\nname = "a"\naddr = "8100"\nbank = 128\n\n[[func]]\nname = "b"\naddr = "9000"\nbank = 1\n')
    assert sc.listed(str(sym)) == {(0, 0x8100), (1, 0x9000)}
