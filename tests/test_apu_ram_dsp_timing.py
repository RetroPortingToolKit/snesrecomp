"""Execute the SPC700 / S-DSP shared-RAM access-cycle checks."""
import os
from pathlib import Path
import shutil
import subprocess
import pytest

ROOT = Path(__file__).resolve().parents[1]


def test_apu_ram_dsp_timing(tmp_path):
    compiler = os.environ.get("CC") or shutil.which("gcc") or shutil.which("clang")
    if os.name == "nt" and Path("C:/msys64/mingw64/bin/gcc.exe").is_file():
        compiler = "C:/msys64/mingw64/bin/gcc.exe"
    if not compiler:
        pytest.skip("C compiler required")
    exe = tmp_path / ("ramdsp.exe" if os.name == "nt" else "ramdsp")
    sources = ["tests/audio/apu_ram_dsp_timing_test.c", "runner/src/snes/apu.c",
        "runner/src/snes/spc.c", "runner/src/snes/dsp.c", "runner/src/snes/dsp_clock.c",
        "runner/src/execution_mode.c"]
    build = subprocess.run([compiler, "-std=c11", "-O1", "-DSNESRECOMP_DSP_NATIVE_MIX=0",
        "-Irunner/src", "-Irunner/src/snes",
        *sources, "-o", str(exe)], cwd=ROOT, capture_output=True, text=True)
    assert build.returncode == 0, build.stdout + build.stderr
    env = {k: v for k, v in os.environ.items()
           if k != "SNESRECOMP_SPC_ACCESS_CYCLES"}
    run = subprocess.run([str(exe)], capture_output=True, text=True, env=env)
    assert run.returncode == 0, run.stdout + run.stderr
