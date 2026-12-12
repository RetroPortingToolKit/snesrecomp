"""ROM-free test of the per-function differential tester (docs/FUNC_DIFF.md).

tests/funcdiff/synth.py recompiles four synthetic routines with the real v2
emitter; tests/funcdiff/harness.c runs them through funcdiff_core (the inputs,
the comparison and the report a port uses) against interp816 on a flat bus.
One routine's interpreter image differs by one byte, standing for a
miscompile; one spins forever on some inputs. A few seconds."""
import os
from pathlib import Path
import shutil
import subprocess
import sys

import pytest

ROOT = Path(__file__).resolve().parents[1]
TOOLCHAIN = Path.home() / ".local/share/retcomm/toolchains/cmake-clang-v1/latest/bin"
EXE = ".exe" if os.name == "nt" else ""


def _find_cc():
    if os.environ.get("CC"):
        return os.environ["CC"]
    for name in ("clang", "gcc", "cc"):
        cand = TOOLCHAIN / (name + EXE)
        if cand.is_file():
            return str(cand)
        if shutil.which(name):
            return shutil.which(name)
    return None


@pytest.fixture(scope="module")
def harness(tmp_path_factory):
    cc = _find_cc()
    if not cc:
        pytest.skip("C compiler required")
    out = tmp_path_factory.mktemp("funcdiff")
    subprocess.run([sys.executable, str(ROOT / "tests/funcdiff/synth.py"), str(out)],
                   cwd=ROOT, check=True, timeout=300)
    exe = out / ("harness" + EXE)
    build = subprocess.run(
        [cc, "-std=c11", "-O1", "-w", "-I", str(ROOT / "runner/src"), "-I", str(ROOT / "runner/src/snes"),
         str(ROOT / "tests/funcdiff/harness.c"), str(ROOT / "runner/src/snes/funcdiff_core.c"),
         str(ROOT / "runner/src/snes/interp816.c"), str(out / "synth_gen.c"), "-o", str(exe)],
        capture_output=True, text=True, timeout=600)
    assert build.returncode == 0, build.stdout[-4000:] + build.stderr[-4000:]
    return exe


def _run(exe, *args):
    return subprocess.run([str(exe), *args], capture_output=True, text=True, timeout=120)


def _summary(stdout, target):
    lines = [l for l in stdout.splitlines() if l.startswith(f"[funcdiff] ${target} trials=")]
    assert len(lines) == 1, stdout[-4000:]
    return lines[0]


def test_core_selftest(harness):
    run = _run(harness, "--selftest")
    assert run.returncode == 0 and "selftest ok" in run.stdout, run.stdout + run.stderr


@pytest.mark.parametrize("target", ["008000", "008040"])
def test_correct_routines_pass(harness, target):
    run = _run(harness, "--target", target, "--trials", "300", "--seed", "5", "--ram", "7E0000:7E00FF")
    assert run.returncode == 0, run.stdout[-4000:]
    assert " pass=300 " in _summary(run.stdout, target)


def test_hang_is_stopped_and_reported(harness):
    run = _run(harness, "--target", "008060", "--trials", "200", "--seed", "1", "--ram", "7E0030:7E0030")
    assert run.returncode == 0, run.stdout[-4000:]        # both sides hung: the code, not the recompiler
    line = _summary(run.stdout, "008060")
    hung = int(line.split("hung interp/compiled/both=0/0/")[1].split()[0])
    assert 20 < hung < 120, line                           # about a quarter of the inputs spin


def test_miscompile_found_and_rerun(harness):
    run = _run(harness, "--target", "008080", "--trials", "100", "--seed", "9", "--ram", "7E0040:7E0045")
    assert run.returncode == 1, run.stdout[-4000:]
    fails = [l for l in run.stdout.splitlines() if " FAIL: " in l]
    assert fails, run.stdout[-4000:]
    trial = fails[0].split(" trial ")[1].split()[0]
    rerun = [l for l in run.stdout.splitlines() if f"SNESRECOMP_FUNCDIFF_TRIAL={trial}" in l]
    assert rerun and "SNESRECOMP_FUNCDIFF_SEED=9" in rerun[0], run.stdout[-4000:]
    again = _run(harness, "--target", "008080", "--trials", "100", "--seed", "9", "--ram", "7E0040:7E0045",
                 "--trial", trial)
    assert again.returncode == 1
    assert fails[0] in again.stdout, again.stdout          # the same inputs and the same first difference
