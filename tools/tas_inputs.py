#!/usr/bin/env python3
"""ROM-bound SNES button recordings; importing inputs does not establish TAS sync.

The checkpoint/input exploration approach is inspired by r043v's deepeel and
m0boy and this owner's PC Engine workflow. No foreign emulator code or state is
used. Format facts: https://tasvideos.org/Bizhawk/BK2Format and lsnes at
7d9b3e93ecd478c68726e276a08f38880ca00c84 (manual.txt and ports.json).
"""
from __future__ import annotations

import argparse
import base64
from bisect import bisect_right
from copy import deepcopy
import hashlib
import io
import json
from pathlib import Path
import re
import stat
import sys
import zipfile

FORMAT = "snes-input-recording-1"
MAX_FRAMES = 10_000_000
MAX_RUNS = 1_000_000
MAX_MOVIE_BYTES = 16 * 1024 * 1024
MAX_EXPANDED_BYTES = 32 * 1024 * 1024
MAX_RECORDING_BYTES = 64 * 1024 * 1024
MAX_ROM_BYTES = 64 * 1024 * 1024
COHORTS = ("random", "recorded_segments", "random_no_menu", "random_no_start")
# Input timing patterns. "block": one press per hold_frames block (the original
# schedule). "deepeel": r043v/deepeel's campaign pattern (src/explore/campaign.h
# at 0d81175: CAMP_RANDOM_HOLD 32) -- presses last hold_frames (8 there), one
# block in 32 holds its press for 0.5-4 s, and recorded segments run 5 s.
PATTERNS = ("block", "deepeel")
LONG_EVERY = 32
LONG_MIN, LONG_MAX = 30, 240
SEGMENT_FRAMES = 300
GENERATOR = "snes-sha256-counter-input-v1"
BUTTONS = ("B", "Y", "Select", "Start", "Up", "Down", "Left", "Right", "A", "X", "L", "R")
BUTTON_BITS = {name: 1 << index for index, name in enumerate(BUTTONS)}
_BK2_MEMBERS = {"Header.txt", "Input Log.txt", "SyncSettings.json", "Comments.txt",
                "Subtitles.txt", "BizState 1.0", "BizVersion.txt"}
_LSMV_MEMBERS = {"gametype", "port1", "port2", "gamename", "authors", "systemid",
                 "controlsversion", "coreversion", "projectid", "rom.sha256", "input",
                 "subtitles", "rerecords", "rrdata", "starttime.second", "starttime.subsecond"}
_SCOPE = ("Input-only conversion; original core/settings retained as metadata, not applied. "
          "No foreign state import or TAS synchronization, game completion or native qualification.")


def _require(condition, message):
    if not condition:
        raise ValueError(message)


def _integer(value, maximum, label, minimum=0):
    _require(type(value) is int and minimum <= value <= maximum, f"Invalid {label}")
    return value


def _fields(value, names, label):
    _require(type(value) is dict and set(value) == set(names), f"Invalid {label} fields")


def _digest(value, length=64):
    _require(type(value) is str and re.fullmatch(f"[0-9a-f]{{{length}}}", value),
             "Expected lowercase hexadecimal digest")


def _read(path, limit):
    with Path(path).open("rb") as stream:
        data = stream.read(limit + 1)
    _require(len(data) <= limit, "Input file exceeds byte limit")
    return data


def _source(path):
    raw = _read(path, MAX_ROM_BYTES)
    _require(bool(raw), "ROM is empty")
    return {"sha256": hashlib.sha256(raw).hexdigest(), "sha1": hashlib.sha1(raw).hexdigest(),
            "md5": hashlib.md5(raw).hexdigest(), "size_bytes": len(raw), "normalization": "none"}


