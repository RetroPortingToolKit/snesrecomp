"""Quick tier of the single-instruction differential fuzzer (fuzz/insnfuzz):
400 seeded random cases plus the pinned regressions, recompiled C against
interp816. Deterministic for a fixed seed; a few seconds. See
docs/INSN_FUZZ.md."""
import os
from pathlib import Path
import shutil
import subprocess
import sys

import pytest

ROOT = Path(__file__).resolve().parents[1]
TOOLCHAIN = Path.home() / ".local/share/retcomm/toolchains/cmake-clang-v1/latest/bin"


def _have_compiler():
    if os.environ.get("CC"):
        return True
    exe = ".exe" if os.name == "nt" else ""
    return any((TOOLCHAIN / (n + exe)).is_file() or shutil.which(n)
               for n in ("clang", "gcc", "cc"))


def test_insnfuzz_quick(tmp_path):
    if not _have_compiler():
        pytest.skip("C compiler required")
    run = subprocess.run(
        [sys.executable, str(ROOT / "fuzz/insnfuzz/run.py"), "--quick",
         "--seed", "1", "--jobs", "4", "--out", str(tmp_path)],
        cwd=ROOT, capture_output=True, text=True, timeout=600)
    assert run.returncode == 0, run.stdout[-8000:] + run.stderr[-4000:]
    assert " 0 state mismatches" in run.stdout, run.stdout[-8000:]
