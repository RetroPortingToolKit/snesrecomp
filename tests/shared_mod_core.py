"""Link standalone C fixtures to the same mod-core implementation as the runner."""
from functools import lru_cache
from pathlib import Path
import os
import shutil
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
CORE = ROOT / 'external/shared-cores/recomp-mod-core'


@lru_cache(maxsize=1)
def link_flags():
    # CXX: C++17 compiler used to build recomp-mod-core for the tests; falls back to g++ then clang++ on PATH.
    compiler = os.environ.get('CXX') or shutil.which('g++') or shutil.which('clang++')
    if not compiler:
        raise RuntimeError('A C++17 compiler is required by recomp-mod-core')
    build = ROOT / 'build/test-mod-core'
    build.mkdir(parents=True, exist_ok=True)
    obj = build / 'runtime.o'
    subprocess.run([compiler, '-std=c++17', '-O1', '-I', str(CORE / 'include'),
                    '-c', str(CORE / 'src/runtime.cpp'), '-o', str(obj)], check=True)
    return [str(obj), str(CORE / 'src/rmod_crc32.c'),
            str(CORE / 'src/rmod_sha256.c'),
            '-lc++' if sys.platform == 'darwin' else '-lstdc++']
