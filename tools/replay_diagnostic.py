#!/usr/bin/env python3
"""Inspect or replay a snesrecomp Gameplay Diagnostics recording.

Works for every title using runner/src/diagnostics/replay_session (the
<MAGIC> <format> / BUILD / ROM / MODS / RECORDS header). --check validates
records and checkpoint digests (Python 3.8+). Playback (Python 3.11+ when
the recording names active mods) needs the recording's exact release and
platform plus your own matching ROM; it runs in a new directory with isolated
settings, mods and SRAM, and exits nonzero at the first divergence.
"""
import argparse
from datetime import datetime
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys

SIDECARS = ("", ".sav", ".config.ini", ".mods.toml", ".mods.txt")
STATE_LIMIT = 16 * 1024 * 1024
LINE_LIMIT = 511


def digest(data):
    value = 2166136261
    for byte in data:
        value = ((value ^ byte) * 16777619) & 0xffffffff
    return value


def hex32(text):
    value = int(text, 16)
    if not 0 <= value <= 0xffffffff:
        raise ValueError("value out of range")
    return value


def parse_header(lines):
    first = lines[0].split() if lines else []
    if len(first) != 2 or not first[0].endswith("REPLAY") or not first[1].isdigit():
        raise ValueError("not a Gameplay Diagnostics replay segment")
    if len(lines) < 5 or not lines[1].startswith("BUILD ") or len(lines[1].split()) < 2:
        raise ValueError("invalid BUILD line")
    for index, key in ((2, "ROM"), (3, "MODS")):
        fields = lines[index].split()
        if len(fields) != 2 or fields[0] != key:
            raise ValueError(f"invalid {key} line")
        hex32(fields[1])
    fields = lines[4].split()
    if len(fields) != 2 or fields[0] != "RECORDS" or not re.fullmatch(r"-|[A-RT-Z]{1,2}", fields[1]):
        raise ValueError("invalid RECORDS line")
    tags = "" if fields[1] == "-" else fields[1]
    body = 5
    extra = {}
    while body < len(lines) and not re.match(r"[SI] ", lines[body]):
        key, _, value = lines[body].partition(" ")
        extra[key] = value
        body += 1
    return first[0][:-len("REPLAY")], tags, extra, body


def inspect(path):
    raw = path.read_bytes()
    if len(raw) > 4 * 1024 * 1024:
        raise ValueError("oversized replay segment")
    text = raw.decode("utf-8")
    lines = text.splitlines()
    prefix, tags, extra, body = parse_header(lines)
    state_path = path.with_name(path.name + ".sav")
    if not state_path.is_file():
        raise ValueError("missing matching .replay.sav checkpoint file")
    state_size = state_path.stat().st_size
    if state_size > STATE_LIMIT:
        raise ValueError("oversized machine checkpoint sidecar")
    sequence = ["I", "H", *tags]          # one execution
    position = 0                           # index into sequence of the next record
    checkpoints = executions = 0
    next_frame = None
    with state_path.open("rb") as states:
        for number, line in enumerate(lines[body:], body + 1):
            fields = line.split()
            try:
                if len(line) > LINE_LIMIT or not fields:
                    raise ValueError("blank or oversized record")
                kind = fields[0]
                if kind == "S" and position == 0:
                    if len(fields) != 4:
                        raise ValueError("invalid checkpoint record")
                    offset, size, expected = int(fields[1]), int(fields[2]), hex32(fields[3])
                    if not (0 <= offset and 0 < size and offset + size <= state_size):
                        raise ValueError("invalid checkpoint extent")
                    states.seek(offset)
                    if digest(states.read(size)) != expected:
                        raise ValueError("damaged machine checkpoint")
                    checkpoints += 1
                    next_frame = None
                    continue
                if kind != sequence[position]:
                    raise ValueError("unexpected replay record")
                frame = int(fields[1])
                if kind == "I":
                    if checkpoints == 0 or len(fields) < 3:
                        raise ValueError("input before any checkpoint")
                    hex32(fields[2])
                    if next_frame is not None and frame != next_frame:
                        raise ValueError("discontinuity without checkpoint")
                    next_frame = (frame + 1) & 0xffffffff
                elif frame != next_frame:
                    raise ValueError("record frame does not follow its input")
                elif kind == "H" and (len(fields) != 6 or any(hex32(h) is None for h in fields[2:])):
                    raise ValueError("invalid completed-frame check")
                position = (position + 1) % len(sequence)
                if position == 0:
                    executions += 1
            except (IndexError, ValueError) as error:
                raise ValueError(f"record {number}: {error}") from error
    if not checkpoints or (not executions and position == 0):
        raise ValueError("replay has no input executions")
    print(f"{path.name}: {prefix} {lines[0].split()[1]}, {lines[1][6:]}, "
          f"{checkpoints} checkpoints, {executions} completed executions")
    if position:
        print("Final input is incomplete: playback executes it to reproduce the hang/crash "
              "and returns failure if it completes.")
    return lines, prefix, tags, extra


