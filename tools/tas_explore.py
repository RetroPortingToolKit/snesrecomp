#!/usr/bin/env python3
"""Find recompiler coverage gaps by exploring a TAS inside a reference emulator.

A TAS movie only plays back correctly on the emulator it was recorded on, so
this tool never asks the port to replay it. It drives that emulator instead,
through a small line protocol (see PROTOCOL), and collects every call and
indirect-jump landing the game reaches: the target address and the M/X flags
on arrival. A landing with no compiled entry is a coverage gap, the same thing
the port's interpreter bridge records as a call_gap or goto_gap.

The exploration follows deepeel's campaign (github.com/r043v/deepeel,
src/explore): the movie, with a savestate every --cut-frames; a no-input run
from power-on (boot attract) and from the movie's end (post-movie); then a pool
of tasks -- four runs of random pads, or four of random 5 s movie segments --
from those savestates, picked by expected new instructions per second.
Progress (snapshots, stall checks, task yield) counts newly executed
(PC, E, M, X) instructions; the result is the landings.

Measured on Plok (TASVideos 4365M, bsnes 0.87): the movie alone gives the
same 606 landings as a fully synchronized port replay, in 3.5 minutes instead
of 8.5; 15 minutes of exploration reach 653, a level that exploring through
the port took about 45 minutes to reach. See docs/TAS_DISCOVERY.md.

For BizHawk "BSNES" (bsnes 0.87) movies the server is bsnes-oracle,
https://github.com/rages4calm/bsnes-oracle (GPLv3, kept out of this repository).
"""
from __future__ import annotations

import argparse
import csv
import hashlib
import json
from pathlib import Path
import subprocess
import sys
import time

if __package__ in (None, ""):
    sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from tools.tas_inputs import Timeline, generate_runs, load_recording  # noqa: E402

PROTOCOL = """\
The emulator reads commands on stdin and answers each with one line on
stdout, "ok ..." or "err ...". It is started with the ROM loaded and powered
on, at frame 0. Pad words use the snesrecomp bit order (bit 0 = B, then Y,
Select, Start, Up, Down, Left, Right, A, X, L, R).

  save S        keep the current machine state in slot S   -> ok FRAME BYTES
  load S        restore slot S                              -> ok FRAME
  free S        drop slot S                                 -> ok BYTES
  run N         followed by N lines "P1 P2" (hex pad words), one per frame
                -> ok FRAME NEW_LANDINGS TOTAL_LANDINGS NEW_INSNS TOTAL_INSNS
  dump PATH     write every landing as CSV                  -> ok COUNT
  quit

Frames follow the movie's recorder: frame k shows the k-th movie row (BizHawk
semantics: install the row, run to the frame event). A landing is the
(target PC, M, X, E) reached right after JSR/JSL/JSR (abs,X) (kind "call") or
JMP (abs)/(abs,X)/JML [abs] (kind "goto"); an instruction is an executed
(PC, E, M, X). Both sets survive loads: a load rolls back the machine, never
what was found. CSV columns:
  kind,target_pc24,entry_mx,emulation,site_pc24,first_frame,last_frame,hits
"""

# deepeel src/explore/campaign.h (see docs/TAS_DISCOVERY.md for the mapping).
CUT_FRAMES = 300
CHUNK_FRAMES = 300
TRIAL_MIN, TRIAL_STALL, TRIAL_MAX = 3600, 600, 36000           # CAMP_RANDOM_MIN / STALL, a cost cap
BOOT_MIN, BOOT_STALL, BOOT_MAX = 36000, 3600, 216000          # CAMP_ATTRACT_*
POST_MIN, POST_STALL, POST_MAX = 14400, 7200, 216000          # CAMP_POST_ATTRACT_*, CAMP_ATTRACT_MAX
DEEP_MIN, AGAIN_MIN, MAX_PASSES = 32, 64, 12                  # CAMP_DEEP_MIN, CAMP_RANDOM_AGAIN / PASSES
HOLD_FRAMES = 8
TASK_RUNS = {"random": ("random_no_menu", "random_no_start", "random", "random"),
             "splice": ("recorded_segments",) * 4}           # CAMP_RANDOM_RUNS 4
