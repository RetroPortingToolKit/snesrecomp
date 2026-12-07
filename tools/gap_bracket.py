#!/usr/bin/env python3
"""Gap bracket: how much of a game is native, and which code is still not.

Reads the analyzer's coverage file (regen --native-coverage PATH) and,
optionally, Coverage Capture files and runtime logs, then reports:

  floor      ROM instruction locations the build compiled to native code
  known gap  instruction locations proven to be code but not native:
               - decoded by the analyzer, but only in LLE-only variants
               - executed by the interpreter at runtime, never decoded
  misses     the interpreter's runtime work, split by cause

Native share of known code = floor / (floor + known gap). The known gap only
grows with evidence (more captures), so this share is an upper bound that
tightens as more of the game is played. See docs/GAP_BRACKET.md.
"""
from __future__ import annotations

import argparse
from collections import Counter, defaultdict
import hashlib
import json
from pathlib import Path
import sys

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "recompiler"))
import snes65816  # noqa: E402
from v2.idle_loops import scan_idle_loops  # noqa: E402

COVERAGE_SCHEMA = "snesrecomp native coverage v1"
# Instruction locations with no ROM home (RAM routines, relocated code the
# analyzer could not fold) are keyed by their 24-bit PC above every ROM offset.
RAM_KEY = 1 << 25


def load_rom(path: Path) -> bytes:
    rom = snes65816.load_rom(str(path))  # strips a copier header, sets mapping
    return rom


class Folder:
    """Fold a 24-bit PC to one key per physical instruction location."""

    def __init__(self, rom: bytes):
        self.size = len(rom)
        self.known: dict[int, int] = {}

    def learn(self, pc24: int, offset: int) -> int:
        key = offset if 0 <= offset < self.size else RAM_KEY | pc24
        self.known.setdefault(pc24, key)
        return key

    def key(self, pc24: int) -> int:
        key = self.known.get(pc24)
        if key is not None:
            return key
        bank, addr = pc24 >> 16, pc24 & 0xFFFF
        try:
            if snes65816.is_rom_address(bank, addr):
                offset = snes65816.rom_offset(bank, addr)
                if 0 <= offset < self.size:
                    return offset
        except (AssertionError, ValueError):
            pass
        return RAM_KEY | pc24


def describe(key: int, rep: dict[int, int]) -> str:
    pc24 = rep.get(key, key & 0xFFFFFF if key & RAM_KEY else None)
    if key & RAM_KEY:
        return f"{pc24:06X} (no ROM home)"
    return f"{pc24:06X}" if pc24 is not None else f"rom+{key:06X}"


def load_coverage(path: Path, folder: Folder):
    value = json.loads(path.read_text(encoding="utf-8"))
    if value.get("schema") != COVERAGE_SCHEMA:
        raise ValueError(f"{path}: not a {COVERAGE_SCHEMA!r} file")
    floor: set[int] = set()
    floor_widths: set[tuple[int, int]] = set()   # (key, m << 1 | x)
    floor_inside: dict[int, int] = {}  # operand byte -> its compiled instruction
    lle: dict[int, str] = {}       # key -> first variant that holds it
    blocker_of: dict[int, str] = {}
    rep: dict[int, int] = {}
    dispositions = {}
    for name, node in value["nodes"].items():
        dispositions[name] = node["disposition"]
        native = node["disposition"] == "aot_eligible"
        blocker = (node.get("blockers") or ["unspecified"])[0]
        for pc24, _length, offset, mx in node["insns"]:
            key = folder.learn(pc24, offset)
            rep[key] = min(rep.get(key, pc24), pc24)
            if native:
                floor.add(key)
                floor_widths.add((key, mx))
                if not key & RAM_KEY:
                    for i in range(1, _length):
                        floor_inside.setdefault(key + i, key)
            else:
                lle.setdefault(key, name)
                blocker_of.setdefault(key, blocker)
    for key in floor:
        lle.pop(key, None)
        blocker_of.pop(key, None)
    for key in floor:
        floor_inside.pop(key, None)
    return value, floor, floor_widths, floor_inside, lle, blocker_of, rep, dispositions