def apply_active_set(state, active, catalog):
    """state.toml holds offline preferences; the recorded set is what ran."""
    import tomllib
    for manifest in sorted(catalog.glob("packages/*/*/manifest.toml")):
        package = tomllib.loads(manifest.read_text(encoding="utf-8"))
        for feature in package.get("feature", []):
            state += (f'\n[[feature]]\npackage_id = {json.dumps(package["id"])}\n'
                      f'id = {json.dumps(feature["id"])}\nenabled = false\n')
    for line in active.splitlines():
        if not line or line.startswith("("):
            continue
        match = re.fullmatch(r"([\w.-]+)@([^/ ]+)/([\w.-]+)(.*)", line)
        if not match:
            raise ValueError(f"invalid active mod selection: {line}")
        package, version, feature, options = match.groups()
        state += (f'\n[[package]]\nid = {json.dumps(package)}\nversion = {json.dumps(version)}\n'
                  f'\n[[feature]]\npackage_id = {json.dumps(package)}\n'
                  f'id = {json.dumps(feature)}\nenabled = true\n[feature.values]\n')
        for option in options.split():
            key, sep, value = option.partition("=")
            if not sep or not re.fullmatch(r"[\w.-]+", key):
                raise ValueError(f"invalid recorded option: {option}")
            state += f'{key} = {json.dumps(value)}\n'
    tomllib.loads(state)  # refuse broken TOML before invoking the host
    return state


