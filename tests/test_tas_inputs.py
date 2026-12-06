"""Authored movie fixtures and independently specified SNES button expectations."""
import base64
from copy import deepcopy
import hashlib
import io
import json
from pathlib import Path
import zipfile

import pytest

from tools import tas_inputs as tas


@pytest.fixture
def rom(tmp_path):
    path = tmp_path / "authored.sfc"
    path.write_bytes(b"authored input-adapter fixture, not commercial game data\0")
    return path


def zipped(members):
    raw = io.BytesIO()
    with zipfile.ZipFile(raw, "w", compression=zipfile.ZIP_DEFLATED) as archive:
        for name, data in members.items():
            archive.writestr(name, data)
    return raw.getvalue()


def bk2_members(rom, *, ports=2, md5=False):
    # Deliberately use a different order from the runner's bits. Glyphs are not
    # button names; only their positions have meaning under the declared key.
    buttons = ["Right", "Left", "Down", "Up", "Start", "Select", "B", "A", "Y", "X", "L", "R"]
    key = "#Reset|Power|" + "".join("#" + "|".join(f"P{p} {b}" for b in buttons) + "|"
                                  for p in range(1, ports + 1))
    frames = []
    for index in range(12):
        p1 = "." * index + "?" + "." * (11 - index)
        p2 = "." * (11 - index) + "!" + "." * index
        frames.append("|..|" + p1 + "|" + (p2 + "|" if ports == 2 else ""))
    h = hashlib.md5 if md5 else hashlib.sha1
    header = f"MovieVersion BizHawk v2.0\nPlatform SNES\nCore BSNES\nSHA1 {h(rom.read_bytes()).hexdigest()}\n"
    return {"Header.txt": header, "Input Log.txt": "[Input]\nLogKey:" + key + "\n" +
            "\n".join(frames) + "\n[/Input]\n", "SyncSettings.json":
            json.dumps({"o": {"LeftPort": 1, "RightPort": 1 if ports == 2 else 0,
                              "RegionOverride": 0, "FastPPU": True}})}


def movie_path(tmp_path, members, suffix="bk2"):
    path = tmp_path / ("fixture." + suffix)
    path.write_bytes(zipped(members))
    return path


def flatten(runs):
    return [tuple(run["masks"]) for run in runs for _ in range(run["frames"])]


@pytest.mark.parametrize("md5", [False, True])
@pytest.mark.parametrize("ports", [1, 2])
def test_bk2_all_buttons_follow_logkey_and_keep_ports_separate(rom, tmp_path, md5, ports):
    path = movie_path(tmp_path, bk2_members(rom, ports=ports, md5=md5))
    recording = tas.import_bk2(path, rom)
    expected = [128, 64, 32, 16, 8, 4, 1, 256, 2, 512, 1024, 2048]
    assert flatten(recording["runs"]) == [tuple([mask] + ([expected[11 - i]] if ports == 2 else []))
                                            for i, mask in enumerate(expected)]
    assert recording["frame_count"] == 12
    assert recording["ports"] == ports
    origin = recording["origin"]
    assert origin["metadata"]["rom_binding"]["algorithm"] == ("md5" if md5 else "sha1")
    assert base64.b64decode(origin["original"]["base64"]) == path.read_bytes()
    assert origin["metadata"]["sync_settings"]["o"]["FastPPU"] is True
    assert tas.validate_recording(recording, rom) == recording


@pytest.mark.parametrize("change,match", [
    (lambda m: m.update({"CoreState": b"state"}), "state-bearing"),
    (lambda m: m.update({"SaveRam": b"sram"}), "state-bearing"),
    (lambda m: m.update({"../Input Log.txt": b"bad"}), "state-bearing"),
    (lambda m: m.update({"Header.txt": m["Header.txt"] + "StartsFromSavestate True\n"}), "state/save-RAM"),
    (lambda m: m.update({"Header.txt": m["Header.txt"] + "StartsFromSaveRam True\n"}), "state/save-RAM"),
    (lambda m: m.update({"Header.txt": m["Header.txt"].replace("Platform SNES", "Platform SGB")}), "SNES BizHawk"),
    (lambda m: m.update({"Header.txt": m["Header.txt"] + "Region PAL\n"}), "PAL"),
    (lambda m: m.update({"Input Log.txt": m["Input Log.txt"].replace("|..|", "|R.|", 1)}), "reset/power"),
    (lambda m: m.update({"Input Log.txt": m["Input Log.txt"].replace("P1 Right", "P1 Mouse X")}), "12-button"),
    (lambda m: m.update({"Input Log.txt": m["Input Log.txt"].replace("P2 Right", "P3 Right")}), "layout"),
    (lambda m: m.update({"Input Log.txt": m["Input Log.txt"].replace("|..|", "|..|x", 1)}), "input cell"),
    (lambda m: m.update({"SyncSettings.json": '{"o":{"RegionOverride":2}}'}), "region override"),
    (lambda m: m.update({"SyncSettings.json": '{"o":{"RightPort":"Mouse"}}'}), "controller setting"),
    (lambda m: m.update({"SyncSettings.json": '{"o":{"RightPort":3}}'}), "controller setting"),
    (lambda m: m.update({"SyncSettings.json": '{"o":{"RightPort":0}}'}), "differs from LogKey"),
])
def test_bk2_rejects_unsupported_semantics(rom, tmp_path, change, match):
    members = bk2_members(rom)
    change(members)
    with pytest.raises(ValueError, match=match):
        tas.import_bk2(movie_path(tmp_path, members), rom)


