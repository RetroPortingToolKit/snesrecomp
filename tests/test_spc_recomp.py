"""SPC700 recompiler (docs/SPC_RECOMP.md): the quick tier of its
single-instruction differential fuzzer (fuzz/spcfuzz, 4,096 seeded cases
against spc.c) and a staleness check of the generated unit-test driver
(tests/spc/spc_recomp_test_gen.c, run by tests/run_c_tests.sh)."""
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


def test_spcfuzz_quick(tmp_path):
    if not _have_compiler():
        pytest.skip("C compiler required")
    run = subprocess.run(
        [sys.executable, str(ROOT / "fuzz/spcfuzz/run.py"), "--quick",
         "--seed", "1", "--jobs", "4", "--out", str(tmp_path)],
        cwd=ROOT, capture_output=True, text=True, timeout=600)
    assert run.returncode == 0, run.stdout[-8000:] + run.stderr[-4000:]
    assert " 0 mismatches" in run.stdout, run.stdout[-8000:]


def test_spc_recomp_unit_driver_current():
    run = subprocess.run(
        [sys.executable, str(ROOT / "tests/spc/make_spc_recomp_test.py"), "--check"],
        cwd=ROOT, capture_output=True, text=True, timeout=120)
    assert run.returncode == 0, run.stdout + run.stderr
