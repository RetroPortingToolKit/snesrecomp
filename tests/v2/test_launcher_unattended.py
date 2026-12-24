"""Which starts with no ROM show the ROM picker (runner/src/launcher.c with the
host's rule, runner/src/desktop/host_rom_sequence.h SnesHostUnattended)."""
import pathlib
import subprocess

import pytest

from c_toolchain import find_c_compiler

REPO = pathlib.Path(__file__).resolve().parents[2]
SRC = REPO / 'runner' / 'src'
TEST = REPO / 'tests' / 'launcher' / 'launcher_unattended_test.c'
MOD_CORE = REPO / 'external' / 'shared-cores' / 'recomp-mod-core'


@pytest.fixture(scope='module')
def exe(tmp_path_factory):
    cc = find_c_compiler()
    if not cc:
        pytest.skip('C compiler required')
    out = tmp_path_factory.mktemp('launcher') / 'launcher_unattended_test.exe'
    sources = ['launcher.c', 'host_notice.c', 'launcher_cache.c', 'rom_image_verify.c', 'rom_identity.c', 'host_paths.c',
               'host_args.c', 'fixed_content.c', 'rom_patch.c', 'crc32.c', 'sha1.c', 'sha256.c']
    build = subprocess.run(
        [cc, '-std=gnu11', '-O1', '-UNDEBUG', '-Wall', '-Wextra', '-Werror', '-I', str(SRC),
         '-I', str(SRC / 'desktop'), '-I', str(MOD_CORE / 'include'), str(TEST),
         *(str(SRC / s) for s in sources), str(MOD_CORE / 'src' / 'rmod_sha256.c'), '-o', str(out)],
        capture_output=True, text=True, timeout=300)
    assert build.returncode == 0, build.stderr[-3000:]
    return out


@pytest.mark.parametrize('args,pickers', [
    ([], 1),
    (['--paused'], 1),                       # only skips the launcher
    (['--paused', '--no-launcher'], 1),
    (['--script', 'route.txt'], 0),
    (['--paused', '--script', 'route.txt'], 0),
    (['--framedump', 'dump'], 0),
    (['--capture-out', 'frames'], 0),
])
def test_no_rom(exe, tmp_path, args, pickers):
    run = subprocess.run([str(exe), *args], cwd=tmp_path, capture_output=True, text=True, timeout=60)
    assert run.returncode == 0, run.stdout + run.stderr
    assert run.stdout.splitlines()[-1] == f'resolved 0 pickers {pickers}'


@pytest.mark.parametrize('form', ['crc', 'sha', 'identity'])
@pytest.mark.parametrize('unattended,seen', [('0', 'boxes 1 pickers 1'), ('1', 'boxes 0 pickers 0')])
def test_wrong_remembered_rom(exe, tmp_path, form, unattended, seen):
    run = subprocess.run([str(exe), 'refuse', form, unattended], cwd=tmp_path, capture_output=True, text=True,
                         timeout=60)
    assert run.returncode == 0, run.stdout + run.stderr
    assert run.stdout.splitlines()[-1] == f'resolved 0 {seen}'
    assert 'ismatch' in run.stderr or 'Fixture needs' in run.stderr or 'This game needs' in run.stderr
