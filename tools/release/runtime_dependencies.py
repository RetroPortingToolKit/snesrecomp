"""Python entry point to the canonical Windows PE dependency checker."""
from __future__ import annotations

from pathlib import Path
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "external/shared-cores/recomp-platform-core"))
from recomp_windows import stage_runtime


def bundle_windows_runtime(stage: Path, search_dirs, *, compiler: Path) -> None:
    """Stage the PE import closure and verify architecture and presence.

    Uses the same pure .NET reader as PowerShell release entry points. Search
    directories are explicit; unrelated PATH entries cannot satisfy imports.
    """
    stage_runtime(stage, search_dirs)
    from .windows_notices import collect_windows_notices
    collect_windows_notices(stage, search_dirs, compiler)