TECHNIQUES = ("random", "splice")
BOOT_RANDOM_TASKS = 4                                         # CAMP_BOOT_RANDOM_TASKS
PRIOR_KEYS, PRIOR_SCORE_DIV, PRIOR_SCORE_CAP, PRIOR_SECONDS, PRIOR_WEIGHT = 16, 16, 16000, 15, 4
REGION_FRAMES, REGION_PRIOR, FLOOR_EVERY, SCORE_BUCKETS = 1800, 256, 8, 17
STATE_BUDGET = 6 << 30


class Emulator:
    """One emulator process speaking PROTOCOL."""

    def __init__(self, command):
        self.proc = subprocess.Popen(command, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                     text=True, bufsize=1 << 16)

    def call(self, line, rows=()):
        self.proc.stdin.write(line + "\n" + "".join(f"{a:x} {b:x}\n" for a, b in rows))
        self.proc.stdin.flush()
        reply = self.proc.stdout.readline().split()
        if not reply or reply[0] != "ok":
            raise RuntimeError(f"emulator: {line!r} -> {' '.join(reply) or 'no reply'}")
        return [int(value) for value in reply[1:]]

    def close(self):
        try:
            self.proc.stdin.write("quit\n")
            self.proc.stdin.flush()
            self.proc.wait(timeout=60)
        except (OSError, subprocess.TimeoutExpired):
            self.proc.kill()


def rows_of(runs):
    rows = []
    for run in runs:
        masks = list(run["masks"]) + [0] * (2 - len(run["masks"]))
        rows.extend([(masks[0], masks[1])] * run["frames"])
    return rows


def seed_for(base, name):
    return int.from_bytes(hashlib.sha256(f"{base}:{name}".encode("ascii")).digest()[:8], "little")


def bitrev(value):
    return int(f"{value & 0xFFFFFFFF:032b}"[::-1], 2)


def score_bucket(score):
    bucket = 0
    while score and bucket < SCORE_BUCKETS - 1:
        score >>= 1
        bucket += 1
    return bucket


