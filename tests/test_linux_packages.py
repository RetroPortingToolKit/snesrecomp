"""Linux packages start on the supported systems and can be made on any distribution."""
import json
from pathlib import Path
import shutil
import subprocess
import sys
from types import SimpleNamespace

import pytest

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'tools'))
import linux_container  # noqa: E402
import package_game  # noqa: E402
from release import linux_notices, linux_runtime  # noqa: E402

# ldd on Arch: /lib64 is a link to /usr/lib, and the loader is listed by path.
ARCH_LDD = """\
\tlinux-vdso.so.1 (0x00007ffd0b3f2000)
\tlibarchive.so.13 => {lib}/libarchive.so.13 (0x00007f1)
\tlibfreetype.so.6 => {lib}/libfreetype.so.6 (0x00007f1)
\tlibpng16.so.16 => {lib}/libpng16.so.16 (0x00007f1)
\tlibstdc++.so.6 => {lib}/libstdc++.so.6 (0x00007f1)
\tlibc.so.6 => {lib}/libc.so.6 (0x00007f1)
\t/lib64/ld-linux-x86-64.so.2 => /usr/lib64/ld-linux-x86-64.so.2 (0x00007f1)
"""
NEEDED = {'Game': ('libarchive.so.13', 'libfreetype.so.6', 'libstdc++.so.6', 'libc.so.6', '/lib64/ld-linux-x86-64.so.2'),
          'libarchive.so.13': ('libc.so.6',)}


def objdump(needed=(), versions=()):
    return ('\nDynamic Section:\n' + ''.join(f'  NEEDED               {name}\n' for name in needed) +
            '\nVersion definitions:\n1 0x01 0x0bafd179 GLIBC_9.9\n\nVersion References:\n  required from libc.so.6:\n' +
            ''.join(f'    0x069691b8 0x00 07 {version}\n' for version in versions))


@pytest.fixture
def arch(tmp_path, monkeypatch):
    lib = tmp_path / 'usr/lib'
    lib.mkdir(parents=True)
    for line in ARCH_LDD.splitlines():
        if '{lib}/' in line:
            name = line.split()[0]
            (lib / name).write_bytes(b'\x7fELF ' + name.encode())
    monkeypatch.setattr(linux_runtime.subprocess, 'run', lambda argv, **_: SimpleNamespace(
        returncode=0, stdout=ARCH_LDD.replace('{lib}', '/LIB')))
    # Windows has no absolute path of this form, so the folder is put in here.
    monkeypatch.setattr(linux_runtime, 'Path', lambda value: Path(str(value).replace('/LIB', str(lib))))
    monkeypatch.setattr(linux_runtime.subprocess, 'check_output', lambda argv, **_: objdump(NEEDED[Path(argv[-1]).name]))
    (tmp_path / 'Game').write_bytes(b'\x7fELF')
    return tmp_path


def test_a_loader_listed_by_path_is_not_copied(arch):
    copied = linux_runtime.copy_libraries(arch / 'Game', arch / 'stage/lib')
    # The system's FreeType brings its own libpng; only libarchive is ours.
    assert sorted(copied) == ['libarchive.so.13']
    assert [p.name for p in (arch / 'stage/lib').iterdir()] == ['libarchive.so.13']


def test_a_library_that_only_the_build_machine_has_refuses(arch):
    package = arch / 'package'
    (package / 'usr/bin').mkdir(parents=True)
    shutil.copy2(arch / 'Game', package / 'usr/bin/Game')
    with pytest.raises(ValueError, match=r'usr/bin/Game needs libarchive\.so\.13$'):
        linux_runtime.assert_complete(package)
    linux_runtime.copy_libraries(arch / 'Game', package / 'usr/lib')
    linux_runtime.assert_complete(package)


def test_a_carried_libopengl_refuses(tmp_path, monkeypatch):
    for name in ('Game', 'libOpenGL.so.0'):
        (tmp_path / name).write_bytes(b'\x7fELF')
    monkeypatch.setattr(linux_runtime.subprocess, 'check_output', lambda argv, **_: objdump(
        ['libOpenGL.so.0'] if Path(argv[-1]).name == 'Game' else ['libGLdispatch.so.0']))
    with pytest.raises(ValueError, match=r'Game needs libOpenGL\.so\.0\. Link libGL\.so\.1'):
        linux_runtime.assert_complete(tmp_path)