def check_manifest(path: Path, dispositions: dict) -> list[str]:
    manifest = json.loads(path.read_text(encoding="utf-8"))
    expected = {name: node["disposition"] for name, node in manifest["nodes"].items()}
    problems = []
    missing = sorted(set(expected) - set(dispositions))
    extra = sorted(set(dispositions) - set(expected))
    changed = sorted(k for k in set(expected) & set(dispositions)
                     if expected[k] != dispositions[k]
                     and not (expected[k] == "hle_overlay"))
    for label, keys in (("in manifest, not in coverage", missing),
                        ("in coverage, not in manifest", extra),
                        ("disposition differs", changed)):
        if keys:
            problems.append(f"{len(keys)} variant(s) {label}, e.g. {keys[:3]}")
    return problems


def load_captures(paths, rom_sha256: str):
    records = []
    for path in paths:
        value = json.loads(Path(path).read_text(encoding="utf-8"))
        identity = value.get("identity", {})
        sha = (identity.get("rom_sha256") or "").lower()
        if sha and sha != rom_sha256:
            raise ValueError(f"{path}: captured from a different ROM ({sha[:12]}...)")
        if value.get("dropped_cost_samples"):
            print(f"warning: {path} dropped {value['dropped_cost_samples']} cost "
                  "samples (table full); misses are undercounted", file=sys.stderr)
        records.extend(value.get("costs", ()))
    return records


def load_execution(paths):
    """Sum each log's last `snesrecomp_execution` exit line (one per session)."""
    total = Counter()
    sessions = 0
    for path in paths:
        found = None
        for line in Path(path).read_text(encoding="utf-8", errors="replace").splitlines():
            at = line.find('{"snesrecomp_execution"')
            if at < 0:
                continue
            try:
                found = json.loads(line[at:])["snesrecomp_execution"]
            except (ValueError, KeyError):
                continue
        if found is None:
            print(f"warning: {path} has no snesrecomp_execution exit line", file=sys.stderr)
            continue
        sessions += 1
        total.update({k: v for k, v in found.items() if type(v) is int})
    return dict(total, sessions=sessions) if sessions else None


def islands(keys, rep, gap=4):
    """Group nearby ROM locations so a report names code regions, not bytes."""
    out = []
    for key in sorted(keys):
        if out and not key & RAM_KEY and key - out[-1][-1] <= gap:
            out[-1].append(key)
        else:
            out.append([key])
    return out


def pct(a, b):
    return 100.0 * a / b if b else 0.0