def main():
    if hasattr(sys.stdout, "reconfigure"):
        sys.stdout.reconfigure(errors="replace")
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("replay", type=Path)
    parser.add_argument("--check", action="store_true", help="validate without launching")
    parser.add_argument("--exe", type=Path, help="the exact recording runtime and platform")
    parser.add_argument("--rom", type=Path, help="your own matching ROM")
    parser.add_argument("--shared-resource", action="append", default=[], metavar="ID=PATH",
                        help="replace a recorded shared source path (e.g. megaman-x.source.x2=x2.sfc)")
    parser.add_argument("--work-dir", type=Path, help="new directory; defaults beside the recording")
    parser.add_argument("--headless", action="store_true", help="full-speed SDL dummy video and audio")
    parser.add_argument("--mute", action="store_true", help="mute a visible reproduction")
    parser.add_argument("--until", type=int, help="stop after N completed executions")
    parser.add_argument("--timeout", type=float, default=600,
                        help="stop a replay reproduction after this many seconds (default: 600)")
    args = parser.parse_args()
    if args.timeout <= 0:
        parser.error("--timeout must be positive")
    source = args.replay.resolve(strict=True)
    lines, prefix, tags, extra = inspect(source)
    if args.check:
        return 0
    if not args.exe or not args.rom:
        parser.error("playback requires --exe and --rom")
    exe, rom = args.exe.resolve(strict=True), args.rom.resolve(strict=True)
    stamp = datetime.now().strftime("%Y%m%d-%H%M%S-%f")
    work = (args.work_dir or source.parent / "reproductions" / f"{prefix.lower()}-{stamp}").resolve()
    work.mkdir(parents=True, exist_ok=False)
    print(f"Reproduction directory: {work}", flush=True)
    for suffix in SIDECARS:
        src = source.with_name(source.name + suffix)
        if src.is_file():
            shutil.copy2(src, work / ("capture.replay" + suffix))
    replay = work / "capture.replay"
    if args.until is not None:
        if args.until <= 0:
            parser.error("--until must be positive")
        last = tags[-1] if tags else "H"
        completed = 0
        for i, line in enumerate(lines):
            if line.startswith(last + " ") and completed < args.until:
                completed += 1
                if completed == args.until:
                    replay.write_text("\n".join(lines[:i + 1]) + "\n", encoding="utf-8")
                    break
        else:
            parser.error("--until exceeds the number of completed executions")
    config = source.with_name(source.name + ".config.ini")
    if not config.is_file():
        raise ValueError("missing .replay.config.ini sidecar")
    config_text = config.read_text(encoding="utf-8-sig")
    # Presentation-only overrides; recorded settings are restored per input.
    config_text += "\n[General]\nRunAhead=0\nAutosave=0\n[Graphics]\nFullscreen=0\n"
    if args.headless:
        config_text += ("\n[General]\nDisableFrameDelay=1\n[Graphics]\nRenderer=software\n"
                        "OutputMethod=SDL\nVSync=0\n")
    (work / "config.ini").write_text(config_text, encoding="utf-8")
    # --config roots an isolated profile at cwd. Rebuild the recording's mod
    # selection there against the exact runtime's own catalog.
    catalog = work / "mods" / "preloaded"
    packages = exe.parent / "mods" / "preloaded" / "packages"
    if packages.is_dir():
        shutil.copytree(packages, catalog / "packages")
    state_path = source.with_name(source.name + ".mods.toml")
    active_path = source.with_name(source.name + ".mods.txt")
    active = active_path.read_text(encoding="utf-8") if active_path.is_file() else ""
    if state_path.is_file() or any(l and not l.startswith("(") for l in active.splitlines()):
        state = state_path.read_text(encoding="utf-8") if state_path.is_file() else "format_version = 1\n"
        for item in args.shared_resource:
            ident, sep, value = item.partition("=")
            if not sep:
                parser.error("--shared-resource expects ID=PATH")
            path = Path(value).resolve(strict=True).as_posix()
            pattern = (r'(\[\[shared_resource\]\]\s*id\s*=\s*' + re.escape(json.dumps(ident)) +
                       r'\s*path\s*=\s*)"[^"\n]*"')
            state, count = re.subn(pattern, lambda m: m[1] + json.dumps(path), state)
            if count != 1:
                raise ValueError(f"no unique recorded shared resource {ident}")
        state = apply_active_set(state, active, catalog)
        catalog.mkdir(parents=True, exist_ok=True)
        (catalog / "state.toml").write_text(state, encoding="utf-8")
    env = {key: value for key, value in os.environ.items()
           if not key.startswith((prefix + "_", "SNESRECOMP_", "SNES_NET"))}
    env.update({f"{prefix}_REPLAY_RECORD": "0", f"{prefix}_REPLAY_DIR": str(work),
                "SNESRECOMP_RUNAHEAD": "0", "SNESRECOMP_DEBUG_PORT": "0"})
    # The execution path belongs to the exact recorded build. Old MODE
    # metadata must not become a retired runtime execution override.
    if args.headless or args.mute:
        # SDL_AUDIO_DRIVER: set to dummy (with SDL_AUDIODRIVER, the SDL2 spelling; SDL_AUDIO_DRIVER is SDL3's) to mute the child.
        env["SDL_AUDIODRIVER"] = env["SDL_AUDIO_DRIVER"] = "dummy"
    if args.headless:
        # SDL_VIDEO_DRIVER: set to dummy (with SDL_VIDEODRIVER, the SDL2 spelling; SDL_VIDEO_DRIVER is SDL3's) so the child opens no window.
        env["SDL_VIDEODRIVER"] = env["SDL_VIDEO_DRIVER"] = "dummy"
    # Portable packages may keep SDL beside the executable.
    env["LD_LIBRARY_PATH"] = str(exe.parent) + os.pathsep + env.get("LD_LIBRARY_PATH", "")
    command = [str(exe), "--rom", str(rom), "--config", str(work / "config.ini"),
               "--no-launcher", "--replay-diagnostic", str(replay)]
    with (work / "replay.log").open("wb") as log:
        try:
            code = subprocess.run(command, cwd=work, env=env, stdout=log,
                                  stderr=subprocess.STDOUT, timeout=args.timeout).returncode
        except subprocess.TimeoutExpired:
            code = 124
            print("Replay timed out; the original hang may have reproduced. See replay.log.", flush=True)
    (work / "reproduction.json").write_text(
        json.dumps(dict(source=str(source), command=command, returncode=code), indent=2))
    print((work / "replay.log").read_text(encoding="utf-8", errors="replace"))
    return code


if __name__ == "__main__":
    try:
        sys.exit(main())
    except (OSError, ValueError) as error:
        sys.exit(str(error))