@pytest.mark.skipif(not (sys.platform.startswith('linux') and shutil.which('cmake') and shutil.which('cc')),
                    reason='needs Linux with CMake and a compiler')
@pytest.mark.parametrize('link', [True, False], ids=['desktop', 'no-libGL-link'])
def test_the_engine_links_libgl(tmp_path, link):
    start = (ROOT / 'runner/runner.cmake').read_text().partition('NOT DEFINED OpenGL_GL_PREFERENCE)')
    rule = start[0].rpartition('\n')[2] + start[1] + start[2].partition('\nendif()')[0] + '\nendif()\n'
    assert rule.startswith('if(UNIX')
    libraries, headers = tmp_path / 'host/usr/lib', tmp_path / 'host/usr/include/GL'
    libraries.mkdir(parents=True)
    headers.mkdir(parents=True)
    for header in ('gl.h', 'glx.h'):
        (headers / header).write_text('')
    source = tmp_path / 'main.c'
    source.write_text('void glClear(unsigned mask) { (void)mask; }\n')
    for name, soname in (('libGL', 'libGL.so.1'), ('libOpenGL', 'libOpenGL.so.0'), ('libGLX', 'libGLX.so.0')):
        if link or name != 'libGL':
            subprocess.run(['cc', '-shared', '-fPIC', f'-Wl,-soname,{soname}', source, '-o', libraries / f'{name}.so',
                            *(['-DglClear=glXStub'] if name == 'libGLX' else [])], check=True)
    source.write_text('void glClear(unsigned); int main(int c, char **v) { (void)v; if (c > 5) glClear(0); return 0; }\n')
    (tmp_path / 'CMakeLists.txt').write_text('cmake_minimum_required(VERSION 3.20)\nproject(t C)\n' + rule +
                                             'find_package(OpenGL REQUIRED)\nadd_executable(Game main.c)\n'
                                             'target_link_libraries(Game OpenGL::GL)\n')
    subprocess.run(['cmake', '-S', tmp_path, '-B', tmp_path / 'build', f'-DCMAKE_FIND_ROOT_PATH={tmp_path / "host"}',
                    '-DCMAKE_FIND_ROOT_PATH_MODE_LIBRARY=ONLY', '-DCMAKE_FIND_ROOT_PATH_MODE_INCLUDE=ONLY'], check=True)
    subprocess.run(['cmake', '--build', tmp_path / 'build'], check=True)
    section = linux_runtime.dynamic_section(tmp_path / 'build/Game')
    assert ('libGL.so.1' in section, 'libOpenGL.so.0' in section) == (link, not link)


@pytest.mark.parametrize('name', ['/lib64/ld-linux-x86-64.so.2', '/usr/lib/libc.so.6', 'libm.so.6', 'libGLX.so.0',
                                  'libstdc++.so.6', 'libgcc_s.so.1', 'linux-vdso.so.1', 'libpulse.so.0'])
def test_system_libraries(name):
    assert linux_runtime.provided_by_system(name)


@pytest.mark.parametrize('name', ['libOpenGL.so.0', 'libarchive.so.13', '/usr/lib/libcrypto.so.3', 'libzstd.so.1', 'libmd.so.0'])
def test_bundled_libraries(name):
    assert not linux_runtime.provided_by_system(name)


def test_a_missing_library_refuses(monkeypatch):
    monkeypatch.setattr(linux_runtime.subprocess, 'run', lambda *_, **__: SimpleNamespace(stdout='\tlibx.so.1 => not found\n'))
    with pytest.raises(ValueError, match='Unresolved ELF dependency: libx.so.1'):
        list(linux_runtime.dependencies('Game'))


