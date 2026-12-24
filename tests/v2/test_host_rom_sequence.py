"""Pre-boot cartridge sequence (runner/src/desktop/host_rom_sequence.h).

beads-8wg.2.290: on_rom_loaded must observe the image prepare_rom produced.
Compiles tests/host/host_rom_sequence_test.c, which drives
the same static functions host_main.c calls, and runs it: the order of the
steps, refusals (no window in an unattended start, an error exit always), what
boot costs a title that plays the original, and which game ROM wording names.
"""
import pathlib
import subprocess

import pytest

REPO = pathlib.Path(__file__).resolve().parents[2]
SRC = REPO / 'runner' / 'src'
TEST = REPO / 'tests' / 'host' / 'host_rom_sequence_test.c'
MOD_CORE = REPO / 'external' / 'shared-cores' / 'recomp-mod-core'


from c_toolchain import find_c_compiler as _compiler


def test_host_remembers_the_start():
    """The host's only two remembering calls: before the start (kept only where
    nothing is remembered) and after SnesInit succeeded, each with the patch
    the start builds from. What they do is host_rom_sequence_test.c's."""
    host = (SRC / 'desktop' / 'host_main.c').read_text(encoding='utf-8')
    call = 'SnesHostRememberStart(snes_fixed_content(), rom_path_buf, g_fixed_patch, g_fixed_patch_ok, %s);'
    assert host.count('SnesHostRememberStart(') == 2
    booted = host.index('if (snes == NULL) Die("unable to load rom");')
    assert 0 < host.find(call % 'false') < host.index('SnesHostPrepareCartridge(game,') < booted < host.find(call % 'true')
    assert 'rom_cache_write' not in host and 'patch_cache_write' not in host


def test_host_rom_sequence(tmp_path):
    assert TEST.is_file(), f'missing test: {TEST}'
    cc = _compiler()
    if not cc:
        pytest.skip('C compiler required')
    exe = tmp_path / 'host_rom_sequence_test.exe'
    build = subprocess.run(
        [cc, '-std=c11', '-O1', '-UNDEBUG', '-Wall', '-Wextra', '-Werror',
         '-I', str(SRC / 'desktop'), '-I', str(SRC), '-I', str(MOD_CORE / 'include'), str(TEST),
         str(SRC / 'host_notice.c'), str(SRC / 'host_args.c'), str(SRC / 'host_paths.c'), str(SRC / 'rom_patch.c'),
         str(SRC / 'launcher.c'), str(SRC / 'launcher_cache.c'), str(SRC / 'rom_image_verify.c'),
         str(SRC / 'rom_identity.c'), str(SRC / 'sha1.c'), str(MOD_CORE / 'src' / 'rmod_sha256.c'), str(SRC / 'crc32.c'),
         '-o', str(exe)],
        capture_output=True, text=True, timeout=300)
    assert build.returncode == 0, build.stderr[-3000:]
    run = subprocess.run([str(exe)], capture_output=True, text=True, timeout=60, cwd=tmp_path)
    failed = [line for line in run.stderr.splitlines() if line.startswith('FAIL')]
    assert run.returncode == 0 and not failed, '\n'.join(failed) or run.stderr[-2000:]
    assert 'ok: host_rom_sequence' in run.stdout
    # A refusal is on stderr whether or not a window was shown.
    assert 'Error: unattended refusal' in run.stderr and 'Error: attended refusal' in run.stderr