def test_bk2_rom_mismatch_crc_and_duplicate_members_refuse(rom, tmp_path):
    members = bk2_members(rom)
    digest = hashlib.sha1(rom.read_bytes()).hexdigest()
    for replacement in ("a" * 40, "12345678"):
        bad = dict(members, **{"Header.txt": members["Header.txt"].replace(digest, replacement)})
        with pytest.raises(ValueError, match="ROM digest|CRC-only"):
            tas.import_bk2(movie_path(tmp_path, bad), rom)
    raw = io.BytesIO()
    with zipfile.ZipFile(raw, "w") as archive:
        archive.writestr("Header.txt", members["Header.txt"])
        with pytest.warns(UserWarning):
            archive.writestr("Header.txt", members["Header.txt"])
    path = tmp_path / "duplicate.bk2"
    path.write_bytes(raw.getvalue())
    with pytest.raises(ValueError, match="duplicate"):
        tas.import_bk2(path, rom)


def test_movie_original_and_derived_timeline_cannot_be_edited_independently(rom, tmp_path):
    value = tas.import_bk2(movie_path(tmp_path, bk2_members(rom)), rom)
    for edit in (lambda v: v["runs"][0]["masks"].__setitem__(0, 0),
                 lambda v: v["origin"]["metadata"]["header"].update(Core="pretend"),
                 lambda v: v["origin"]["original"].update(sha256="0" * 64)):
        changed = deepcopy(value)
        edit(changed)
        with pytest.raises(ValueError, match="retained original|digest/size"):
            tas.validate_recording(changed)


def lsmv_members(rom, *, ports=2, extended=False):
    pad = "gamepad16" if extended else "gamepad"
    extra = "...." if extended else ""
    rows = ["F. 0 0|B..S....A..." + extra + ("|.Y..u.....LR" + extra if ports == 2 else ""),
            "F. 0 0|............" + extra + ("|............" + extra if ports == 2 else "")]
    return {"gametype": "snes_ntsc\n", "systemid": "lsnes-rr1\n", "controlsversion": "0\n",
            "coreversion": "bsnes v085\n", "rom.sha256": hashlib.sha256(rom.read_bytes()).hexdigest() + "\n",
            "port1": pad + "\n", "port2": (pad if ports == 2 else "none") + "\n",
            "input": "\n".join(rows) + "\n"}


@pytest.mark.parametrize("extended", [False, True])
@pytest.mark.parametrize("ports", [1, 2])
def test_lsmv_standard_pad_order_and_retained_source(rom, tmp_path, ports, extended):
    path = movie_path(tmp_path, lsmv_members(rom, ports=ports, extended=extended), "lsmv")
    recording = tas.import_lsmv(path, rom)
    assert flatten(recording["runs"]) == [tuple([1 + 8 + 256] + ([2 + 16 + 1024 + 2048] if ports == 2 else [])),
                                            tuple([0] * ports)]
    assert recording["origin"]["metadata"]["headers"]["coreversion"] == "bsnes v085"
    assert tas.validate_recording(recording, rom) == recording


