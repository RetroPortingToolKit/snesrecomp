"""Execute current-build per-clock DSP snapshot and continuation."""
import os
import json
from pathlib import Path
import shutil
import subprocess
import sys
import pytest

ROOT = Path(__file__).resolve().parents[1]


@pytest.mark.parametrize("native", [1, 0])
def test_dsp_clock_snapshot(tmp_path, native):
    compiler = os.environ.get("CC") or shutil.which("gcc") or shutil.which("clang")
    if os.name == "nt" and Path("C:/msys64/mingw64/bin/gcc.exe").is_file():
        compiler = "C:/msys64/mingw64/bin/gcc.exe"
    if not compiler:
        pytest.skip("C compiler required")
    exe = tmp_path / ("snapshot.exe" if os.name == "nt" else "snapshot")
    sources = ["tests/audio/dsp_clock_snapshot_test.c", "runner/src/snes/dsp.c",
        "runner/src/snes/dsp_clock.c", "runner/src/snes/dsp_shadow.c",
        "runner/src/snes/audio_shadow.c", "runner/src/audio_trace.c", "runner/src/execution_mode.c"]
    gc = "-Wl,-dead_strip" if sys.platform == "darwin" else "-Wl,--gc-sections"
    build = subprocess.run([compiler, "-std=c11", "-O1", "-DSNESRECOMP_TRACE=0", "-DSNESRECOMP_DSP_TESTING=1",
        f"-DSNESRECOMP_DSP_NATIVE_MIX={native}",
        "-ffunction-sections", "-fdata-sections", "-Irunner/src", "-Irunner/src/snes",
        *sources, gc, "-lm", "-o", str(exe)], cwd=ROOT, capture_output=True,
        text=True, timeout=60)
    assert build.returncode == 0, build.stdout + build.stderr
    run = subprocess.run([str(exe)], capture_output=True, text=True, timeout=30)
    assert run.returncode == 0, run.stdout + run.stderr

    report = next(json.loads(line)["snesrecomp_audio_services"] for line in run.stdout.splitlines() if line.startswith("{"))
    assert len(report["live_brr_records"]) <= 16
    assert len(report["miss_records"]) <= 16
    if native:
        assert "BRR reference fetch sweep PASS" in run.stdout
        assert report["live_brr_refreshes"] >= 3
        assert report["transitions"] > 0  # fixture-only requests execute real reference clocks
        for record in report["live_brr_records"] + report["miss_records"]:
            assert len(record["old_bytes"]) == len(record["new_bytes"]) == 18
            assert 0 <= record["groups_read"] <= 4
            assert "sample_index" in record and "frame" in record
