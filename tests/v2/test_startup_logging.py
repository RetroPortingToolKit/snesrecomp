"""Session logs of executables that share a folder (runner/src/desktop/startup.c).

Two executables stand in one player folder, as a title and a derived title with
a data_dir do; each keeps its session logs and logging.ini to itself, and a
data_dir that cannot be used moves the log to the temp folder, never beside the
other executable's logs.
"""
import os
import pathlib
import subprocess

import pytest

from c_toolchain import find_c_compiler

REPO = pathlib.Path(__file__).resolve().parents[2]
SRC = REPO / 'runner' / 'src'
TEST = REPO / 'tests' / 'host' / 'startup_logging_test.c'


def build(cc, folder, name, data_dir):
    exe = folder / f'{name}.exe'
    defines = [f'-DSNESRECOMP_TITLE_DATA_DIR="{data_dir}"'] if data_dir else []
    run = subprocess.run(
        [cc, '-std=gnu11', '-O1', '-UNDEBUG', '-Wall', *defines, '-I', str(SRC), str(TEST),
         str(SRC / 'desktop' / 'startup.c'), str(SRC / 'host_paths.c'), '-lpthread', '-o', str(exe)],
        capture_output=True, text=True, timeout=300)
    assert run.returncode == 0, run.stderr[-3000:]
    return exe


def start(exe, temp):
    env = {k: v for k, v in os.environ.items() if not k.endswith('LOG_CONSOLE')}
    env.update(TEMP=str(temp), TMP=str(temp), TMPDIR=str(temp), HOME=str(temp),
               XDG_STATE_HOME=str(temp / 'state'))
    run = subprocess.run([str(exe), exe.stem], cwd=exe.parent, env=env, capture_output=True, text=True,
                         timeout=60)
    assert run.returncode == 0, run.stdout + run.stderr
    assert f'err from {exe.stem}' in run.stderr


def logs(root):
    """Session logs under `root`: folder -> which executables wrote there."""
    found = {}
    for path in root.rglob('session-*.log'):
        text = path.read_text(encoding='utf-8')
        found.setdefault(path.parent.relative_to(root).as_posix(), []).extend(
            line[len('err from '):] for line in text.splitlines() if line.startswith('err from '))
    return {k: sorted(v) for k, v in found.items()}


@pytest.fixture
def player(tmp_path):
    cc = find_c_compiler()
    if not cc:
        pytest.skip('C compiler required')
    folder, temp = tmp_path / 'player', tmp_path / 'temp'
    folder.mkdir(), temp.mkdir()
    return folder, temp, build(cc, folder, 'Base', None), build(cc, folder, 'Derived', 'DerivedData')


def test_each_executable_logs_in_its_own_folder(player):
    folder, temp, base, derived = player
    start(derived, temp)
    assert logs(folder) == {'DerivedData/logs': ['Derived']}
    assert not (folder / 'logs').exists()
    start(base, temp)
    assert logs(folder) == {'DerivedData/logs': ['Derived'], 'logs': ['Base']}
    assert logs(temp) == {}


def test_logging_ini_is_not_shared(player):
    """The base title's [Logging] Console=1 (no session file) is not read."""
    folder, temp, _, derived = player
    (folder / 'logging.ini').write_text('[Logging]\nConsole=1\n', encoding='utf-8')
    start(derived, temp)
    assert logs(folder) == {'DerivedData/logs': ['Derived']}


def test_unusable_data_dir_logs_to_temp(player):
    """The host refuses to start then; the reason must still be on record."""
    folder, temp, _, derived = player
    (folder / 'DerivedData').write_text('a file, not a folder', encoding='utf-8')
    start(derived, temp)
    assert logs(folder) == {}
    assert not (folder / 'logs').exists()
    found = logs(temp)
    assert len(found) == 1 and list(found.values()) == [['Derived']], found
    assert 'StartupLoggingFixture' in next(iter(found))