def main(argv=None) -> int:
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--coverage", required=True, type=Path,
                    help="file written by regen --native-coverage")
    ap.add_argument("--rom", required=True, type=Path)
    ap.add_argument("--manifest", type=Path,
                    help="program_manifest.json of the build; refuse coverage from a different analysis")
    ap.add_argument("--capture", type=Path, action="append", default=[],
                    help="Coverage Capture JSON (SNESRECOMP_TIER2_CAPTURE=1); repeatable")
    ap.add_argument("--execution-log", type=Path, action="append", default=[],
                    help="stderr log holding the runtime's snesrecomp_execution exit line")
    ap.add_argument("--top", type=int, default=15, help="hottest gaps to list")
    ap.add_argument("--json", type=Path, help="write the full bracket, with address lists")
    args = ap.parse_args(argv)

    rom = load_rom(args.rom)
    rom_sha256 = hashlib.sha256(rom).hexdigest()
    folder = Folder(rom)
    (_, floor, floor_widths, floor_inside, lle, blocker_of, rep,
     dispositions) = load_coverage(args.coverage, folder)
    if args.manifest:
        problems = check_manifest(args.manifest, dispositions)
        if problems:
            for p in problems:
                print(f"error: coverage does not match {args.manifest}: {p}", file=sys.stderr)
            print("regenerate with --native-coverage for this build", file=sys.stderr)
            return 2

    records = [r for r in load_captures(args.capture, rom_sha256)
               if r.get("record_kind") == "instruction"]
    sa1 = [r for r in records if r.get("processor") == "sa1"]
    records = [r for r in records if r.get("processor", "snes_cpu") == "snes_cpu"]

    # Wait loops (docs/IDLE_POLL.md): time spent there is waiting, not work,
    # whichever tier runs it. Keyed by ROM offset and the width they decode at.
    idle: dict[int, set[int]] = defaultdict(set)
    if records:
        for head, mx, length, _hash, _steps in scan_idle_loops(rom):
            for off in range(head, head + length):
                idle[off].add(mx)

    cause_insns = Counter()
    cause_cycles = Counter()
    uncovered: set[int] = set()
    conflicts: dict[int, int] = {}   # runtime start inside a compiled instruction
    miss_keys: set[int] = set()
    key_cycles = Counter()
    key_cause_cycles: dict[int, Counter] = defaultdict(Counter)
    key_insns = Counter()
    for r in records:
        pc24 = int(r["target_pc24"], 16)
        key = folder.key(pc24)
        rep.setdefault(key, pc24)
        rep[key] = min(rep[key], pc24)
        miss_keys.add(key)
        mx = r.get("entry_mx", "M1X1")
        width = (int(mx[1]) << 1 | int(mx[3])) if len(mx) == 4 else -1
        if width in idle.get(key, ()):
            cause = "idle_wait"
        elif key in floor:
            # Native code exists here. Either it was compiled at this width
            # and the interpreter never re-entered it, or only at another.
            same = (key, width) in floor_widths and not int(r.get("emulation", 0))
            cause = "tier_down_same_width" if same else "tier_down_other_width"
        elif key in lle:
            cause = "lle_variant"
        else:
            cause = "uncovered"
        if key not in floor and key not in lle:
            uncovered.add(key)   # code by evidence, waiting or not
        if key in floor_inside:
            conflicts[key] = floor_inside[key]
        n, c = int(r["interpreted_instructions"]), int(r["guest_cycles"])
        cause_insns[cause] += n
        cause_cycles[cause] += c
        key_cycles[key] += c
        key_cause_cycles[key][cause] += c
        key_insns[key] += n

    lle_keys = set(lle)
    known_gap = lle_keys | uncovered
    floor_rom = sum(1 for k in floor if not k & RAM_KEY)
    share = pct(len(floor), len(floor) + len(known_gap))

    print(f"Gap bracket for {args.rom.name} ({snes65816.get_rom_mapping()}, "
          f"{len(rom) // 1024} KiB)")
    print(f"  floor (compiled):           {len(floor):>8,} instruction locations"
          + (f" ({len(floor) - floor_rom:,} with no ROM home)" if len(floor) != floor_rom else ""))
    print(f"  known gap (code, not native): {len(known_gap):>6,}")
    print(f"    decoded, LLE-only variants: {len(lle_keys):>6,}")
    print(f"    executed, never decoded:    {len(uncovered):>6,}"
          + ("" if args.capture else "   (no capture given)"))
    print(f"  native share of known code: {share:6.2f}%  (upper bound; captures tighten it)")

    by_blocker = Counter(blocker_of[k] for k in lle_keys)
    if by_blocker:
        print("  why decoded code is not native (instruction locations):")
        for name, n in by_blocker.most_common():
            cyc = sum(key_cycles[k] for k in lle_keys if blocker_of[k] == name)
            extra = f", {pct(cyc, sum(cause_cycles.values())):5.1f}% of interpreted cycles" if records else ""
            print(f"    {name:<30} {n:>7,}{extra}")

    if records:
        total_c = sum(cause_cycles.values())
        total_i = sum(cause_insns.values())
        print(f"  misses (interpreter at runtime): {len(miss_keys):,} locations, "
              f"{total_i:,} instructions, {total_c:,} cycles")
        labels = {"idle_wait": "wait loop (waiting, not work)",
                  "uncovered": "never decoded (missing code)",
                  "lle_variant": "decoded, LLE-only (proof failure)",
                  "tier_down_same_width": "compiled at this width, not re-entered",
                  "tier_down_other_width": "compiled only at another width"}
        for cause in labels:
            print(f"    {labels[cause]:<40} {pct(cause_cycles[cause], total_c):6.2f}% of cycles"
                  f"  ({cause_insns[cause]:,} instructions)")
        if sa1:
            print(f"  SA-1 interpreted work (not bracketed): "
                  f"{sum(int(r['guest_cycles']) for r in sa1):,} cycles")

    if conflicts:
        sample = ", ".join(f"{describe(k, rep)} in {describe(v, rep)}"
                           for k, v in sorted(conflicts.items())[:4])
        print(f"  decode conflicts: the interpreter started {len(conflicts):,} instruction(s) "
              f"inside compiled instructions ({sample}); that compiled decode "
              "disagrees with the game, check widths and inline arguments there")

    execution = load_execution(args.execution_log) if args.execution_log else None
    if execution:
        native = int(execution.get("scpu_native_cycles", execution.get("native_bus_cycles", 0)))
        interp = int(execution.get("scpu_interpreted_cycles", execution.get("interpreted_bus_cycles", 0)))
        print(f"  native share of time:       {pct(native, native + interp):6.2f}%  "
              f"(S-CPU cycles, idle fast-forward excluded; {execution['sessions']} "
              f"session(s), {execution.get('frame', 0):,} frames)")
        if records:
            work = interp - cause_cycles["idle_wait"]
            print(f"  ...without interpreted waits: {pct(native, native + work):6.2f}%  "
                  "(waits in compiled code still count as native)")

    gap_groups = []
    if records:
        hot = [k for k in known_gap | (miss_keys & floor)
               if key_cycles[k] - key_cause_cycles[k]["idle_wait"] > 0]
        for g in islands(hot, rep):
            kinds = Counter()
            for k in g:
                kinds.update(key_cause_cycles[k])
            kinds.pop("idle_wait", None)
            cyc = sum(kinds.values())
            cause = kinds.most_common(1)[0][0]
            blockers = Counter()
            for k in g:
                if k in blocker_of:
                    blockers[blocker_of[k]] += key_cycles[k]
            lle_here = cause == "lle_variant"
            gap_groups.append({
                "start": describe(g[0], rep), "locations": len(g), "cycles": cyc,
                "cause": cause,
                "blocker": blockers.most_common(1)[0][0] if lle_here and blockers else None,
                "variant": next((lle[k] for k in g if k in lle), None) if lle_here else None,
            })
        gap_groups.sort(key=lambda g: -g["cycles"])
        if gap_groups and args.top:
            total_c = sum(cause_cycles.values()) - cause_cycles["idle_wait"]
            print(f"  hottest gaps, waits excluded (top {min(args.top, len(gap_groups))} "
                  f"of {len(gap_groups)}; % of interpreted work):")
            for g in gap_groups[:args.top]:
                why = g["blocker"] or g["cause"]
                where = f"  in {g['variant']}" if g["variant"] else ""
                print(f"    {g['start']:<10} {pct(g['cycles'], total_c):6.2f}%  "
                      f"{g['locations']:>4} loc  {why}{where}")

    if args.json:
        report = {
            "schema": "snesrecomp gap bracket v1",
            "rom_sha256": rom_sha256,
            "floor": len(floor),
            "known_gap": len(known_gap),
            "known_gap_lle": len(lle_keys),
            "known_gap_uncovered": len(uncovered),
            "native_code_share_upper_bound": round(share, 4),
            "lle_blockers": dict(by_blocker),
            "misses": {"locations": len(miss_keys),
                       "instructions": dict(cause_insns),
                       "cycles": dict(cause_cycles)} if records else None,
            "execution": execution,
            "decode_conflicts": [{"runtime_start": describe(k, rep),
                                  "compiled_instruction": describe(v, rep)}
                                 for k, v in sorted(conflicts.items())],
            "gap_regions": gap_groups,
            "known_gap_locations": {
                "lle_variant": sorted(describe(k, rep) for k in lle_keys),
                "uncovered": sorted(describe(k, rep) for k in uncovered),
            },
        }
        args.json.parent.mkdir(parents=True, exist_ok=True)
        args.json.write_text(json.dumps(report, indent=1) + "\n", encoding="utf-8")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
