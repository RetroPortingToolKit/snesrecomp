"""tools/build_rom: BPS/IPS patch application and ROM preparation, on synthetic ROMs (no game data)."""
import importlib.util
import pathlib
import struct
import subprocess
import sys
import zlib

import pytest

BUILD_ROM = pathlib.Path(__file__).resolve().parent.parent / "tools" / "build_rom"


def _load(name):
    spec = importlib.util.spec_from_file_location("build_rom_" + name, BUILD_ROM / (name + ".py"))
    mod = importlib.util.module_from_spec(spec)
    sys.modules[spec.name] = mod
    sys.path.append(str(BUILD_ROM))
    sys.path.append(str(BUILD_ROM.parent / "compile_list"))
    try:
        spec.loader.exec_module(mod)
    finally:
        sys.path.remove(str(BUILD_ROM))
        sys.path.remove(str(BUILD_ROM.parent / "compile_list"))
    return mod


patch = _load("patch")


def lorom(size=0x10000, title=b"SYNTHETIC TEST ROM", fill=0x00):
    """A LoROM image with a valid internal header (map mode $20, checksum pair, reset vector $8000)."""
    rom = bytearray([fill]) * size
    h = 0x7FC0
    rom[h:h + 21] = title.ljust(21)
    rom[h + 0x15] = 0x20
    rom[h + 0x1C:h + 0x1E] = struct.pack("<H", 0xFFFF ^ 0x1234)
    rom[h + 0x1E:h + 0x20] = struct.pack("<H", 0x1234)
    rom[h + 0x3C:h + 0x3E] = struct.pack("<H", 0x8000)
    return bytes(rom)


def bps_number(v):
    out = bytearray()
    while True:
        x = v & 0x7F
        v >>= 7
        if not v:
            out.append(0x80 | x)
            return bytes(out)
        out.append(x)
        v -= 1


def make_bps(src, tgt):
    """A BPS patch that keeps the common prefix (SourceRead) and writes the rest literally (TargetRead)."""
    n = 0
    while n < min(len(src), len(tgt)) and src[n] == tgt[n]:
        n += 1
    body = b"BPS1" + bps_number(len(src)) + bps_number(len(tgt)) + bps_number(0)
    if n:
        body += bps_number((n - 1) << 2 | 0)
    if len(tgt) > n:
        body += bps_number((len(tgt) - n - 1) << 2 | 1) + tgt[n:]
    body += struct.pack("<II", zlib.crc32(src), zlib.crc32(tgt))
    return body + struct.pack("<I", zlib.crc32(body))


def make_ips(records, truncate=None):
    out = b"PATCH"
    for off, data in records:
        if len(set(data)) == 1 and len(data) > 3:
            out += off.to_bytes(3, "big") + b"\0\0" + len(data).to_bytes(2, "big") + data[:1]
        else:
            out += off.to_bytes(3, "big") + len(data).to_bytes(2, "big") + data
    out += b"EOF"
    if truncate is not None:
        out += truncate.to_bytes(3, "big")
    return out


def test_bps_applies_and_checks_crcs():
    base = lorom()
    target = bytearray(base)
    target[0x100:0x108] = b"PATCHED!"
    target += b"\x01\x02"                       # the patch can also grow the image
    p = make_bps(base, bytes(target))
    rom, layout = patch.apply(base, p)
    assert rom == bytes(target) and layout == "unheadered"


def test_bps_wrong_source_is_refused():
    base = lorom()
    p = make_bps(base, base[:0x200] + b"x" + base[0x201:])
    with pytest.raises(patch.PatchError, match="different ROM"):
        patch.apply(lorom(title=b"ANOTHER ROM"), p)


def test_bps_damaged_patch_is_refused():
    base = lorom()
    p = bytearray(make_bps(base, base[:0x200] + b"x" + base[0x201:]))
    p[8] ^= 0xFF
    with pytest.raises(patch.PatchError, match="damaged"):
        patch.apply(base, bytes(p))


def test_bps_made_for_a_headered_rom_applies_to_the_unheadered_one():
    base = lorom()
    headered = bytes(512) + base
    target = bytearray(headered)
    target[512 + 0x40] = 0x77
    rom, layout = patch.apply(base, make_bps(headered, bytes(target)))
    assert layout == "headered" and rom == bytes(target[512:])


def test_ips_records_rle_and_truncation():
    base = lorom(0x10000)
    p = make_ips([(0x10, b"\xEA\xEA\xEA\xEA"), (0x20, b"\x00\x01\x02")], truncate=0x10000)
    rom = patch.apply_ips(base, p)
    assert rom[0x10:0x14] == b"\xEA" * 4 and rom[0x20:0x23] == b"\0\1\2" and len(rom) == 0x10000
    grown = patch.apply_ips(base, make_ips([(0x10010, b"\x42" * 8)]))
    assert len(grown) == 0x10018 and grown[0x10010:0x10018] == b"\x42" * 8
    cut = patch.apply_ips(base, make_ips([(0, b"\x01")], truncate=0x8000))
    assert len(cut) == 0x8000


def test_ips_through_apply_keeps_a_valid_header_and_pads_to_a_bank():
    base = lorom(0x10000)
    rom, layout = patch.apply(base, make_ips([(0x100, b"\x12\x34")]))
    assert rom[0x100:0x102] == b"\x12\x34" and len(rom) % 0x8000 == 0


def test_not_a_patch():
    with pytest.raises(patch.PatchError, match="not a BPS or IPS"):
        patch.apply(lorom(), b"NOPE" * 8)


def test_cli_patch_then_prepare(tmp_path):
    base = lorom()
    target = bytearray(base)
    target[0x50] = 0x99
    (tmp_path / "base.sfc").write_bytes(bytes(512) + base)       # a copier header on the player's ROM
    (tmp_path / "p.bps").write_bytes(make_bps(base, bytes(target)))
    r = subprocess.run([sys.executable, "-I", str(BUILD_ROM / "patch.py"), str(tmp_path / "base.sfc"),
                        str(tmp_path / "p.bps"), str(tmp_path / "out.sfc")], capture_output=True, text=True)
    assert r.returncode == 0, r.stderr
    assert (tmp_path / "out.sfc").read_bytes() == bytes(target)
    r = subprocess.run([sys.executable, "-I", str(BUILD_ROM / "prepare_rom.py"), str(tmp_path / "out.sfc"),
                        str(tmp_path / "ready.sfc")], capture_output=True, text=True)
    assert r.returncode == 0 and "mapping: lorom" in r.stdout
    assert (tmp_path / "ready.sfc").read_bytes() == bytes(target)


def test_prepare_drops_a_copier_header_and_refuses_tiny_images(tmp_path):
    base = lorom()
    (tmp_path / "h.smc").write_bytes(bytes(512) + base)
    run = lambda *a: subprocess.run([sys.executable, "-I", str(BUILD_ROM / "prepare_rom.py"), *map(str, a)],
                                    capture_output=True, text=True)
    assert run(tmp_path / "h.smc", tmp_path / "o.sfc").returncode == 0
    assert (tmp_path / "o.sfc").read_bytes() == base
    (tmp_path / "tiny.sfc").write_bytes(b"\0" * 100)
    assert run(tmp_path / "tiny.sfc", tmp_path / "t.sfc").returncode == 1
