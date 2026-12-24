"""A title's data_dir (title.json, host_paths.h): its writable folder, and no
fallback to the executable's own folder when the data_dir cannot be used.

Builds tests/host/data_dir_test.c with and without SNESRECOMP_TITLE_DATA_DIR
into a scratch folder that stands for the player's folder, where another
executable's rom.cfg already sits.
"""
import os
import pathlib
import subprocess
import sys

import pytest

from c_toolchain import find_c_compiler

REPO = pathlib.Path(__file__).resolve().parents[2]
SRC = REPO / 'runner' / 'src'
TEST = REPO / 'tests' / 'host' / 'data_dir_test.c'
MOD_CORE = REPO / 'external' / 'shared-cores' / 'recomp-mod-core'


def build(cc, folder, data_dir, *flags):
    exe = folder / 'data_dir_test.exe'
    defines = [f'-DSNESRECOMP_TITLE_DATA_DIR="{data_dir}"'] if data_dir else []
    run = subprocess.run(
        [cc, '-std=c11', '-O1', '-UNDEBUG', '-Wall', '-Wextra', '-Werror', *defines, *flags,
         '-I', str(SRC), '-I', str(MOD_CORE / 'include'), str(TEST), str(SRC / 'host_paths.c'),
         str(SRC / 'launcher_cache.c'), str(SRC / 'fixed_content.c'), str(SRC / 'rom_patch.c'),
         str(SRC / 'sha256.c'), str(MOD_CORE / 'src' / 'rmod_sha256.c'), str(SRC / 'crc32.c'),
         '-o', str(exe)], capture_output=True, text=True, timeout=300)
    assert run.returncode == 0, run.stderr[-3000:]
    return exe


@pytest.mark.parametrize('data_dir', [None, 'FixtureData'])
def test_writable_folder(tmp_path, data_dir):
    cc = find_c_compiler()
    if not cc:
        pytest.skip('C compiler required')
    folder = tmp_path / 'player'
    folder.mkdir()
    exe = build(cc, folder, data_dir)
    (folder / 'rom.cfg').write_text('C:/other/base.sfc\n', encoding='utf-8')   # the base exe's
    run = subprocess.run([str(exe), 'ok', str(exe)], cwd=tmp_path, capture_output=True, text=True,
                         timeout=60)
    assert run.returncode == 0, run.stdout + run.stderr
    if data_dir:
        assert (folder / data_dir / 'rom.cfg').read_text().strip() == 'C:/roms/game.sfc'
        assert (folder / 'rom.cfg').read_text().strip() == 'C:/other/base.sfc'
    else:
        assert (folder / 'rom.cfg').read_text().strip() == 'C:/roms/game.sfc'


def test_unusable_data_dir_has_no_fallback(tmp_path):
    cc = find_c_compiler()
    if not cc:
        pytest.skip('C compiler required')
    folder = tmp_path / 'player'
    folder.mkdir()
    exe = build(cc, folder, 'FixtureData')
    (folder / 'FixtureData').write_text('a file, not a folder', encoding='utf-8')
    (folder / 'rom.cfg').write_text('C:/other/base.sfc\n', encoding='utf-8')   # the base exe's
    start = tmp_path / 'start'
    start.mkdir()
    run = subprocess.run([str(exe), 'blocked', str(exe)], cwd=start, capture_output=True, text=True,
                         timeout=60)
    assert run.returncode == 0, run.stdout + run.stderr
    assert (folder / 'rom.cfg').read_text().strip() == 'C:/other/base.sfc'
    assert sorted(p.name for p in start.iterdir()) == []
    assert (folder / 'FixtureData').is_file()


def step(exe, cwd, *args, temp=None):
    """Run one startup step from `cwd`; the first output line and the rest."""
    env = dict(os.environ)
    if temp:
        env.update(TEMP=str(temp), TMP=str(temp), TMPDIR=str(temp))
    run = subprocess.run([str(exe), *args], cwd=cwd, env=env, capture_output=True, text=True, timeout=60)
    assert run.returncode == 0, run.stdout + run.stderr
    output = ''.join(l for l in run.stdout.splitlines(True) if not l.startswith('[config.ini] '))
    first, _, rest = output.partition('\n')
    return first, rest


def witnesses(root):
    found = sorted(p.relative_to(root).as_posix() for p in root.rglob('witness'))
    for p in root.rglob('witness'):
        p.unlink()
    return found


@pytest.fixture
def cc():
    found = find_c_compiler()
    if not found:
        pytest.skip('C compiler required')
    return found