def _json(raw):
    def pairs(items):
        value = {}
        for key, item in items:
            _require(key not in value, "Duplicate JSON field")
            value[key] = item
        return value
    try:
        return json.loads(raw, object_pairs_hook=pairs,
                          parse_constant=lambda _: (_ for _ in ()).throw(ValueError("Nonfinite JSON")))
    except (UnicodeError, json.JSONDecodeError, RecursionError) as exc:
        raise ValueError("Invalid recording JSON") from exc


def canonical_bytes(value):
    try:
        raw = (json.dumps(value, sort_keys=True, separators=(",", ":"),
                          ensure_ascii=True, allow_nan=False) + "\n").encode("ascii")
    except (TypeError, ValueError, RecursionError) as exc:
        raise ValueError("Invalid recording JSON") from exc
    _require(len(raw) <= MAX_RECORDING_BYTES, "Recording exceeds byte limit")
    return raw


def _append(runs, frames, masks):
    if not frames:
        return
    masks = list(masks)
    if runs and runs[-1]["masks"] == masks:
        runs[-1]["frames"] += frames
    else:
        _require(len(runs) < MAX_RUNS, "Input run count exceeds limit")
        runs.append({"frames": frames, "masks": masks})


def _runs(runs, canonical=False):
    _require(type(runs) in (list, tuple) and 1 <= len(runs) <= MAX_RUNS,
             "Expected nonempty bounded input runs")
    ports = None
    total = 0
    result = []
    for run in runs:
        _fields(run, ("frames", "masks"), "input run")
        count = _integer(run["frames"], MAX_FRAMES, "run frames", 1)
        masks = run["masks"]
        _require(type(masks) is list and 1 <= len(masks) <= 2, "Expected one or two digital SNES pads")
        ports = len(masks) if ports is None else ports
        _require(len(masks) == ports, "Port count changes within recording")
        for mask in masks:
            _integer(mask, 4095, "SNES input mask")
        if canonical and result:
            _require(result[-1]["masks"] != masks, "Adjacent identical runs must be merged")
        total += count
        _require(total <= MAX_FRAMES, "Frame count exceeds limit")
        _append(result, count, masks)
    return ports, total, result


def _text(raw, label):
    try:
        value = raw.decode("utf-8-sig")
    except UnicodeError as exc:
        raise ValueError(f"{label} requires UTF-8 text") from exc
    _require("\0" not in value, f"NUL in {label}")
    return value


def _unzip(raw, allowed):
    _require(0 < len(raw) <= MAX_MOVIE_BYTES, "Movie ZIP exceeds byte limit")
    try:
        with zipfile.ZipFile(io.BytesIO(raw)) as archive:
            infos = archive.infolist()
            _require(0 < len(infos) <= 32, "Movie ZIP member count exceeds limit")
            members = {}
            total = 0
            for info in infos:
                _require(info.filename in allowed and info.filename not in members,
                         "Unsupported, duplicate or state-bearing movie ZIP member")
                mode = info.external_attr >> 16
                _require(not info.is_dir() and not info.flag_bits & 1 and
                         info.compress_type in (zipfile.ZIP_STORED, zipfile.ZIP_DEFLATED) and
                         not stat.S_ISLNK(mode) and (not stat.S_IFMT(mode) or stat.S_ISREG(mode)),
                         "Unsupported movie ZIP member encoding")
                total += info.file_size
                _require(info.file_size <= MAX_EXPANDED_BYTES and total <= MAX_EXPANDED_BYTES,
                         "Expanded movie ZIP exceeds byte limit")
                members[info.filename] = archive.read(info)
            return members
    except (zipfile.BadZipFile, RuntimeError, OSError, NotImplementedError, EOFError) as exc:
        raise ValueError("Invalid movie ZIP") from exc


def _origin(kind, raw, members, metadata):
    return {"kind": kind, "original": {"sha256": hashlib.sha256(raw).hexdigest(),
            "size_bytes": len(raw), "base64": base64.b64encode(raw).decode("ascii")},
            "members": [{"name": name, "sha256": hashlib.sha256(data).hexdigest(),
                         "size_bytes": len(data)} for name, data in sorted(members.items())],
            "metadata": metadata, "scope": _SCOPE}


