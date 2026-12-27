"""The session log keeps every byte when stdout and stderr are written at the same time."""
import os
import pathlib
import shutil
import subprocess

import pytest

ROOT = pathlib.Path(__file__).resolve().parents[1]
WRITES, WIDTH = 400, 40

PROGRAM = r'''
#include <process.h>
#include <stdio.h>
#include <windows.h>
#include "startup.h"
static unsigned __stdcall errors(void *unused) {
  (void)unused;
  for (int i = 0; i < WRITES; i++) fprintf(stderr, "%s\n", ERR);
  return 0;
}
int main(void) {
  SnesDesktopStartupLogging("test", "TEST");
  HANDLE other = (HANDLE)_beginthreadex(NULL, 0, errors, NULL, 0, NULL);
  if (!other) return 3;
  for (int i = 0; i < WRITES; i++) printf("%s\n", OUT);
  WaitForSingleObject(other, INFINITE);
  SnesDesktopFinishLogging();
  return 0;
}
'''


@pytest.fixture(scope='module')
def program(tmp_path_factory):
    if os.name != 'nt':
        pytest.skip('the Windows log file')
    cc = os.environ.get('CC') or shutil.which('cc') or shutil.which('gcc')
    if not cc:
        pytest.skip('C compiler required')
    out = tmp_path_factory.mktemp('session-log')
    source, exe = out / 'main.c', out / 'main.exe'
    source.write_text(f'#define WRITES {WRITES}\n#define OUT "{"#" * WIDTH}"\n#define ERR "{"~" * WIDTH}"\n' + PROGRAM)
    desktop = ROOT / 'runner/src/desktop'
    built = subprocess.run([cc, '-I', str(desktop), '-I', str(ROOT / 'runner/src'), str(source),
                            str(desktop / 'startup.c'), str(ROOT / 'runner/src/host_paths.c'), '-o', str(exe)], capture_output=True, text=True)
    assert built.returncode == 0, built.stderr
    return exe


# NUL is how a double-click starts the game: the streams write the file
# directly. A pipe is a launcher that reads them: two threads forward the text.
@pytest.mark.parametrize('stream', [subprocess.DEVNULL, subprocess.PIPE], ids=['direct', 'piped'])
def test_no_write_is_lost(program, tmp_path, stream):
    env = {k: v for k, v in os.environ.items() if not k.endswith('_LOG_CONSOLE')}
    for run in range(5):
        data = tmp_path / str(run)
        data.mkdir()
        exe = shutil.copy(program, data)     # the logs folder is beside the program
        ran = subprocess.run([str(exe)], stdin=subprocess.DEVNULL, stdout=stream, stderr=stream,
                             env=env, timeout=60)
        assert ran.returncode == 0
        log, = (data / 'logs').glob('session-*.log')
        text = log.read_bytes()
        # Lines may interleave; the count of each stream's own character may not change.
        assert (text.count(b'#'), text.count(b'~')) == (WRITES * WIDTH, WRITES * WIDTH), f'run {run}'
