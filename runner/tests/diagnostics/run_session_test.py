"""Drive the Gameplay Diagnostics session scenarios in an isolated directory."""
from pathlib import Path
import os
import re
import shutil
import subprocess
import sys
import tempfile

exe = str(Path(sys.argv[1]).resolve())
tool = Path(__file__).resolve().parents[3] / "tools" / "replay_diagnostic.py"


def run(work, *args, env_extra=None, expect=0):
    env = os.environ | {"SDL_AUDIODRIVER": "dummy", "SDL_VIDEODRIVER": "dummy",
                        "TEST_REPLAY_DIR": str(work)} | (env_extra or {})
    result = subprocess.run([exe, *map(str, args)], cwd=work, env=env,
                            capture_output=True, text=True)
    output = result.stdout + result.stderr
    if result.returncode != expect:
        raise SystemExit(f"{args}: exit {result.returncode}, expected {expect}\n{output}")
    return output


def recorded_path(output):
    return Path(next(l for l in reversed(output.splitlines()) if l.endswith(".replay") and "[" not in l))


def segments(work, stem):
    return sorted(work.glob(f"{stem}-*.replay"))


def check_tool(segment, expect=0):
    result = subprocess.run([sys.executable, str(tool), str(segment), "--check"],
                            capture_output=True, text=True)
    if result.returncode != expect:
        raise SystemExit(f"tool --check {segment.name}: exit {result.returncode}\n"
                         f"{result.stdout}{result.stderr}")


# Under the build tree (ctest cwd), never the system temp drive.
with tempfile.TemporaryDirectory(prefix="snes-replay-session-", dir=Path.cwd()) as root:
    work = Path(root)
    last = recorded_path(run(work, "record"))
    stem = last.name.rsplit("-", 1)[0]
    recorded = segments(work, stem)
    # 1500 executions, a rewind and suspended speculative frames: >= 3 segments.
    assert len(recorded) >= 4, recorded
    head = recorded[0].read_text().splitlines()[:6]
    assert head[0] == "TESTREPLAY 1" and head[1] == "BUILD 1.0 rev engine target", head
    assert head[4] == "RECORDS RV" and head[5] == "MODE lle", head
    for suffix in (".sav", ".config.ini", ".mods.txt"):
        assert all(Path(str(s) + suffix).exists() or suffix == ".config.ini" for s in recorded), suffix
    for segment in recorded:
        check_tool(segment)
        out = run(work, "play", segment)
        assert "finished=1 failed=0" in out, out

    # A changed completed-frame hash is the first divergence.
    text = recorded[1].read_text().splitlines()
    index = next(i for i, line in enumerate(text) if line.startswith("H ") and i > 40)
    fields = text[index].split()
    fields[2] = f"{int(fields[2], 16) ^ 1:08x}"
    text[index] = " ".join(fields)
    bad = work / "diverged.replay"
    bad.write_text("\n".join(text) + "\n", newline="\r\n")  # an editor's CRLF is tolerated
    shutil.copy2(str(recorded[1]) + ".sav", str(bad) + ".sav")
    out = run(work, "play", bad, expect=2)
    assert "FIRST DIVERGENCE" in out, out

    # Identity: different ROM, different build, oversized/damaged checkpoint.
    out = run(work, "rom2", recorded[0], expect=2)
    assert "different source ROM" in out, out
    text = recorded[0].read_text().replace("BUILD 1.0 rev", "BUILD 0.9 rev", 1)
    other = work / "other-build.replay"
    other.write_text(text, newline="")
    shutil.copy2(str(recorded[0]) + ".sav", str(other) + ".sav")
    out = run(work, "play", other, expect=2)
    assert "different runtime build" in out, out
    damaged = work / "damaged.replay"
    shutil.copy2(recorded[0], damaged)
    data = bytearray(Path(str(recorded[0]) + ".sav").read_bytes())
    data[100] ^= 0xff
    Path(str(damaged) + ".sav").write_bytes(data)
    out = run(work, "play", damaged, expect=2)
    assert "damaged" in out, out
    mods = Path(str(recorded[0]) + ".mods.txt").read_text()
    assert mods == "test.gameplay@1/feature level=2\n", mods
    out = run(work, "play", recorded[0], env_extra={"TEST_MODS": "other@1/feature\n"}, expect=2)
    assert "different gameplay mods" in out, out
    out = run(work, "blocked", recorded[0], expect=2)
    assert "test blocker" in out, out

    # An interrupted final input replays and then reports incomplete.
    hang = recorded_path(run(work, "hang"))
    check_tool(hang)
    out = run(work, "play", hang, expect=2)
    assert "incomplete checkpoint" in out, out

    # A small checkpoint budget evicts whole old segments with their sidecars.
    evict_last = recorded_path(run(work, "evict", env_extra={"TEST_REPLAY_HISTORY_MIB": "2"}))
    evict_stem = evict_last.name.rsplit("-", 1)[0]
    kept = segments(work, evict_stem)
    assert kept and not kept[0].name.endswith("-000001.replay"), kept
    assert not list(work.glob(f"{evict_stem}-000001.replay*")), "evicted sidecars remain"
    out = run(work, "play", kept[0])
    assert "finished=1 failed=0" in out, out
print("SNES REPLAY SESSION CHECKS PASSED")