def _parse_bk2(raw, source):
    members = _unzip(raw, _BK2_MEMBERS)
    _require({"Header.txt", "Input Log.txt"} <= members.keys(), "BK2 header/input log missing")
    header = {}
    for line in _text(members["Header.txt"], "BK2 header").splitlines():
        if not line:
            continue
        key, separator, value = line.partition(" ")
        _require(separator and re.fullmatch("[A-Za-z0-9_]+", key) and key not in header and
                 len(line) <= 65536, "Invalid/duplicate BK2 header field")
        header[key] = value
    _require(header.get("Platform") == "SNES" and header.get("MovieVersion") in
             ("BizHawk v2.0", "BizHawk v2.0.0", "BizHawk v2.0 Tasproj v1.0", "BizHawk v2.0 Tasproj v1.1"),
             "BK2 adapter requires a SNES BizHawk v2 movie")
    _require(not any("pal" in value.lower() for key, value in header.items()
                     if key.lower() in ("region", "regionoverride", "videomode")),
             "PAL movie headers unsupported")
    for key in ("StartsFromSavestate", "StartsFromSaveRam"):
        _require(header.get(key, "False") in ("False", "false", "0"), "Foreign state/save-RAM movie start refused")
    _require(not header.get("SavestateBinaryBase64Blob") and not header.get("FirmwareSHA1"),
             "Foreign state/firmware movie binding unsupported")
    digest = header.get("SHA1", "").lower()
    algorithm = {32: "md5", 40: "sha1"}.get(len(digest))
    _require(algorithm is not None, "BK2 SHA1 field requires exact MD5 or SHA1; CRC-only binding refused")
    _digest(digest, len(digest))
    _require(digest == source[algorithm], "BK2 ROM digest differs from exact raw ROM")
    if "SHA256" in header:
        _require(header["SHA256"].lower() == source["sha256"], "BK2 ROM SHA256 differs from ROM")
    lines = _text(members["Input Log.txt"], "BK2 input log").splitlines()
    _require(len(lines) >= 4 and lines[0] == "[Input]" and lines[-1] == "[/Input]" and
             lines[1].startswith("LogKey:#"), "Unsupported BK2 input-log structure")
    log_key = lines[1][7:]
    layout = []
    pads = []
    for index, group in enumerate(log_key[1:].split("#")):
        cells = group.split("|")
        _require(cells[-1] == "" and all(cells[:-1]), "Malformed BK2 LogKey group")
        names = cells[:-1]
        if names and set(names) <= {"Power", "Reset"}:
            _require(index == 0 and len(names) == len(set(names)), "Unexpected BK2 global controls")
            layout.append((None, names, []))
            continue
        parsed = [re.fullmatch(r"P([12]) (.+)", name) for name in names]
        _require(names and all(parsed), "Unsupported BK2 controller layout")
        ports = {int(match[1]) - 1 for match in parsed}
        buttons = [match[2] for match in parsed]
        _require(len(ports) == 1 and len(buttons) == 12 and set(buttons) == set(BUTTONS),
                 "BK2 supports standard 12-button SNES pads only")
        pad = ports.pop()
        pads.append(pad)
        layout.append((pad, names, [BUTTON_BITS[button] for button in buttons]))
    _require(pads == list(range(len(pads))) and 1 <= len(pads) <= 2,
             "BK2 pads must be contiguous and ordered from P1")
    runs = []
    count = 0
    for line in lines[2:-1]:
        cells = line.split("|")
        _require(len(cells) == len(layout) + 2 and cells[0] == cells[-1] == "",
                 "BK2 row extent differs from LogKey")
        masks = [0] * len(pads)
        for cell, (pad, names, bits) in zip(cells[1:-1], layout):
            _require(len(cell) == len(names) and all(33 <= ord(c) <= 126 and c != "|" for c in cell),
                     "Unsupported BK2 input cell")
            if pad is None:
                _require(set(cell) <= {"."}, "BK2 reset/power action unsupported")
            else:
                masks[pad] = sum(bit for c, bit in zip(cell, bits) if c != ".")
        count += 1
        _require(count <= MAX_FRAMES, "Movie frame count exceeds limit")
        _append(runs, 1, masks)
    _require(count > 0, "Movie has no input frames")
    sync = _json(_text(members["SyncSettings.json"], "BK2 settings")) if "SyncSettings.json" in members else None
    # Settings are preserved, never installed. Reject explicit system/controller
    # mismatches when the source has declared them rather than pretending sync.
    def check_settings(value):
        if isinstance(value, dict):
            for key, item in value.items():
                if key.lower() in ("pal", "forcepal"):
                    _require(item in (False, 0, "false", "False", "NTSC", "Auto"), "PAL settings unsupported")
                if key.lower() == "regionoverride":
                    _require(item in (0, 1, "Auto", "NTSC"), "PAL/unknown region override unsupported")
                if key.lower() in ("region", "videomode") and isinstance(item, str):
                    _require("pal" not in item.lower(), "PAL settings unsupported")
                if key.lower() in ("port1", "port2", "leftport", "rightport"):
                    _require((type(item) is int and item in (0, 1)) or
                             (isinstance(item, str) and item.lower() in
                              ("gamepad", "standard", "none", "unplugged")),
                             "Unsupported BK2 controller setting")
                    expected_pad = 0 if key.lower() in ("port1", "leftport") else 1
                    declared_present = item == 1 if type(item) is int else item.lower() in ("gamepad", "standard")
                    _require(declared_present == (expected_pad < len(pads)),
                             "BK2 controller setting differs from LogKey pads")
                check_settings(item)
        elif isinstance(value, list):
            for item in value:
                check_settings(item)
    check_settings(sync)
    metadata = {"profile": "bizhawk-snes-digital-input-only-v1", "header": header,
                "reference_pin": "70449050af581f42e4b8d289dc431f3ac19cc6bc",
                "log_key": log_key, "sync_settings": sync,
                "rom_binding": {"header_field": "SHA1", "algorithm": algorithm, "digest": digest,
                                "normalization": "none"}}
    return runs, _origin("bk2", raw, members, metadata)


