"""The setup host's deferred rebuild script (host/snesrecomp_rebuild_script.h):
a failed configure or build must stop it, and it must not need PowerShell."""
import os
from pathlib import Path
import shutil
import subprocess
import time

import pytest

ROOT = Path(__file__).resolve().parents[1]

HARNESS = r"""
#include "snesrecomp_rebuild_script.h"
int main(int argc, char **argv) {
  SnesrecompRebuildScript s = {999999999, argv[2], argv[3], argv[4], argv[5], "game", "A 100% game", ""};
  FILE *f = argc == 6 ? fopen(argv[1], "wb") : NULL;
  if (!f) return 1;
  snesrecomp_write_rebuild_script(f, &s);
  return fclose(f);
}
"""


# Stands in for cmake (fails at the step FAKE_FAILS names) and for the game.
FAKE = r"""
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
int main(int argc, char **argv) {
  const char *fails = getenv("FAKE_FAILS"), *started = getenv("FAKE_STARTED");
  if (argc == 2 && !strcmp(argv[1], "--launcher")) {
    FILE *f = fopen(started, "w");
    return f ? fclose(f) : 1;
  }
  const char *step = argc > 1 && !strcmp(argv[1], "--build") ? "build" : "configure";
  printf("said by %s\n", step);
  return strcmp(step, fails) ? 0 : 3;
}
"""


def compile_c(tmp_path, name, source, *flags):
    cc = os.environ.get("CC") or shutil.which("cc") or shutil.which("gcc") or shutil.which("clang")
    if not cc:
        pytest.skip("no C compiler")
    (tmp_path / f"{name}.c").write_text(source)
    exe = tmp_path / f"{name}.exe"
    subprocess.run([cc, "-std=c11", "-Wall", "-Wextra", "-Werror", "-I", str(ROOT / "host"),
                    str(tmp_path / f"{name}.c"), "-o", str(exe), *flags], check=True)
    return exe


def write_script(tmp_path):
    exe = compile_c(tmp_path, "harness", HARNESS)
    build = tmp_path / "build dir"
    build.mkdir()
    script = tmp_path / "rebuild.cmd"
    subprocess.run([str(exe), str(script), str(tmp_path / "cmake.exe"), str(build),
                    str(tmp_path / "game.exe"), str(tmp_path)], check=True)
    return script, build


def test_exit_codes_are_not_hidden_behind_a_pipe(tmp_path):
    text = write_script(tmp_path)[0].read_bytes().decode()
    assert "powershell" not in text.lower()
    steps = [line for line in text.split("\r\n") if line.startswith('"%CMAKE%"')]
    assert len(steps) == 2
    assert all("|" not in step and step.endswith('>>"%LOG%" 2>&1') for step in steps)
    assert "A 100%% game" in text


@pytest.mark.skipif(os.name != "nt", reason="runs the batch script")
@pytest.mark.parametrize("fails", ["", "configure", "build"])
def test_failure_stops_before_the_old_game_starts(tmp_path, fails):
    script, build = write_script(tmp_path)
    compile_c(tmp_path, "cmake", FAKE)
    compile_c(tmp_path, "game", FAKE, "-mwindows")  # no console window from `start`
    started = tmp_path / "started.txt"
    run = subprocess.run(["cmd", "/d", "/c", str(script)], stdin=subprocess.DEVNULL,
                         capture_output=True, text=True, creationflags=subprocess.CREATE_NO_WINDOW,
                         env=dict(os.environ, FAKE_FAILS=fails, FAKE_STARTED=str(started)))
    log = (build / "snesrecomp_rebuild.log").read_text()
    assert "said by configure" in log
    if fails:
        assert run.returncode == 1, run.stdout
        assert f"said by {fails}" in run.stdout and "Build failed" in run.stdout
        assert not started.exists()
    else:
        assert run.returncode == 0, run.stdout
        assert "said by build" in log
        for _ in range(100):  # `start` does not wait for the game
            if started.exists():
                break
            time.sleep(0.1)
        assert started.exists()
