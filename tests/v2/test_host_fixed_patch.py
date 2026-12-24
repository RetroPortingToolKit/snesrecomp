"""The launcher's row for a fixed-content executable's patch
(runner/src/desktop/host_fixed_patch.h), against recomp-ui's own header."""
import hashlib
import os
import pathlib
import subprocess

import pytest

from c_toolchain import find_c_compiler

REPO = pathlib.Path(__file__).resolve().parents[2]
SRC = REPO / 'runner' / 'src'
MOD_CORE = REPO / 'external' / 'shared-cores' / 'recomp-mod-core'
# A game checkout carries recomp-ui beside this one (as tests/run_c_tests.sh).
RECOMP_UI = pathlib.Path(os.environ.get('RECOMP_UI_DIR') or REPO.parent / 'recomp-ui') / 'src'


def test_host_fixed_patch(tmp_path):
    cc = find_c_compiler()
    if not cc:
        pytest.skip('C compiler required')
    header = RECOMP_UI / 'recomp_launcher.h'
    if not header.is_file() or 'RECOMP_LAUNCHER_HAS_SYSTEM_FILE_NOUN' not in header.read_text(encoding='utf-8'):
        pytest.skip('recomp-ui with system file rows required (RECOMP_UI_DIR)')
    good = b'PATCH' + b'\x00\x00\x10\x00\x02ab' + b'\x00\x00\x20\x00\x02cd' + b'EOF'
    (tmp_path / 'good.ips').write_bytes(good)
    (tmp_path / 'cut.ips').write_bytes(good[:-6])
    (tmp_path / 'other.ips').write_bytes(good.replace(b'cd', b'ce'))
    exe = tmp_path / 'host_fixed_patch_test.exe'
    build = subprocess.run(
        [cc, '-std=gnu11', '-O1', '-UNDEBUG', '-Wall', '-Wextra', '-Werror', '-DRECOMP_LAUNCHER',
         '-DSNESRECOMP_FIXED_CONTENT_NAME="Fixture Hack"', '-DSNESRECOMP_FIXED_CONTENT_PATCH_LABEL="Fixture patch"',
         '-DSNESRECOMP_FIXED_CONTENT_PATCH_PATTERNS="*.ips,*.IPS"',
         f'-DSNESRECOMP_FIXED_CONTENT_PATCH_SIZE={len(good)}',
         f'-DSNESRECOMP_FIXED_CONTENT_PATCH_SHA256="{hashlib.sha256(good).hexdigest()}"',
         f'-DSNESRECOMP_FIXED_CONTENT_IMAGE_SHA256="{"1" * 64}"',
         '-I', str(SRC), '-I', str(SRC / 'desktop'), '-I', str(MOD_CORE / 'include'), '-I', str(RECOMP_UI),
         str(REPO / 'tests' / 'host' / 'host_fixed_patch_test.c'),
         *(str(SRC / s) for s in ('fixed_content.c', 'host_paths.c', 'rom_patch.c', 'sha256.c', 'crc32.c')),
         str(MOD_CORE / 'src' / 'rmod_sha256.c'), '-o', str(exe)],
        capture_output=True, text=True, timeout=300)
    assert build.returncode == 0, build.stderr[-3000:]
    run = subprocess.run([str(exe)], cwd=tmp_path, capture_output=True, text=True, timeout=60)
    assert run.returncode == 0, run.stderr[-2000:]
    assert 'ok: host_fixed_patch' in run.stdout