def _parse_lsmv(raw, source):
    members = _unzip(raw, _LSMV_MEMBERS)
    required = {"gametype", "systemid", "controlsversion", "coreversion", "rom.sha256", "input"}
    _require(required <= members.keys(), "LSMV mandatory movie metadata missing")
    metadata = {name: _text(data, "LSMV " + name).strip() for name, data in members.items()
                if name not in ("input", "rrdata")}
    _require(metadata["systemid"] == "lsnes-rr1" and metadata["controlsversion"] == "0",
             "Unsupported LSMV system/control version")
    _require(metadata["gametype"] == "snes_ntsc", "LSMV supports ordinary SNES NTSC only")
    _require(metadata["rom.sha256"].lower() == source["sha256"], "LSMV ROM digest differs from exact raw ROM")
    ports = [metadata.get("port1", "gamepad"), metadata.get("port2", "none")]
    _require(ports[0] in ("gamepad", "gamepad16") and ports[1] in ("none", "gamepad", "gamepad16"),
             "LSMV supports standard SNES gamepads only")
    active = ports[:1] if ports[1] == "none" else ports
    runs = []
    count = 0
    for line in _text(members["input"], "LSMV input").splitlines():
        if not line:
            continue
        cells = line.split("|")
        if cells[-1] == "":
            cells.pop()
        _require(len(cells) == 1 + len(active), "LSMV input row extent differs from declared ports")
        # Legacy system serializations: framesync/reset plus two reset timing
        # axes, optionally a hard-reset boolean; compact variants use null axes.
        _require(re.fullmatch(r"F\. 0 0\.?|F\.\.", cells[0]) is not None,
                 "LSMV subframe/reset/timing action unsupported")
        masks = []
        for cell, port in zip(cells[1:], active):
            width = 16 if port == "gamepad16" else 12
            _require(len(cell) == width and all(33 <= ord(c) <= 126 for c in cell),
                     "Unsupported LSMV pad extent")
            _require(width == 12 or cell[12:] == "....", "LSMV extended buttons unsupported")
            masks.append(sum(1 << bit for bit, c in enumerate(cell[:12]) if c != "."))
        count += 1
        _require(count <= MAX_FRAMES, "Movie frame count exceeds limit")
        _append(runs, 1, masks)
    _require(count > 0, "Movie has no input frames")
    return runs, _origin("lsmv", raw, members,
                         {"profile": "lsnes-snes-ntsc-frame-digital-input-only-v1", "headers": metadata,
                          "reference_pin": "7d9b3e93ecd478c68726e276a08f38880ca00c84"})


