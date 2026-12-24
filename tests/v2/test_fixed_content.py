"""Fixed content: an executable built for one patched game (fixed_content.h).

Builds tests/host/fixed_content_test.c against runner/src/fixed_content.c with
a synthetic original and IPS patches written here (no game data), once with a
title data_dir and once without, and runs it.
"""
import hashlib
import pathlib
import subprocess
import zlib

import pytest

from c_toolchain import find_c_compiler

REPO = pathlib.Path(__file__).resolve().parents[2]
SRC = REPO / 'runner' / 'src'
TEST = REPO / 'tests' / 'host' / 'fixed_content_test.c'
MOD_CORE = REPO / 'external' / 'shared-cores' / 'recomp-mod-core'


def ips(records, truncate=None):
    out = bytearray(b'PATCH')
    for offset, data in records:
        out += offset.to_bytes(3, 'big') + len(data).to_bytes(2, 'big') + data
    out += b'EOF'
    if truncate is not None:
        out += truncate.to_bytes(3, 'big')
    return bytes(out)


def apply(rom, patch):
    img = bytearray(rom)
    i = 5
    while patch[i:i + 3] != b'EOF':
        offset = int.from_bytes(patch[i:i + 3], 'big')
        size = int.from_bytes(patch[i + 3:i + 5], 'big')
        data = patch[i + 5:i + 5 + size]
        i += 5 + size
        if offset + size > len(img):
            img.extend(b'\0' * (offset + size - len(img)))
        img[offset:offset + size] = data
    return bytes(img)


def number(value):
    """A BPS variable-length number."""
    out = bytearray()
    while True:
        low = value & 0x7F
        value >>= 7
        if not value:
            return bytes(out) + bytes([low | 0x80])
        out.append(low)
        value -= 1


def bps_patch(source, target):
    """`target` out of `source`: what is the same is read there, else spelled out."""
    out = b'BPS1' + number(len(source)) + number(len(target)) + number(0)
    i = 0
    while i < len(target):
        same = i < len(source) and target[i] == source[i]
        j = i
        while j < len(target) and (j < len(source) and target[j] == source[j]) == same:
            j += 1
        out += number((j - i - 1) << 2 | (0 if same else 1)) + (b'' if same else target[i:j])
        i = j
    for data in (source, target):
        out += zlib.crc32(data).to_bytes(4, 'little')
    return out + zlib.crc32(out).to_bytes(4, 'little')


@pytest.mark.parametrize('data_dir,pinned', [(None, 'ips'), ('FixtureHack', 'ips'), ('FixtureHack', 'bps')])
def test_fixed_content(tmp_path, data_dir, pinned):
    cc = find_c_compiler()
    if not cc:
        pytest.skip('C compiler required')
    rom = bytes((i * 7 + 3) & 0xFF for i in range(0x8000))
    good = ips([(0x8123, b'\xAB'), (0xFFFF, b'\x01')])   # grows to 64 KiB
    image = apply(rom, good)
    assert len(image) == 0x10000
    if pinned == 'bps':   # the format is read from the file, the pin is the same
        good = bps_patch(rom, image)
    (tmp_path / 'stock.sfc').write_bytes(rom)
    (tmp_path / 'good.ips').write_bytes(good)
    (tmp_path / 'truncated.ips').write_bytes(good[:-4])
    (tmp_path / 'other.ips').write_bytes(ips([(0x8123, b'\xCD'), (0xFFFF, b'\x01')]) + b'\0' * 4)
    # Shorter than the pinned patch: whole ones are other patches, cut ones
    # are incomplete, in either format; an empty file and a cut header too.
    whole = ips([(0x8123, b'\xAB')])
    assert len(whole) < len(good)
    bps = b'BPS1' + b'\x80' * 3 + b'\0' * 8
    bps += zlib.crc32(bps).to_bytes(4, 'little')
    assert 16 <= len(bps) < len(good)
    for name, data in {'smaller.ips': whole, 'smaller-trailer.ips': ips([], truncate=0x8000),
                       'smaller.bps': bps, 'cut.bps': bps[:-1], 'noeof.ips': whole[:-3],
                       'header.ips': good[:7], 'magic.ips': good[:3], 'empty.ips': b'',
                       'small-junk.ips': b'\x01' * 12}.items():
        (tmp_path / name).write_bytes(data)
    (tmp_path / 'notapatch.ips').write_bytes(b'\0' * (len(good) + 10))
    exe = tmp_path / 'fixed_content_test.exe'
    defines = [f'-DSNESRECOMP_TITLE_DATA_DIR="{data_dir}"'] if data_dir else []
    build = subprocess.run(
        [cc, '-std=c11', '-O1', '-UNDEBUG', '-Wall', '-Wextra', '-Werror', *defines,
         '-I', str(SRC), '-I', str(MOD_CORE / 'include'), str(TEST), str(SRC / 'fixed_content.c'),
         str(SRC / 'host_paths.c'), str(SRC / 'rom_patch.c'), str(SRC / 'sha256.c'),
         str(MOD_CORE / 'src' / 'rmod_sha256.c'), str(SRC / 'crc32.c'), '-o', str(exe)],
        capture_output=True, text=True, timeout=300)
    assert build.returncode == 0, build.stderr[-3000:]
    run = subprocess.run([str(exe), str(tmp_path), str(len(good)),
                          hashlib.sha256(good).hexdigest(), hashlib.sha256(image).hexdigest()],
                         capture_output=True, text=True, timeout=60)
    assert run.returncode == 0, run.stdout[-2000:] + run.stderr[-2000:]
    assert 'ok: fixed_content' in run.stdout
    expected_dir = tmp_path / data_dir if data_dir else tmp_path
    assert expected_dir.is_dir()
    assert not (expected_dir / 'patch.cfg').exists()   # cleared at the end