@pytest.mark.parametrize('versions, problem', [
    (['GLIBC_2.2.5', 'GLIBC_2.35', 'GLIBCXX_3.4.30', 'CXXABI_1.3.13', 'GCC_3.3.1', 'GLIBC_PRIVATE'], None),
    (['GLIBC_2.35', 'GLIBC_2.38'], r'glibc 2\.35: Game needs GLIBC_2\.38\.'),
    (['GLIBCXX_3.4.32'], 'GLIBCXX_3.4.32'), (['GLIBC_2.34', 'GLIBC_ABI_DT_RELR'], 'GLIBC_ABI_DT_RELR'), (['CXXABI_1.3.15'], 'CXXABI_1.3.15'), (['GCC_14.0.0'], 'GCC_14.0.0')])
def test_floor(tmp_path, monkeypatch, versions, problem):
    (tmp_path / 'Game').write_bytes(b'\x7fELF')
    (tmp_path / 'README.md').write_text('no program')
    monkeypatch.setattr(linux_runtime.subprocess, 'check_output', lambda *_, **__: objdump(versions=versions))
    if problem is None:
        linux_runtime.assert_floor(tmp_path)
    else:
        with pytest.raises(ValueError, match=problem):
            linux_runtime.assert_floor(tmp_path)


def test_notices_name_the_way_out_without_a_debian_database(tmp_path, monkeypatch):
    monkeypatch.setattr(linux_notices.shutil, 'which', lambda _: None)
    with pytest.raises(ValueError, match=r'dpkg-query\): libz\.so\.1\. Build releases with tools/linux_container\.py'):
        linux_notices.collect_linux_notices(tmp_path, {'libz.so.1': Path('/usr/lib/libz.so.1')})


@pytest.fixture
def packaging(tmp_path, monkeypatch):
    """package() up to the stage, with a title that needs nothing."""
    build = tmp_path / 'build'
    build.mkdir()
    for name in ('Game', 'Game.exe'):
        (build / name).write_bytes(b'program 1.0')
    for name in ('assert_release_sources', 'assert_source_history', 'assert_no_build_paths'):
        monkeypatch.setattr(package_game, name, lambda *_, **__: None)
    return SimpleNamespace(stage=tmp_path / 'stage', output=tmp_path / 'out/Game.tar.gz')


def test_an_existing_path_is_named_before_anything_is_written(packaging, tmp_path):
    packaging.stage.mkdir()
    (packaging.stage / 'mine').write_text('kept')
    with pytest.raises(ValueError, match='Stage already exists: .*Choose a new path'):
        package_game.package(tmp_path, tmp_path / 'build', packaging.stage, packaging.output, {}, [])
    assert (packaging.stage / 'mine').read_text() == 'kept'
    (packaging.stage / 'mine').unlink()
    packaging.stage.rmdir()
    packaging.output.parent.mkdir()
    packaging.output.write_text('kept')
    with pytest.raises(ValueError, match='Output already exists: '):
        package_game.package(tmp_path, tmp_path / 'build', packaging.stage, packaging.output, {}, [])
    assert not packaging.stage.exists() and packaging.output.read_text() == 'kept'


def test_a_wrong_review_name_is_refused_before_the_build(packaging, tmp_path, monkeypatch):
    monkeypatch.setattr(package_game, 'assert_release_sources', lambda *_: pytest.fail('went on'))
    monkeypatch.setattr(sys, 'argv', ['package_game.py', '--title', str(tmp_path), '--rom', 'x', '--build-dir', str(tmp_path / 'b'),
                                      '--cache', str(tmp_path / 'c'), '--stage', str(packaging.stage),
                                      '--output', str(packaging.output), '--purpose', 'review'])
    with pytest.raises(ValueError, match=r'must use a \.review name'):
        package_game.main()


def test_an_unfinished_stage_is_removed(packaging):
    with pytest.raises(RuntimeError, match='stop'), package_game.new_stage(packaging.stage):
        (packaging.stage / 'lib').mkdir()
        raise RuntimeError('stop')
    assert not packaging.stage.exists()
    with package_game.new_stage(packaging.stage):
        pass
    with pytest.raises(FileExistsError), package_game.new_stage(packaging.stage):
        pass
    assert packaging.stage.is_dir()


