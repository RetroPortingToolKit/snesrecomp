import json
from pathlib import Path
import sys

import pytest

from tools import tas_explore as explore
from tools import tas_inputs as tas

FAKE = Path(__file__).with_name("tas_fake_emulator.py")


@pytest.fixture
def rom(tmp_path):
    path = tmp_path / "authored.sfc"
    path.write_bytes(b"authored input-adapter fixture, not commercial game data\0")
    return path


@pytest.fixture
def recording(tmp_path, rom):
    runs = [{"frames": 37 + index, "masks": [1 << (index % 12)]} for index in range(30)]
    path = tmp_path / "movie.json"
    tas.write_recording(tas.make_recording(rom, runs), path)
    return path


class Clock:
    """Advances one second per reading, so a budget is a count of steps."""

    def __init__(self):
        self.now = 0.0

    def __call__(self):
        self.now += 1.0
        return self.now


def fake():
    return explore.Emulator([sys.executable, str(FAKE)])


def test_weighted_tasks_follow_yield_with_a_floor_for_the_least_served_technique():
    # Splices find instructions, pads find none: after the first tie (pads
    # first, as deepeel orders kinds), splices win every pick except one start
    # in eight, which goes to the technique served least.
    cuts = [{"frame": 100 * index, "slot": index, "found": 0} for index in range(10)]
    walk = explore.weighted_tasks(cuts, {})
    picks, name = [], None
    try:
        name, item, cohort = next(walk)
        while True:
            if name.endswith("-0"):
                picks.append(name.split("-")[2])
            name, item, cohort = walk.send({"keys": 10 if cohort == "recorded_segments" else 0,
                                            "seconds": 1.0, "snapshots": []})
    except StopIteration:
        pass
    assert picks[:8] == ["random"] + ["splice"] * 6 + ["random"]
    assert len(picks) == 23 and picks.count("random") == 13   # 10 cuts x 2, three more power-on pad tasks


def test_snapshots_join_the_pool_and_productive_tasks_play_again():
    cuts = [{"frame": 0, "slot": 0, "found": 0}, {"frame": 300, "slot": 1, "found": 0}]
    walk = explore.weighted_tasks(cuts, {})
    names = []
    name, item, cohort = next(walk)
    try:
        while True:
            names.append(name)
            snaps = [{"frame": 30, "slot": 9, "found": 5000}] if name == "item00000-p00-random-0" else []
            keys = 64 if name == "item00000-p00-random-0" else 0
            name, item, cohort = walk.send({"keys": keys, "seconds": 1.0, "snapshots": snaps})
    except StopIteration:
        pass
    # The snapshot (item 5, after two cuts and three power-on items) outranks the quiet cut.
    assert names.index("item00005-p00-random-0") < names.index("item00001-p00-random-0")
    assert "item00000-p01-random-0" in names and "item00000-p01-splice-0" not in names


def test_explorer_runs_every_phase_against_a_protocol_server(recording, rom):
    timeline = tas.Timeline(tas.load_recording(recording, rom))
    emulator = fake()
    try:
        summary = explore.Explorer(emulator, timeline, minutes=30, clock=Clock(), cut_frames=300).explore()
    finally:
        emulator.close()
    assert summary["movie_frames"] == timeline.frame_count
    assert set(summary["landings_by_phase"]) >= {"movie", "boot_attract", "post_movie"}
    assert summary["trials"] > 0
    assert summary["landings"] == sum(summary["landings_by_phase"].values())


def test_gaps_skip_variants_the_program_already_compiles():
    landings = [
        {"kind": "call", "target_pc24": "0x008005", "entry_mx": "M1X1", "emulation": "0",
         "site_pc24": "0x008000", "first_frame": "3", "last_frame": "9", "hits": "4"},
        {"kind": "goto", "target_pc24": "0x008005", "entry_mx": "M1X1", "emulation": "0",
         "site_pc24": "0x008100", "first_frame": "5", "last_frame": "5", "hits": "1"},
        {"kind": "call", "target_pc24": "0x00800A", "entry_mx": "M0X0", "emulation": "0",
         "site_pc24": "0x008000", "first_frame": "4", "last_frame": "4", "hits": "1"},
    ]
    every = explore.gaps(landings)
    assert [(g["target_pc24"], g["entry_mx"]) for g in every] == [("0x008005", "M1X1"), ("0x00800A", "M0X0")]
    assert every[0]["site_kinds"] == ["call_gap", "goto_gap"] and every[0]["hits"] == 5
    program = {"nodes": {"008005:M1X1": {"disposition": "aot_eligible"}}}
    assert [g["target_pc24"] for g in explore.gaps(landings, program)] == ["0x00800A"]


def test_cli_writes_landings_gaps_and_summary(tmp_path, recording, rom):
    out = tmp_path / "out"
    manifest = tmp_path / "program_manifest.json"
    manifest.write_text(json.dumps({"nodes": {"008005:M1X1": {}}}))
    code = explore.main([str(recording), "--rom", str(rom), "--out", str(out), "--minutes", "0.05",
                         "--program-manifest", str(manifest), "--", sys.executable, str(FAKE), "{rom}"])
    assert code == 0
    summary = json.loads((out / "summary.json").read_text())
    gaps = json.loads((out / "gaps.json").read_text())["gaps"]
    assert (out / "landings.csv").is_file()
    assert summary["gaps"] == len(gaps) > 0
    assert all(g["target_pc24"] != "0x008005" for g in gaps)


def test_cli_requires_an_emulator_command(tmp_path, recording, rom):
    with pytest.raises(SystemExit):
        explore.main([str(recording), "--rom", str(rom), "--out", str(tmp_path / "out")])