def make_recording(rom_path, runs):
    ports, count, rows = _runs(runs)
    return validate_recording({"format": FORMAT, "schema": 1, "source": _source(rom_path),
                              "ports": ports, "frame_count": count, "runs": rows,
                              "origin": {"kind": "scripted", "metadata": {}}})


def _import(path, rom_path, parser):
    source = _source(rom_path)
    raw = _read(path, MAX_MOVIE_BYTES)
    runs, origin = parser(raw, source)
    ports, count, rows = _runs(runs, canonical=True)
    value = {"format": FORMAT, "schema": 1, "source": source, "ports": ports,
             "frame_count": count, "runs": rows, "origin": origin}
    _require(_source(rom_path) == source and _read(path, MAX_MOVIE_BYTES) == raw,
             "ROM/movie changed during import")
    return validate_recording(value)


def import_bk2(movie_path, rom_path):
    return _import(movie_path, rom_path, _parse_bk2)


def import_lsmv(movie_path, rom_path):
    return _import(movie_path, rom_path, _parse_lsmv)


def validate_recording(value, rom_path=None):
    _fields(value, ("format", "schema", "source", "ports", "frame_count", "runs", "origin"), "recording")
    _require(value["format"] == FORMAT and type(value["schema"]) is int and value["schema"] == 1,
             "Unsupported recording format")
    canonical_bytes(value)
    source = value["source"]
    _fields(source, ("sha256", "sha1", "md5", "size_bytes", "normalization"), "ROM binding")
    for name, length in (("sha256", 64), ("sha1", 40), ("md5", 32)):
        _digest(source[name], length)
    _integer(source["size_bytes"], MAX_ROM_BYTES, "ROM size", 1)
    _require(source["normalization"] == "none", "ROM normalization unsupported")
    ports, count, rows = _runs(value["runs"], canonical=True)
    _integer(value["ports"], 2, "recording ports", 1)
    _integer(value["frame_count"], MAX_FRAMES, "recording frames", 1)
    _require(ports == value["ports"] and count == value["frame_count"], "Recording extent differs from runs")
    origin = value["origin"]
    _require(type(origin) is dict, "Invalid recording origin")
    if origin.get("kind") == "scripted":
        _fields(origin, ("kind", "metadata"), "scripted origin")
        _require(type(origin["metadata"]) is dict and len(canonical_bytes(origin)) <= 1024 * 1024,
                 "Scripted metadata exceeds limit")
    elif origin.get("kind") in ("bk2", "lsmv"):
        _fields(origin, ("kind", "original", "members", "metadata", "scope"), "movie origin")
        original = origin["original"]
        _fields(original, ("sha256", "size_bytes", "base64"), "original movie")
        _digest(original["sha256"])
        _integer(original["size_bytes"], MAX_MOVIE_BYTES, "original movie size", 1)
        _require(type(original["base64"]) is str and len(original["base64"]) <= (MAX_MOVIE_BYTES + 2) // 3 * 4,
                 "Original movie base64 exceeds limit")
        try:
            raw = base64.b64decode(original["base64"], validate=True)
        except ValueError as exc:
            raise ValueError("Invalid original movie base64") from exc
        _require(len(raw) == original["size_bytes"] and hashlib.sha256(raw).hexdigest() == original["sha256"],
                 "Original movie digest/size mismatch")
        expected, expected_origin = (_parse_bk2 if origin["kind"] == "bk2" else _parse_lsmv)(raw, source)
        _require(expected == rows and origin == expected_origin, "Recording differs from retained original movie")
    else:
        raise ValueError("Unsupported recording origin")
    if rom_path is not None:
        _require(_source(rom_path) == source, "Recording ROM binding mismatch")
    return value