def test_launcher_names_the_packaged_libraries_only_when_there_are_any(tmp_path):
    package_game.write_linux_launcher(tmp_path / 'Game', tmp_path)
    assert 'LD_LIBRARY_PATH' not in (tmp_path / 'Run.sh').read_text()
    (tmp_path / 'lib').mkdir()
    package_game.write_linux_launcher(tmp_path / 'Game', tmp_path)
    script = (tmp_path / 'Run.sh').read_text()
    assert script.index('RECOMP_HOST_LD_LIBRARY_PATH="${LD_LIBRARY_PATH:-}"') < script.index('export LD_LIBRARY_PATH="$PWD/lib')
    assert script.endswith('exec "./Game" "$@"\n')


@pytest.fixture
def container(tmp_path):
    source, work, game = tmp_path / 'source', tmp_path / 'work', tmp_path / 'my game.rom'
    (source / '.git').mkdir(parents=True)
    work.mkdir()
    game.write_bytes(b'rom')
    return SimpleNamespace(source=source, work=work, input=[game])


def test_container_runs_the_given_command_on_mounted_paths(container):
    command = linux_container.run_command(container, 'image', ['make', 'package'])
    assert f'type=bind,source={container.input[0].resolve()},target=/input/my game.rom,readonly' in command
    assert command[-3:] == ['image', 'make', 'package']


def test_container_refuses(container, tmp_path):
    with pytest.raises(ValueError, match='build command'):
        linux_container.run_command(container, 'image', [])
    container.input *= 2
    with pytest.raises(ValueError, match='same name'):
        linux_container.run_command(container, 'image', ['true'])
    (container.source / '.git').rmdir()
    (container.source / '.git').write_text('gitdir: elsewhere')
    with pytest.raises(ValueError, match='worktree'):
        linux_container.run_command(container, 'image', ['true'])


def test_container_image_follows_the_recipe_and_the_settings(tmp_path):
    recipe = b'ARG BASE=x\nARG RUST=\n'
    settings = tmp_path / 'settings.json'
    settings.write_text('{"RUST": "1.2.3"}')
    values = linux_container.read_settings(settings, recipe)
    assert linux_container.image_command('image', values)[-3:] == ['--build-arg', 'RUST=1.2.3', '-']
    names = {linux_container.image_name(*case) for case in ((recipe, {}), (recipe, values), (b'ARG RUST=\n', values))}
    assert len(names) == 3
    settings.write_text('{"RUSTY": "1.2.3"}')
    with pytest.raises(ValueError, match='no argument RUSTY'):
        linux_container.read_settings(settings, recipe)


def test_container_matches_the_floor_and_the_pins():
    recipe = linux_container.RECIPE.read_bytes()
    text = recipe.decode()
    assert 'ARG BASE=ubuntu:22.04@sha256:' in text and 'ARG GCC=12\n' in text and 'COPY' not in text
    assert linux_runtime.FLOOR['GLIBC'] == (2, 35) and linux_runtime.FLOOR['GCC'] == (12, 0, 0)
    python = json.loads((ROOT / 'tools/release/licenses/content-helpers/SOURCES.json').read_text())['pythons']['linux-x86_64']
    assert f'ARG PYTHON_URL={python["url"]}\nARG PYTHON_SHA256={python["sha256"]}\n' in text
    settings = linux_container.read_settings(ROOT / 'packaging/linux/settings.json', recipe)
    assert f'channel = "{settings["RUST"]}"' in (ROOT / 'recompiler-rs/rust-toolchain.toml').read_text()


@pytest.mark.skipif(not (sys.platform.startswith('linux') and shutil.which('gcc') and shutil.which('objdump')),
                    reason='needs a Linux compiler')
def test_a_real_program(tmp_path, monkeypatch):
    source = tmp_path / 'main.c'
    source.write_text('#include <stdio.h>\nint main(void) { return puts("x") < 0; }\n')
    subprocess.run(['gcc', str(source), '-o', str(tmp_path / 'Game')], check=True)
    assert linux_runtime.copy_libraries(tmp_path / 'Game', tmp_path / 'lib') == {}
    assert any(v.startswith('GLIBC_') for v in linux_runtime.required_versions(tmp_path / 'Game'))
    monkeypatch.setitem(linux_runtime.FLOOR, 'GLIBC', (2, 0))
    with pytest.raises(ValueError, match='Game needs GLIBC_'):
        linux_runtime.assert_floor(tmp_path)
