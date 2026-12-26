"""A GLSL preset's frame history, run on a pretend OpenGL (no GPU needed)."""
import os
from pathlib import Path
import shutil
import subprocess

import pytest

ROOT = Path(__file__).resolve().parents[1]


def test_previous_frames_are_the_shaders_own(tmp_path):
    cc = os.environ.get("CC") or shutil.which("cc") or shutil.which("gcc")
    if not cc:
        pytest.skip("C compiler unavailable")
    preset = tmp_path / "history.glslp"
    preset.write_text("shaders = 1\nshader0 = history.glsl\n", encoding="utf-8")
    (tmp_path / "history.glsl").write_text("void main() {}\n", encoding="utf-8")
    exe = tmp_path / ("glsl_history.exe" if os.name == "nt" else "glsl_history")
    built = subprocess.run(
        [cc, "-std=gnu11", "-O1", "-w",
         "-I", str(ROOT / "runner/src"), "-I", str(ROOT / "runner/src/desktop"),
         "-I", str(ROOT / "third_party/gl_core"), "-I", str(ROOT / "third_party"),
         str(ROOT / "tests/host/glsl_history_test.c"), str(ROOT / "runner/src/util.c"),
         "-lm", "-o", str(exe)],
        capture_output=True, text=True)
    assert built.returncode == 0, built.stdout + built.stderr
    ran = subprocess.run([str(exe), str(preset)], capture_output=True, text=True)
    assert ran.returncode == 0, ran.stdout + ran.stderr
