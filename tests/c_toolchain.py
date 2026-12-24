"""C compiler discovery shared by tests that build small C harnesses.

Order: $CC (the configured toolchain -- CI and the job queue set it), then a
compiler on PATH, then the compiler of an active MSYS2 environment
($MINGW_PREFIX / $MSYSTEM_PREFIX, set by its shells). No install location is
hard-coded. Returns None when nothing is found; callers skip.
"""
import os
import pathlib
import shutil


def find_c_compiler():
    cc = os.environ.get('CC')
    if cc:
        return cc
    for name in ('gcc', 'cc', 'clang'):
        found = shutil.which(name)
        if found:
            return found
    for var in ('MINGW_PREFIX', 'MSYSTEM_PREFIX'):
        prefix = os.environ.get(var)
        if prefix:
            for exe in ('gcc.exe', 'gcc'):
                candidate = pathlib.Path(prefix) / 'bin' / exe
                if candidate.is_file():
                    return str(candidate)
    return None