def load_recording(path, rom_path=None):
    raw = _read(path, MAX_RECORDING_BYTES)
    value = validate_recording(_json(raw), rom_path)
    _require(raw == canonical_bytes(value), "Recording must use canonical JSON and LF")
    return value


def write_recording(value, path):
    raw = canonical_bytes(validate_recording(value))
    with Path(path).open("xb") as stream:
        stream.write(raw)
    return value


class Timeline:
    """Detached immutable run data, indexed by zero-based recording frame."""

    def __init__(self, recording):
        value = validate_recording(recording)
        self.ports = value["ports"]
        self.frame_count = value["frame_count"]
        self.runs = tuple((run["frames"], tuple(run["masks"])) for run in value["runs"])
        total = 0
        ends = []
        for count, _ in self.runs:
            total += count
            ends.append(total)
        self.ends = tuple(ends)

    def slice_runs(self, start, count):
        _integer(start, self.frame_count - 1, "slice start")
        _integer(count, self.frame_count - start, "slice count", 1)
        index = bisect_right(self.ends, start)
        runs = []
        while count:
            take = min(count, self.ends[index] - start)
            _append(runs, take, self.runs[index][1])
            start += take
            count -= take
            index += 1
        return runs


def _block_raw(seed, cohort, block):
    return hashlib.sha256(GENERATOR.encode("ascii") + b"\0" + seed.to_bytes(8, "little") +
                          cohort.encode("ascii") + b"\0" + block.to_bytes(8, "little")).digest()


def _pad_masks(raw, ports, cohort):
    masks = [int.from_bytes(raw[pad * 2:pad * 2 + 2], "little") & 4095 for pad in range(ports)]
    if cohort == "random_no_menu":
        masks = [mask & ~12 for mask in masks]       # neither Select nor Start
    elif cohort == "random_no_start":
        masks = [mask & ~8 for mask in masks]        # never Start
    return masks


def _deepeel_masks(timeline, cohort, seed, frame, hold_frames):
    """Pad masks at one frame: the block's own press, unless a long hold that
    began in one of the preceding blocks still covers this frame. Derived from
    the frame alone, so chunking cannot change it."""
    block = frame // hold_frames
    lookback = (LONG_MAX + hold_frames - 1) // hold_frames
    for start in range(block, max(-1, block - lookback - 1), -1):
        raw = _block_raw(seed, cohort, start)
        if raw[8] % LONG_EVERY == 0:
            length = LONG_MIN + int.from_bytes(raw[9:11], "little") % (LONG_MAX - LONG_MIN + 1)
            if start * hold_frames <= frame < start * hold_frames + length:
                return _pad_masks(raw, timeline.ports, cohort)
    return _pad_masks(_block_raw(seed, cohort, block), timeline.ports, cohort)


