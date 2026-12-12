"""tools/tas: segments.sh setup/check end to end with a fake runner, and ramcmp.py, on synthetic dumps (no ROM, no BizHawk)."""
import pathlib
import subprocess
import sys

import pytest

TAS = pathlib.Path(__file__).resolve().parent.parent / "tools" / "tas"

FAKE_RUNNER = r'''#!/usr/bin/env python3
"""Stands in for a build: writes the dumps and states the environment asks for (WRAM content is a function of the game frame)."""
import os, sys
a = sys.argv[1:]
start = int(os.environ.get("SNESRECOMP_GAME_FRAME_START", "0"))
if "--load-state" in a:
    p = a[a.index("--load-state") + 1]
    if not os.path.exists(p) or os.path.getsize(p) == 0:
        print("load state %s FAILED to load" % p); sys.exit(3)
def wram(n):
    b = bytearray(0x20000)
    for k in range(0x200, 0x20000, 0x1000):
        b[k] = (n + k) & 0xFF
    diff = os.environ.get("FAKE_DIFF")           # "N:ADDR": a build bug from game frame N on
    if diff and n >= int(diff.split(":")[0]):
        b[int(diff.split(":")[1], 16)] ^= 0xFF
    return bytes(b)
for var, name, ext, size in (("SNESRECOMP_RAM_SAVE", "wram", "bin", None), ("SNESRECOMP_STATE_SAVE", "state", "state", 16)):
    v = os.environ.get(var)
    if v:
        d, frames = v.split(":", 1)
        os.makedirs(d, exist_ok=True)
        for n in frames.split(","):
            if int(n) > start:
                open(os.path.join(d, "%s_%06d.%s" % (name, int(n), ext)), "wb").write(wram(int(n)) if size is None else b"S" * size)
sys.exit(0)
'''


@pytest.fixture
def tier(tmp_path):
    exe = tmp_path / "fake_runner"
    exe.write_text(FAKE_RUNNER)
    exe.chmod(0o755)
    (tmp_path / "game.sfc").write_bytes(b"\0" * 0x8000)
    (tmp_path / "in.txt").write_text("# no input\n")
    seg = tmp_path / "seg"
    r = subprocess.run(["bash", str(TAS / "segments.sh"), "setup", str(seg), str(exe), str(tmp_path / "game.sfc"),
                        str(tmp_path / "in.txt"), "300", "100"], capture_output=True, text=True)
    assert r.returncode == 0, r.stdout + r.stderr
    return tmp_path, exe, seg


def check(tmp, exe, seg, **env):
    import os
    return subprocess.run(["bash", str(TAS / "segments.sh"), "check", str(seg), str(exe), str(tmp / "game.sfc"),
                           "--jobs", "3", "--out", str(tmp / "out")], capture_output=True, text=True,
                          env={**os.environ, **env})


def test_setup_saves_states_and_reference_dumps(tier):
    tmp, exe, seg = tier
    assert sorted(p.name for p in (seg / "states").iterdir()) == ["state_000100.state", "state_000200.state"]
    assert sorted(p.name for p in (seg / "ref").iterdir()) == ["wram_000100.bin", "wram_000200.bin", "wram_000300.bin"]
    assert "CHECKPOINTS" in (seg / "segments.conf").read_text()


def test_check_passes_when_nothing_differs(tier):
    r = check(*tier)
    assert r.returncode == 0, r.stdout
    assert "0 of 3 segments failed" in r.stdout and "0 of 3 segments differ" in r.stdout


def test_check_fails_on_any_differing_byte(tier):
    r = check(*tier, FAKE_DIFF="200:5000")
    assert r.returncode == 1
    assert "1 of 3 segments failed" in r.stdout or "2 of 3 segments failed" in r.stdout
    assert "FAIL" in r.stdout and "005000" in r.stdout.replace("W05000", "005000")


def test_check_ignores_scratch_and_stack_page(tier):
    r = check(*tier, FAKE_DIFF="100:0005")          # direct-page scratch: ignored by design
    assert r.returncode == 0 and "0 of 3 segments failed" in r.stdout
    r = check(*tier, FAKE_DIFF="100:0150")          # stack page
    assert r.returncode == 0


def test_check_names_a_refused_state(tier):
    tmp, exe, seg = tier
    (seg / "states" / "state_000100.state").write_bytes(b"")
    r = check(tmp, exe, seg)
    assert r.returncode == 1 and "FAILED to load" in r.stdout and "never ran" in r.stdout


def test_ramcmp_reports_new_differences(tmp_path):
    a, b = tmp_path / "a", tmp_path / "b"
    a.mkdir(); b.mkdir()
    for n, bad in ((10, None), (20, 0x30), (30, 0x30)):
        x = bytearray(0x20000); y = bytearray(x)
        if bad is not None:
            y[bad] = 7
        (a / f"wram_{n}.bin").write_bytes(x); (b / f"wram_{n}.bin").write_bytes(y)
    r = subprocess.run([sys.executable, "-I", str(TAS / "ramcmp.py"), str(a), str(b), "--place", "10", "11"],
                       capture_output=True, text=True)
    assert r.returncode == 0
    lines = r.stdout.splitlines()
    assert "3 game frames on both sides" in lines[0]
    assert "0 bytes differ" in lines[1] and "1 bytes differ, new: 00030(00/07)" in lines[2] and "new" not in lines[3]
