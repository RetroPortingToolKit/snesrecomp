"""The state-restore observer runs last, once per restore (file, memory, rollback).

tests/restore_observer/restore_observer_test.c includes the production
common_rtl.c whole and drives every restore entry point with a title whose
on_state_loaded and exec_state_load copy saved host state back; the observer
must see the state the game will resume with. It also drives RtlSaveLoad's
refused slot loads (another game selection, no identity, older or newer
format, not allowed now, damaged, empty) and checks each reaches g_rtl_load_refused_observer -- the desktop host's on-screen toast."""
import pathlib
import subprocess
import sys

import pytest

ROOT = pathlib.Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / 'tests'))
from c_toolchain import find_c_compiler  # noqa: E402


def test_restore_observer_runs_after_the_games_restore(tmp_path):
    cc = find_c_compiler()
    if not cc:
        pytest.skip('C compiler required')
    src = ROOT / 'runner' / 'src'
    exe = tmp_path / 'restore_observer_test.exe'
    cmd = [cc, '-std=c11', '-O2', '-flto', '-fwhole-program', '-ffunction-sections',
           '-fdata-sections', '-DSNESRECOMP_TRACE=0', '-DSNESRECOMP_SDL3=1', '-DSDL_MAIN_HANDLED',
           '-I' + str(src / 'desktop'), '-I' + str(src),
           '-I' + str(ROOT / 'external/shared-cores/recomp-persistence-core/include'),
           '-I' + str(ROOT / 'external/shared-cores/recomp-audio-core/include'),
           str(ROOT / 'tests/restore_observer/restore_observer_test.c'),
           str(ROOT / 'external/shared-cores/recomp-audio-core/src/recomp_audio.c'),
           str(ROOT / 'external/shared-cores/recomp-persistence-core/src/atomic_file.c'),
           str(src / 'snapshot_guard.c'), str(src / 'crc32.c'),
           '-Wl,--gc-sections', '-lm', '-o', str(exe)]
    built = subprocess.run(cmd, capture_output=True, text=True)
    if built.returncode != 0 and 'SDL' in built.stderr and 'No such file' in built.stderr:
        pytest.skip('SDL3 headers required by the desktop config header')
    assert built.returncode == 0, built.stdout + built.stderr
    run = subprocess.run([str(exe)], cwd=tmp_path, capture_output=True, text=True, timeout=60)
    assert run.returncode == 0, run.stdout + run.stderr
    assert 'restore observer:' in run.stdout and 'PASS' in run.stdout
    assert 'slot load refusals: reported to the host with the slot and why PASS' in run.stdout
    # The log words match the class: only damaged files are called damaged.
    lines = [l for l in run.stderr.splitlines() if l.startswith('*** Loading slot')]
    for words in ('saved by an older build, in a state format', 'saved by a newer build',
                  'takes no save states right now', 'damaged or not a state'):
        assert any(words in l for l in lines), words
    assert not any('damaged' in l and 'build' in l for l in lines)