@pytest.mark.parametrize("change,match", [
    (lambda m: m.update({"savestate": b"state"}), "state-bearing"),
    (lambda m: m.update({"moviesram.srm": b"sram"}), "state-bearing"),
    (lambda m: m.update({"slota.sha256": b"0" * 64}), "state-bearing"),
    (lambda m: m.update({"rom.sha256": "0" * 64}), "ROM digest"),
    (lambda m: m.update({"gametype": "snes_pal"}), "NTSC"),
    (lambda m: m.update({"gametype": "sgb_ntsc"}), "NTSC"),
    (lambda m: m.update({"port2": "multitap"}), "gamepads only"),
    (lambda m: m.update({"input": m["input"].replace("F.", "..", 1)}), "subframe/reset"),
    (lambda m: m.update({"input": m["input"].replace("F.", "FR", 1)}), "subframe/reset"),
    (lambda m: m.update({"input": m["input"].replace(" 0 0", " 1 0", 1)}), "subframe/reset"),
])
def test_lsmv_rejects_states_timing_subframes_and_unknown_pads(rom, tmp_path, change, match):
    members = lsmv_members(rom)
    change(members)
    with pytest.raises(ValueError, match=match):
        tas.import_lsmv(movie_path(tmp_path, members, "lsmv"), rom)


def test_lsmv_extended_pressed_and_binary_format_refuse(rom, tmp_path):
    members = lsmv_members(rom, extended=True)
    members["input"] = members["input"].replace("A.......", "A...0...", 1)
    with pytest.raises(ValueError, match="extended buttons"):
        tas.import_lsmv(movie_path(tmp_path, members, "lsmv"), rom)
    path = tmp_path / "binary.lsmv"
    path.write_bytes(b"lsmv unsupported binary format")
    with pytest.raises(ValueError, match="Invalid movie ZIP"):
        tas.import_lsmv(path, rom)


def test_zip_bounds_checked_before_inflate(rom, tmp_path, monkeypatch):
    path = movie_path(tmp_path, bk2_members(rom))
    monkeypatch.setattr(tas, "MAX_EXPANDED_BYTES", 20)
    with pytest.raises(ValueError, match="Expanded"):
        tas.import_bk2(path, rom)


def test_canonical_scripted_recording_and_source_validation(rom, tmp_path):
    value = tas.make_recording(rom, [{"frames": 2, "masks": [1, 0]}, {"frames": 3, "masks": [1, 0]},
                                     {"frames": 1, "masks": [0, 256]}])
    assert value["runs"] == [{"frames": 5, "masks": [1, 0]}, {"frames": 1, "masks": [0, 256]}]
    path = tmp_path / "recording.json"
    tas.write_recording(value, path)
    assert tas.load_recording(path, rom) == value
    with pytest.raises(FileExistsError):
        tas.write_recording(value, path)
    path.write_text(json.dumps(value, indent=2))
    with pytest.raises(ValueError, match="canonical"):
        tas.load_recording(path)
    rom.write_bytes(rom.read_bytes() + b"changed")
    with pytest.raises(ValueError, match="ROM binding mismatch"):
        tas.validate_recording(value, rom)


@pytest.mark.parametrize("runs", [[], [{"frames": True, "masks": [0]}], [{"frames": 1, "masks": [True]}],
                                      [{"frames": 1, "masks": [4096]}], [{"frames": -1, "masks": [0]}],
                                      [{"frames": 1, "masks": [0, 0, 0]}],
                                      [{"frames": 1, "masks": [0]}, {"frames": 1, "masks": [0, 0]}]])
def test_bad_explicit_runs_refuse(rom, runs):
    with pytest.raises(ValueError):
        tas.make_recording(rom, runs)


def test_timeline_slicing_detaches_input_and_exact_endpoints(rom):
    value = tas.make_recording(rom, [{"frames": 3, "masks": [1]}, {"frames": 4, "masks": [256]},
                                     {"frames": 2, "masks": [0]}])
    timeline = tas.Timeline(value)
    value["runs"][0]["masks"][0] = 4095
    assert flatten(timeline.slice_runs(2, 5)) == [(1,), (256,), (256,), (256,), (256,)]
    assert timeline.slice_runs(8, 1) == [{"frames": 1, "masks": [0]}]
    for start, count in ((-1, 1), (9, 1), (8, 2), (0, 0)):
        with pytest.raises(ValueError):
            timeline.slice_runs(start, count)


@pytest.mark.parametrize("cohort", tas.COHORTS)
def test_generated_timeline_is_chunk_invariant_and_no_menu_applies_to_both_ports(rom, cohort):
    value = tas.make_recording(rom, [{"frames": 5, "masks": [1, 2]}, {"frames": 3, "masks": [256, 512]}])
    timeline = tas.Timeline(value)
    whole = flatten(tas.generate_runs(timeline, cohort, 123, 0, 109, 7))
    split = []
    for start, count in ((0, 1), (1, 23), (24, 17), (41, 68)):
        split += flatten(tas.generate_runs(timeline, cohort, 123, start, count, 7))
    assert whole == split
    assert whole != flatten(tas.generate_runs(timeline, cohort, 124, 0, 109, 7))
    if cohort == "random_no_menu":
        assert all(not mask & 12 for pads in whole for mask in pads)
    elif cohort == "random_no_start":
        assert all(not mask & 8 for pads in whole for mask in pads)
        assert any(mask & 4 for pads in whole for mask in pads)  # Select stays possible
    elif cohort == "recorded_segments":
        assert set(whole) <= {(1, 2), (256, 512)}


