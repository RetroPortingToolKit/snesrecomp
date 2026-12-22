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
  SnesrecompRebuildScript s = {999999999, argv[2], argv[3], argv[4], argv[5], "game", "A 100% game", argv[6]};
  FILE *f = argc == 7 ? fopen(argv[1], "wb") : NULL;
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
  const char *names[] = {"PATH", "CC", "CXX", "SDL3_DIR", "ZLIB_ROOT", "PYTHONHOME"};
  for (int i = 0; i < 6; ++i) printf("%s=%s\n", names[i], getenv(names[i]) ? getenv(names[i]) : "");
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


def write_script(tmp_path, pack=""):
    exe = compile_c(tmp_path, "harness", HARNESS)
    build = tmp_path / "build dir"
    build.mkdir()
    script = tmp_path / "rebuild.cmd"
    subprocess.run([str(exe), str(script), str(tmp_path / "cmake.exe"), str(build),
                    str(tmp_path / "game.exe"), str(tmp_path), str(pack)], check=True)
    return script, build


def test_exit_codes_are_not_hidden_behind_a_pipe(tmp_path):
    text = write_script(tmp_path)[0].read_bytes().decode()
    assert "powershell" not in text.lower()
    steps = [line for line in text.split("\r\n") if line.startswith('"%CMAKE%"')]
    assert len(steps) == 2
    assert all("|" not in step and step.endswith('>>"%LOG%" 2>&1') for step in steps)
    assert "A 100%% game" in text


def run_script(tmp_path, script, fails="", codepage=437, **env):
    compile_c(tmp_path, "cmake", FAKE)
    compile_c(tmp_path, "game", FAKE, "-mwindows")  # no console window from `start`
    started = tmp_path / "started.txt"
    run = subprocess.run(f'cmd /d /s /c "chcp {codepage} >nul & "{script}""', stdin=subprocess.DEVNULL,
                         capture_output=True, text=True, creationflags=subprocess.CREATE_NO_WINDOW,
                         env=dict(os.environ, FAKE_FAILS=fails, FAKE_STARTED=str(started), **env))
    return run, started


# Shaped like cmake-clang-v1 1.0.14's env.bat. That one has LF line endings and a
# dash that is not ASCII in a comment: on a UTF-8 console, cmd loses its place in
# such a file and ends the script that called it.
ENV_BAT = r"""@echo off
set "PACK_ROOT=%~dp0"
set "PACK_ROOT=%PACK_ROOT:~0,-1%"
echo ;%PATH%; | find /I ";%PACK_ROOT%\bin;" >nul
if errorlevel 1 set "PATH=%PACK_ROOT%\bin;%PATH%"
echo ;%PATH%; | find /I ";%PACK_ROOT%\python;" >nul
if errorlevel 1 set "PATH=%PACK_ROOT%\python;%PATH%"
set "CC=%PACK_ROOT%\bin\clang.exe"
set "CXX=%PACK_ROOT%\bin\clang++.exe"
set "PYTHONHOME="
set "PYTHONPATH="
rem Host deps live under deps/ — never ZLIB_ROOT=PACK_ROOT
rem (mingw include/math.h poisons libc++).
if exist "%PACK_ROOT%\deps\include\zlib.h" (
  set "ZLIB_ROOT=%PACK_ROOT%\deps"
)
if exist "%PACK_ROOT%\deps\lib\cmake\SDL3\SDL3Config.cmake" (
  set "SDL3_DIR=%PACK_ROOT%\deps\lib\cmake\SDL3"
) else if exist "%PACK_ROOT%\deps\lib\cmake\SDL3\SDL3-config.cmake" (
  set "SDL3_DIR=%PACK_ROOT%\deps\lib\cmake\SDL3"
)
"""


@pytest.mark.skipif(os.name != "nt", reason="runs the batch script")
@pytest.mark.parametrize("newline, codepage, name, config", [
    ("\n", 65001, "pack (x86)", "SDL3Config.cmake"),
    ("\n", 437, "pack (x86)", "SDL3-config.cmake"),
    ("\r\n", 65001, "pack", None),
    ("\r\n", 437, "100% pack", "SDL3Config.cmake"),
], ids=["lf-utf8-console", "lf", "crlf-no-deps", "percent-in-path"])
def test_builds_with_the_pack_whatever_its_env_bat_holds(tmp_path, newline, codepage, name, config):
    pack = tmp_path / name
    for d in ("bin", "python", "deps/include", "deps/lib/cmake/SDL3"):
        (pack / d).mkdir(parents=True)
    (pack / "env.bat").write_bytes(ENV_BAT.replace("\n", newline).encode("utf-8"))
    if config:
        (pack / "deps/include/zlib.h").touch()
        (pack / "deps/lib/cmake/SDL3" / config).touch()
    script, build = write_script(tmp_path, pack)
    run, started = run_script(tmp_path, script, codepage=codepage, PYTHONHOME="elsewhere", CC="", CXX="", SDL3_DIR="", ZLIB_ROOT="")
    assert run.returncode == 0, run.stdout + run.stderr
    log = (build / "snesrecomp_rebuild.log").read_text()
    for step in ("configure", "build"):
        seen = dict(line.split("=", 1) for line in log.split(f"said by {step}\n")[1].splitlines()[:6])
        path = seen["PATH"].split(";")
        assert {str(pack / "bin"), str(pack / "python")} == set(path[:2])
        assert seen["CC"] == str(pack / "bin" / "clang.exe")
        assert seen["CXX"] == str(pack / "bin" / "clang++.exe")
        assert seen["SDL3_DIR"] == (str(pack / "deps/lib/cmake/SDL3") if config else "")
        assert seen["ZLIB_ROOT"] == (str(pack / "deps") if config else "")
        assert seen["PYTHONHOME"] == ""


@pytest.mark.skipif(os.name != "nt", reason="runs the batch script")
@pytest.mark.parametrize("fails", ["", "configure", "build"])
def test_failure_stops_before_the_old_game_starts(tmp_path, fails):
    script, build = write_script(tmp_path)
    run, started = run_script(tmp_path, script, fails)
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