def weighted_tasks(cuts, cut_scores):
    """deepeel's task pool (src/explore/stack.c). Yields (name, item, cohort)
    and takes each finished run back through send() as {"keys", "seconds",
    "snapshots"}; snapshots become new items, productive tasks play again."""
    tasks, stats, regions = [], {}, {}
    picked = dict.fromkeys(TECHNIQUES, 0)
    counter = {"id": 0, "deep": 0}
    launches = 0

    def new_item(seed, score, key, techniques=TECHNIQUES):
        item = {"id": counter["id"], "pass": 0, "seed": seed, "score": score, "key": key}
        counter["id"] += 1
        tasks.extend({"tech": tech, "item": item} for tech in techniques)

    def rate(task):
        item = task["item"]
        keys, seconds = stats.get((task["tech"], item["pass"] != 0, score_bucket(item["score"])), (0, 0.0))
        prior = PRIOR_KEYS + min(item["score"], PRIOR_SCORE_CAP) / PRIOR_SCORE_DIV
        return (keys + PRIOR_WEIGHT * prior) / (seconds + PRIOR_WEIGHT * PRIOR_SECONDS)

    def region(task):
        return min(task["item"]["seed"]["frame"] // REGION_FRAMES, 511)

    def priority(task):
        expected, got = regions.get(region(task), (0.0, 0))
        return rate(task) * min(4.0, max(0.25, (got + REGION_PRIOR) / (expected + REGION_PRIOR)))

    for index, cut in enumerate(cuts):
        new_item(cut, cut_scores.get(cut["frame"], 0), bitrev(index))
    for key in range(1, BOOT_RANDOM_TASKS):           # more power-on pad tasks, each its own seeds
        new_item(cuts[0], 0, key, ("random",))
    while tasks:
        if launches % FLOOR_EVERY == FLOOR_EVERY - 1:  # one start in eight to the least-served technique
            have = {task["tech"] for task in tasks}
            floor = min(have, key=lambda tech: (picked[tech], TECHNIQUES.index(tech)))
            index = min((i for i, task in enumerate(tasks) if task["tech"] == floor),
                        key=lambda i: (tasks[i]["item"]["pass"], tasks[i]["item"]["key"], i))
        else:
            index = max(range(len(tasks)), key=lambda i: (priority(tasks[i]), -tasks[i]["item"]["key"], -i))
        task = tasks.pop(index)
        tech, item = task["tech"], task["item"]
        launches += 1
        picked[tech] += 1
        gain, seconds = 0, 0.0
        for run, cohort in enumerate(TASK_RUNS[tech]):
            name = f"item{item['id']:05d}-p{item['pass']:02d}-{tech}-{run}"
            result = yield name, item, cohort
            gain += result["keys"]
            seconds += result["seconds"]
            for snap in result["snapshots"]:
                new_item(snap, snap["found"], bitrev(counter["deep"]))
                counter["deep"] += 1
        seconds = max(seconds, 0.1)
        expected, got = regions.get(region(task), (0.0, 0))
        regions[region(task)] = (expected + rate(task) * seconds, got + gain)
        bucket = (tech, item["pass"] != 0, score_bucket(item["score"]))
        keys, spent = stats.get(bucket, (0, 0.0))
        stats[bucket] = (keys + gain, spent + seconds)
        if gain >= AGAIN_MIN and item["pass"] + 1 < MAX_PASSES:
            tasks.append({"tech": tech, "item": {**item, "pass": item["pass"] + 1, "score": gain}})


class Explorer:
    def __init__(self, emulator, timeline, minutes, *, random_seed=1, cut_frames=CUT_FRAMES,
                 movie_frames=None, clock=time.monotonic):
        self.emu = emulator
        self.timeline = timeline
        self.clock = clock
        self.start = clock()
        self.deadline = self.start + minutes * 60
        self.random_seed = random_seed
        self.cut_frames = cut_frames
        self.movie_frames = timeline.frame_count if movie_frames is None else movie_frames
        self.slots = 0
        self.state_bytes = 0
        self.landings = 0
        self.phases = {}
        self.curve = []

    def elapsed(self):
        return self.clock() - self.start

    def out_of_time(self):
        return self.clock() >= self.deadline

    def save(self, frame, found=0):
        slot = self.slots
        self.slots += 1
        _, self.state_bytes = self.emu.call(f"save {slot}")
        return {"frame": frame, "slot": slot, "found": found}

    def run(self, rows, phase):
        frame, new, total, keys, _ = self.emu.call(f"run {len(rows)}", rows)
        if total < self.landings:
            raise RuntimeError("landing total went down: the emulator rolled back what it found")
        self.landings = total
        self.phases[phase] = self.phases.get(phase, 0) + new
        self.curve.append((round(self.elapsed(), 1), total))
        return frame, keys

    def movie(self):
        cuts, scores, frame = [self.save(0)], {}, 0
        while frame < self.movie_frames:
            take = min(self.cut_frames, self.movie_frames - frame)
            rows = rows_of(self.timeline.slice_runs(frame, take))
            _, keys = self.run(rows, "movie")
            frame += take
            scores[frame] = keys
            cuts.append(self.save(frame))
        return cuts, scores

    def idle(self, phase, seed, minimum, stall, maximum):
        self.emu.call(f"load {seed['slot']}")
        total = last = 0
        while total < maximum and not self.out_of_time():
            take = min(CHUNK_FRAMES, maximum - total)
            _, keys = self.run([(0, 0)] * take, phase)
            total += take
            if keys:
                last = total
            if total >= minimum and total - last >= stall:
                break
        return total

    def trial(self, name, item, cohort):
        began = self.clock()
        self.emu.call(f"load {item['seed']['slot']}")
        seed = seed_for(self.random_seed, name)
        total = last = found = 0
        snapshots = []
        while not self.out_of_time():
            take = min(CHUNK_FRAMES, TRIAL_MAX - total)
            runs = generate_runs(self.timeline, cohort, seed, total, take, HOLD_FRAMES, "deepeel")
            _, keys = self.run(rows_of(runs), cohort)
            total += take
            if keys:
                found += keys
                last = total
                if keys >= DEEP_MIN and self.state_bytes < STATE_BUDGET:
                    snapshots.append(self.save(item["seed"]["frame"] + total, keys))
            if total >= TRIAL_MAX or (total >= TRIAL_MIN and total - last >= TRIAL_STALL):
                break
        return {"keys": found, "seconds": self.clock() - began, "snapshots": snapshots}

    def explore(self):
        cuts, scores = self.movie()
        movie_done = self.elapsed()
        self.idle("boot_attract", cuts[0], BOOT_MIN, BOOT_STALL, BOOT_MAX)
        if self.movie_frames == self.timeline.frame_count:
            self.idle("post_movie", cuts[-1], POST_MIN, POST_STALL, POST_MAX)
        walk = weighted_tasks(cuts, scores)
        trials = 0
        try:
            name, item, cohort = next(walk)
            while not self.out_of_time():
                result = self.trial(name, item, cohort)
                trials += 1
                name, item, cohort = walk.send(result)
        except StopIteration:
            pass
        return {"seconds": round(self.elapsed(), 1), "movie_seconds": round(movie_done, 1),
                "movie_frames": self.movie_frames, "trials": trials, "landings": self.landings,
                "landings_by_phase": self.phases, "state_bytes": self.state_bytes}


def read_landings(path):
    with open(path, newline="", encoding="ascii") as stream:
        return list(csv.DictReader(stream))


def gaps(landings, program=None):
    """Landings without a compiled entry for their exact (PC, M/X) variant;
    with no program manifest every landing is reported."""
    nodes = (program or {}).get("nodes", {})
    result = {}
    for row in landings:
        key = f"{int(row['target_pc24'], 16):06X}:{row['entry_mx']}"
        if key in nodes:
            continue
        gap = result.setdefault(key, {
            "target_pc24": f"0x{int(row['target_pc24'], 16):06X}", "entry_mx": row["entry_mx"],
            "emulation": int(row["emulation"]), "site_kinds": [], "site_pc24": row["site_pc24"],
            "first_frame": int(row["first_frame"]), "hits": 0})
        kind = "call_gap" if row["kind"] == "call" else "goto_gap"
        if kind not in gap["site_kinds"]:
            gap["site_kinds"].append(kind)
        gap["hits"] += int(row["hits"])
    return [result[key] for key in sorted(result)]


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter,
                                     epilog=PROTOCOL)
    parser.add_argument("recording", type=Path, help="snes-input-recording-1 JSON (tools/tas_inputs.py import-bk2)")
    parser.add_argument("--rom", required=True, type=Path)
    parser.add_argument("--out", required=True, type=Path)
    parser.add_argument("--minutes", type=float, default=15.0, help="wall-clock budget (default 15)")
    parser.add_argument("--program-manifest", type=Path, help="src/gen/program_manifest.json: drop compiled entries")
    parser.add_argument("--cut-frames", type=int, default=CUT_FRAMES)
    parser.add_argument("--random-seed", type=int, default=1)
    parser.usage = "%(prog)s RECORDING --rom ROM --out DIR [options] -- EMULATOR [ARGS...]"
    argv = list(sys.argv[1:] if argv is None else argv)
    split = argv.index("--") if "--" in argv else len(argv)
    args = parser.parse_args(argv[:split])
    args.emulator = argv[split + 1:]   # the PROTOCOL server's command line; {rom} becomes the ROM path
    if not args.emulator:
        parser.error("give the emulator command after --")
    try:
        timeline = Timeline(load_recording(args.recording, args.rom))
        program = json.loads(args.program_manifest.read_text(encoding="utf-8")) if args.program_manifest else None
        args.out.mkdir(parents=True, exist_ok=True)
        command = [part.replace("{rom}", str(args.rom)) for part in args.emulator]
        emulator = Emulator(command)
        try:
            summary = Explorer(emulator, timeline, args.minutes, random_seed=args.random_seed,
                               cut_frames=args.cut_frames).explore()
            landings_path = (args.out / "landings.csv").resolve()
            emulator.call(f"dump {landings_path}")
        finally:
            emulator.close()
        found = gaps(read_landings(landings_path), program)
        summary["gaps"] = len(found)
        (args.out / "gaps.json").write_text(json.dumps({"rom": args.rom.name, "gaps": found}, indent=1) + "\n",
                                           encoding="utf-8")
        (args.out / "summary.json").write_text(json.dumps(summary, indent=1) + "\n", encoding="utf-8")
        print(json.dumps({"ok": True, **summary}, sort_keys=True))
        return 0
    except (OSError, ValueError, RuntimeError) as error:
        print(json.dumps({"ok": False, "error": str(error)}), file=sys.stderr)
        return 2


if __name__ == "__main__":
    raise SystemExit(main())