@pytest.mark.parametrize("cohort", tas.COHORTS)
def test_deepeel_pattern_is_chunk_invariant(rom, cohort):
    value = tas.make_recording(rom, [{"frames": 5, "masks": [1, 2]}, {"frames": 3, "masks": [256, 512]}])
    timeline = tas.Timeline(value)
    whole = flatten(tas.generate_runs(timeline, cohort, 9, 0, 2000, 8, "deepeel"))
    split = []
    for start, count in ((0, 1), (1, 299), (300, 701), (1001, 999)):
        split += flatten(tas.generate_runs(timeline, cohort, 9, start, count, 8, "deepeel"))
    assert whole == split and len(whole) == 2000


def test_deepeel_pattern_presses_eight_frames_with_rare_long_holds(rom):
    timeline = tas.Timeline(tas.make_recording(rom, [{"frames": 1, "masks": [0]}]))
    runs = tas.generate_runs(timeline, "random", 3, 0, 60000, 8, "deepeel")
    lengths = [run["frames"] for run in runs]
    # Ordinary presses change every 8 frames; about one block in 32 holds for
    # 0.5-4 s (30-240 frames), as deepeel's CAMP_RANDOM_HOLD.
    assert min(lengths) >= 1 and max(lengths) <= tas.LONG_MAX + 8
    long_holds = sum(1 for n in lengths if n >= tas.LONG_MIN)
    assert 60000 / 8 / 32 * 0.5 < long_holds < 60000 / 8 / 32 * 1.5
    with pytest.raises(ValueError):
        tas.generate_runs(timeline, "random", 3, 0, 10, 8, "sometimes")


def test_deepeel_recorded_segments_last_five_seconds(rom):
    masks = [{"frames": 1, "masks": [n + 1]} for n in range(900)]
    timeline = tas.Timeline(tas.make_recording(rom, masks))
    frames = flatten(tas.generate_runs(timeline, "recorded_segments", 5, 0, 600, 8, "deepeel"))
    # Within each 300-frame segment the movie plays forward one frame at a time.
    for segment in (frames[:300], frames[300:]):
        values = [pads[0] for pads in segment]
        assert all((b - a) % 900 == 1 for a, b in zip(values, values[1:]))


def test_generated_random_first_hold_has_independent_expected_bits(rom):
    timeline = tas.Timeline(tas.make_recording(rom, [{"frames": 1, "masks": [0, 0]}]))
    raw = hashlib.sha256(b"snes-sha256-counter-input-v1\0" + (7).to_bytes(8, "little") +
                         b"random\0" + (0).to_bytes(8, "little")).digest()
    expected = [(raw[0] + 256 * raw[1]) & 4095, (raw[2] + 256 * raw[3]) & 4095]
    assert tas.generate_runs(timeline, "random", 7, 0, 3, 4) == [{"frames": 3, "masks": expected}]


def test_export_uses_host_one_based_frames_and_explicit_port_releases(rom, tmp_path):
    path = tmp_path / "inputs.txt"
    tas.export_script([{"frames": 2, "masks": [1 + 128, 0]}, {"frames": 3, "masks": [0, 256]}], path)
    assert path.read_text().splitlines()[1:] == ["1 1:B+RIGHT", "1 2:-", "3 1:-", "3 2:A", "6 1:-", "6 2:-"]
    with pytest.raises(FileExistsError):
        tas.export_script([{"frames": 1, "masks": [0]}], path)


def test_cli_import_validate_and_export(rom, tmp_path, capsys):
    movie = movie_path(tmp_path, bk2_members(rom, ports=1))
    out = tmp_path / "out.json"
    assert tas.main(["import-bk2", str(movie), "--rom", str(rom), "--output", str(out)]) == 0
    assert json.loads(capsys.readouterr().out)["frame_count"] == 12
    assert tas.main(["validate", str(out), "--rom", str(rom)]) == 0
    capsys.readouterr()
    assert tas.main(["export", str(out), "--rom", str(rom), "--output", str(tmp_path / "inputs.txt")]) == 0
    capsys.readouterr()
    assert tas.main(["import-bk2", str(movie), "--rom", str(rom), "--output", str(out)]) == 2
    assert json.loads(capsys.readouterr().err)["ok"] is False
