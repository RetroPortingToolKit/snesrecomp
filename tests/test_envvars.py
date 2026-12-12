"""docs/ENV_VARS.md stays in step with the code's environment reads.

On failure, regenerate it: python tools/envvars.py
"""
import subprocess
import sys
import textwrap
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))
import envvars  # noqa: E402


def test_env_vars_reference_is_current():
    r = subprocess.run([sys.executable, str(ROOT / "tools" / "envvars.py"), "--check"],
                       capture_output=True, text=True, encoding="utf-8", errors="replace")
    assert r.returncode == 0, r.stdout[-4000:] + r.stderr[-2000:]


def _tree(tmp_path):
    src = tmp_path / "runner" / "src"
    src.mkdir(parents=True)
    (tmp_path / "docs").mkdir()
    (tmp_path / "docs" / "GUIDE.md").write_text("- `SNESRECOMP_DOCONLY=1` turns on the documented thing.\n")
    (src / "a.c").write_text(textwrap.dedent("""\
        #include <stdlib.h>
        #include <stdio.h>
        #define PREFIX "SNESRECOMP_"
        static const char *Knob(const char *name) {
          char buf[64];
          snprintf(buf, sizeof(buf), "SNESRECOMP_%s", name);
          return getenv(buf);
        }
        static int env_int(const char *name, int def) {
          const char *v = getenv(name);
          return v ? atoi(v) : def;
        }
        int f(int n) {
          /* SNESRECOMP_DIRECT=1: the direct read. */
          const char *a = getenv("SNESRECOMP_DIRECT");
          const char *b = Knob("WRAPPED");
          int c = env_int("SNESRECOMP_DEPTH", 8);
          const char *d = getenv(PREFIX "CONCAT");
          const char *e = getenv("SNESRECOMP_DOCONLY");
          char t[32];
          snprintf(t, sizeof t, "SNESRECOMP_DSP%d_ROM", n);
          const char *g = getenv(t);
          return !!a + !!b + c + !!d + !!e + !!g;
        }
        """))
    (tmp_path / "tools").mkdir()
    (tmp_path / "tools" / "t.py").write_text(textwrap.dedent("""\
        import os
        JOBS = os.environ.get("SNESRECOMP_JOBS", "4")  # SNESRECOMP_JOBS: parallel jobs.
        NAME = os.environ.get(JOBS)
        """))
    return tmp_path


def test_scanner_resolves_helpers_and_flags_drift(tmp_path):
    root = _tree(tmp_path)
    text = envvars.render(str(root))
    for name in ("SNESRECOMP_DIRECT", "SNESRECOMP_WRAPPED", "SNESRECOMP_DEPTH",
                 "SNESRECOMP_CONCAT", "SNESRECOMP_DOCONLY", "SNESRECOMP_JOBS"):
        assert "### `%s`" % name in text, name
    assert "### `SNESRECOMP_DSP<n>_ROM`" in text
    assert "the direct read" in text
    assert "parallel jobs" in text
    assert "docs/GUIDE.md" in text
    assert "## Needs a description" in text  # WRAPPED, DEPTH and CONCAT have none
    assert "os.environ.get(JOBS)" in text    # listed as unresolved

    out = root / "docs" / "ENV_VARS.md"
    out.write_text(text, encoding="utf-8")
    assert envvars.main(["--check", "--root", str(root)]) == 0
    a = root / "runner" / "src" / "a.c"
    a.write_text(a.read_text().replace("the direct read", "a changed description"))
    assert envvars.main(["--check", "--root", str(root)]) == 1