def generate_runs(timeline, cohort, seed, start_frame, frames, hold_frames=30, pattern="block"):
    """Generate ordinary inputs identically regardless of chunk boundaries."""
    if not isinstance(timeline, Timeline):
        timeline = Timeline(timeline)
    _require(cohort in COHORTS, "Unsupported input cohort")
    _require(pattern in PATTERNS, "Unsupported input pattern")
    _integer(seed, (1 << 64) - 1, "random seed")
    _integer(start_frame, MAX_FRAMES - 1, "generated start")
    _integer(frames, MAX_FRAMES - start_frame, "generated frames", 1)
    _integer(hold_frames, MAX_FRAMES, "hold frames", 1)
    result = []
    if pattern == "deepeel":
        if cohort == "recorded_segments":
            hold_frames = SEGMENT_FRAMES
        else:
            for frame in range(start_frame, start_frame + frames):
                _append(result, 1, _deepeel_masks(timeline, cohort, seed, frame, hold_frames))
            return result
    while frames:
        block, within = divmod(start_frame, hold_frames)
        raw = _block_raw(seed, cohort, block)
        take = min(frames, hold_frames - within)
        if cohort == "recorded_segments":
            source = (int.from_bytes(raw[:8], "little") + within) % timeline.frame_count
            left = take
            while left:
                length = min(left, timeline.frame_count - source)
                for run in timeline.slice_runs(source, length):
                    _append(result, run["frames"], run["masks"])
                left -= length
                source = 0
        else:
            _append(result, take, _pad_masks(raw, timeline.ports, cohort))
        start_frame += take
        frames -= take
    return result


def script_lines(runs):
    """Canonical streaming script encoding, also used to verify replay receipts."""
    ports, count, rows = _runs(runs)
    frame = 1
    previous = [None] * ports
    yield "# SNES TAS inputs: 1-based local simulated frames\n"
    for run in rows:
        for pad, mask in enumerate(run["masks"]):
            if previous[pad] != mask:
                buttons = "+".join(name.upper() for name in BUTTONS if mask & BUTTON_BITS[name]) or "-"
                yield f"{frame} {pad + 1}:{buttons}\n"
                previous[pad] = mask
        frame += run["frames"]
    for pad in range(ports):
        yield f"{count + 1} {pad + 1}:-\n"


def export_script(runs, path):
    """Write a new shared-host input script; recording frame 0 is host frame 1."""
    _, count, _ = _runs(runs)
    with Path(path).open("x", encoding="ascii", newline="\n") as stream:
        stream.writelines(script_lines(runs))
    return count


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="command", required=True)
    for name in ("import-bk2", "import-lsmv"):
        command = commands.add_parser(name)
        command.add_argument("movie", type=Path)
        command.add_argument("--rom", required=True, type=Path)
        command.add_argument("--output", required=True, type=Path)
    validate = commands.add_parser("validate")
    validate.add_argument("recording", type=Path)
    validate.add_argument("--rom", type=Path)
    exported = commands.add_parser("export")
    exported.add_argument("recording", type=Path)
    exported.add_argument("--rom", required=True, type=Path)
    exported.add_argument("--output", required=True, type=Path)
    args = parser.parse_args(argv)
    try:
        if args.command.startswith("import-"):
            imported = import_bk2 if args.command == "import-bk2" else import_lsmv
            value = imported(args.movie, args.rom)
            write_recording(value, args.output)
        else:
            value = load_recording(args.recording, args.rom)
            if args.command == "export":
                export_script(value["runs"], args.output)
        print(json.dumps({"ok": True, "format": FORMAT, "ports": value["ports"],
                          "frame_count": value["frame_count"], "source_sha256": value["source"]["sha256"],
                          "recording_sha256": hashlib.sha256(canonical_bytes(value)).hexdigest(),
                          "origin": value["origin"]["kind"], "scope": _SCOPE}, sort_keys=True))
        return 0
    except (ValueError, OSError) as exc:
        print(json.dumps({"ok": False, "error": str(exc)}), file=sys.stderr)
        return 2


if __name__ == "__main__":
    raise SystemExit(main())