@pytest.mark.parametrize('data_dir', [None, 'FixtureData'])
def test_start_enters_the_writable_folder(tmp_path, cc, data_dir):
    """Every start ends outside the shared folder when the title has a
    data_dir; without one nothing changes from before."""
    folder, elsewhere = tmp_path / 'player', tmp_path / 'profile'
    folder.mkdir(), elsewhere.mkdir()
    exe = build(cc, folder, data_dir)
    own = f'player/{data_dir}/witness' if data_dir else 'player/witness'
    for cwd in (folder, elsewhere):
        assert step(exe, cwd, 'enter', '0')[0] == 'entered 1'
        assert witnesses(tmp_path) == [own]
    # --config: the caller's folder stands ...
    assert step(exe, elsewhere, 'enter', '1')[0] == 'entered 0'
    assert witnesses(tmp_path) == ['profile/witness']
    # ... except the shared one: saves/ there are the other executable's.
    assert step(exe, folder, 'enter', '1')[0] == ('entered 1' if data_dir else 'entered 0')
    assert witnesses(tmp_path) == [own]
    # A run report from a run that ended before that step.
    assert step(exe, folder, 'leave')[0] == 'left 1'
    assert witnesses(tmp_path) == [own]
    assert step(exe, elsewhere, 'leave')[0] == 'left 1'
    assert witnesses(tmp_path) == ['profile/witness']


def test_start_refuses_without_the_data_dir(tmp_path, cc):
    folder, elsewhere, temp = tmp_path / 'player', tmp_path / 'profile', tmp_path / 'temp'
    folder.mkdir(), elsewhere.mkdir(), temp.mkdir()
    exe = build(cc, folder, 'FixtureData')
    (folder / 'FixtureData').write_text('a file, not a folder', encoding='utf-8')
    before = sorted(p.name for p in folder.iterdir())
    for cwd, explicit in ((folder, '0'), (elsewhere, '0'), (folder, '1')):
        first, reason = step(exe, cwd, 'enter', explicit)
        assert first == 'entered -1'
        assert reason.startswith('Fixture Hack keeps its settings and saves in the folder\n')
        assert 'FixtureData' in reason and 'cannot be created or written' in reason
    # The refused run's report goes to the temp folder, not the shared one.
    assert step(exe, folder, 'leave', temp=temp)[0] == 'left 1'
    assert witnesses(tmp_path) == ['temp/FixtureData/witness']
    assert sorted(p.name for p in folder.iterdir()) == before
    # Nowhere at all: nothing is written.
    (temp / 'FixtureData').rmdir()
    (temp / 'FixtureData').write_text('also a file', encoding='utf-8')
    assert step(exe, folder, 'leave', temp=temp)[0] == 'left 0'
    assert sorted(p.name for p in folder.iterdir()) == before


@pytest.mark.parametrize('data_dir', [None, 'FixtureData'])
def test_run_report_of_a_refused_start(tmp_path, cc, data_dir):
    """last_run_report.json is written on every exit, also by a start refused
    before its folder was entered: never over the other executable's."""
    folder, temp = tmp_path / 'player', tmp_path / 'temp'
    folder.mkdir(), temp.mkdir()
    exe = folder / 'report.exe'
    defines = [f'-DSNESRECOMP_TITLE_DATA_DIR="{data_dir}"'] if data_dir else []
    libs = ['-ldbghelp'] if os.name == 'nt' else ['-lpthread']
    run = subprocess.run(
        [cc, '-std=gnu11', '-O1', '-DSNESRECOMP_TRACE=0', '-DSNESRECOMP_POST_MORTEM_TIER2=0', *defines,
         '-I', str(SRC), '-I', str(SRC / 'desktop'), str(REPO / 'tests' / 'host' / 'post_mortem_dir_test.c'),
         str(SRC / 'desktop' / 'post_mortem.c'), str(SRC / 'host_paths.c'), *libs, '-o', str(exe)],
        capture_output=True, text=True, timeout=300)
    assert run.returncode == 0, run.stderr[-3000:]
    report = folder / 'last_run_report.json'
    report.write_text('the base run', encoding='utf-8')
    if data_dir:
        (folder / data_dir).write_text('a file, not a folder', encoding='utf-8')
    env = dict(os.environ, TEMP=str(temp), TMP=str(temp), TMPDIR=str(temp))
    run = subprocess.run([str(exe)], cwd=folder, env=env, capture_output=True, text=True, timeout=60)
    assert run.returncode == 0, run.stdout + run.stderr
    if data_dir:
        assert report.read_text(encoding='utf-8') == 'the base run'
        assert (temp / data_dir / 'last_run_report.json').is_file()
    else:
        assert report.read_text(encoding='utf-8').startswith('{')


@pytest.mark.parametrize('data_dir', [None, 'FixtureData'])
def test_host_folder_step_seeds_the_config(tmp_path, cc, data_dir):
    """What host_main.c calls: enter the folder, then a config.ini to run with,
    never one beside the executable for a data_dir title."""
    folder, elsewhere = tmp_path / 'player', tmp_path / 'profile'
    folder.mkdir(), elsewhere.mkdir()
    exe = build(cc, folder, data_dir)
    own = folder / data_dir if data_dir else folder
    (elsewhere / 'config.ini').write_text('the profile\n', encoding='utf-8')
    if data_dir:
        (folder / 'config.ini').write_text('the base run\n', encoding='utf-8')     # another executable's
    assert step(exe, elsewhere, 'start', '0')[0] == 'entered 1'
    assert witnesses(tmp_path) == [(own / 'witness').relative_to(tmp_path).as_posix()]
    assert (own / 'config.ini').read_text(encoding='utf-8') == '[seeded]\n'
    (own / 'config.ini').write_text('the player\n', encoding='utf-8')
    assert step(exe, folder, 'start', '0')[0] == 'entered 1'                        # kept from now on
    assert (own / 'config.ini').read_text(encoding='utf-8') == 'the player\n'
    if data_dir:
        assert (folder / 'config.ini').read_text(encoding='utf-8') == 'the base run\n'
    # --config: the caller's, nothing seeded.
    (elsewhere / 'config.ini').unlink()
    witnesses(tmp_path)
    assert step(exe, elsewhere, 'start', '1')[0] == 'entered 0'
    assert sorted(p.name for p in elsewhere.iterdir()) == ['witness']


def test_host_folder_step_refuses_and_writes_nothing(tmp_path, cc):
    folder, elsewhere = tmp_path / 'player', tmp_path / 'profile'
    folder.mkdir(), elsewhere.mkdir()
    exe = build(cc, folder, 'FixtureData')
    (folder / 'FixtureData').write_text('a file, not a folder', encoding='utf-8')
    before = sorted(p.name for p in folder.iterdir())
    for cwd in (folder, elsewhere):
        first, reason = step(exe, cwd, 'start', '0')
        assert first == 'entered -1' and 'cannot be created or written' in reason
    assert sorted(p.name for p in folder.iterdir()) == before
    assert not list(elsewhere.iterdir())


def where(exe, cwd, program, path=None):
    env = dict(os.environ, PATH=path if path is not None else os.environ['PATH'])
    run = subprocess.run([str(exe), 'where', program], cwd=cwd, env=env, capture_output=True, text=True, timeout=60)
    assert run.returncode == 0, run.stdout + run.stderr
    rows = dict(line.split(' ', 1) for line in run.stdout.splitlines() if line.split(' ', 1)[0] in
                ('exe', 'assets', 'entered', 'config'))
    return {k: v if k == 'entered' or v == '?' else pathlib.Path(v).resolve() for k, v in rows.items()}


@pytest.mark.parametrize('data_dir', [None, 'FixtureData'])
def test_platform_that_cannot_name_the_executable(tmp_path, cc, data_dir):
    """Neither Windows, macOS nor Linux: argv[0] tells, else the start folder.
    A data_dir title starts there too, in its own folder."""
    folder, elsewhere = tmp_path / 'player', tmp_path / 'profile'
    folder.mkdir(), elsewhere.mkdir()
    exe = build(cc, folder, data_dir, '-DSNESRECOMP_NO_EXE_QUERY')
    own = folder / data_dir if data_dir else folder
    # By path, by name through PATH, by a path relative to the start folder.
    for cwd, program, path in ((elsewhere, str(exe), None), (elsewhere, exe.name, str(folder)),
                               (folder, exe.name, ''), (elsewhere, f'../player/{exe.name}', None)):
        got = where(exe, cwd, program, path)
        assert got == {'exe': exe.resolve(), 'assets': (folder / 'assets').resolve(), 'entered': '1',
                       'config': (own / 'config.ini').resolve()}, program
        assert witnesses(tmp_path) == [(own / 'witness').relative_to(tmp_path).as_posix()]
    # Nothing to go by: the folder it was started in, also after entering the
    # data_dir (never a data_dir inside it).
    for program in ('', 'no-such-program'):
        got = where(exe, folder, program, '')
        assert got == {'exe': '?', 'assets': (folder / 'assets').resolve(), 'entered': '1',
                       'config': (own / 'config.ini').resolve()}, program
        assert witnesses(tmp_path) == [(own / 'witness').relative_to(tmp_path).as_posix()]


@pytest.mark.parametrize('os_names_it', [True, False])
def test_boot_opens_no_file_to_find_the_executable(tmp_path, cc, os_names_it):
    """A bare argv[0] used to open one file per PATH entry at every boot."""
    if os_names_it and sys.platform not in ('win32', 'darwin', 'linux'):
        pytest.skip('this platform cannot name the executable')
    exe = tmp_path / 'program_path_probe_test.exe'
    run = subprocess.run(
        [cc, '-std=gnu11', '-O1', '-Wall', '-Wextra', '-Werror', *([] if os_names_it else ['-DSNESRECOMP_NO_EXE_QUERY']),
         '-I', str(SRC), str(REPO / 'tests' / 'host' / 'program_path_probe_test.c'), '-o', str(exe)],
        capture_output=True, text=True, timeout=300)
    assert run.returncode == 0, run.stderr[-3000:]
    folders = [tmp_path / name for name in ('a', 'b', 'c')]
    env = dict(os.environ, PATH=os.pathsep.join(map(str, folders)))
    run = subprocess.run([str(exe), 'game-by-name'], cwd=tmp_path, env=env, capture_output=True, text=True, timeout=60)
    assert run.returncode == 0, run.stdout + run.stderr
    # Not found here: three PATH entries and the start folder, once in all.
    asked = 'asked 0 found 1' if os_names_it else 'asked 4 found 0'
    assert run.stdout.splitlines() == ['recorded 0', asked, asked]
