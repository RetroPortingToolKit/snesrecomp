# TAS gap discovery in a reference emulator

A tool-assisted speedrun (TAS) plays most of a game in minutes, which makes it
a quick way to find code the static recompiler missed. The obstacle is that a
movie only plays back correctly on the emulator it was recorded on: anywhere
else, timing drifts within seconds and the inputs steer the wrong scene.

`tools/tas_explore.py` doesn't ask the port to replay the movie. It plays the
movie inside the recording emulator, through a small line protocol, and
collects every call and indirect-jump landing the game reaches: the target PC
and its M/X flags on arrival. A landing whose exact variant has no compiled
entry is a coverage gap. That's the same thing the port's interpreter bridge
records as `call_gap` / `goto_gap` (see [COVERAGE_FEEDBACK.md](COVERAGE_FEEDBACK.md)).

The port is never run, so nothing has to be synchronized with it.

## What it found on Plok

Plok (TASVideos 4365M, 26 minutes, recorded on BizHawk's bsnes 0.87 core),
against a build that compiles almost nothing, so every landing is a gap:

- **Movie only:** 606 gaps in 3.5 minutes. A port replay made to sync with the
  recorder, cycle for cycle, found the identical 606 and took 8.5 minutes.
  Without that sync work the port's replay left the route within the first
  minute and found 393.
- **With exploration:** 650 gaps after 10 minutes and 653 after 15. The same
  schedule run through the port had 606 at 10 minutes and needed about 45 to
  reach 654. Every gap the emulator found was also in the port's results.

The emulator is faster for two reasons. It needs no sync work, and each trial
loads one savestate and plays on, where the port has to relaunch the game for
every 5-second chunk.

## Use

```sh
python tools/tas_inputs.py import-bk2 movie.bk2 --rom game.sfc --output movie.json
python tools/tas_explore.py movie.json --rom game.sfc --out discovery \
  --minutes 15 --program-manifest build/src/gen/program_manifest.json \
  -- /path/to/emulator --rom {rom} --serve 1
```

Everything after `--` is the emulator's command line, used as is (give a
native path on Windows); `{rom}` is replaced by the ROM path. The run writes:

- `landings.csv`: every landing, as the emulator reported it.
- `gaps.json`: landings whose exact `PC:MxXy` variant is not a node of the
  program manifest (without `--program-manifest`, every landing). Each lists
  the call/goto site, the first frame it was reached and its hit count. The
  match is exact: a landing in a mirror bank of a compiled entry is reported.
- `summary.json`: time spent, gaps per phase, and the movie's own timing.

Treat the gaps like the candidates coverage capture reports: entries that
need analysis, a build and a replay check before they are trusted.

## The emulator protocol

Any emulator that runs the movie's original core can serve. The tool talks
to it over stdin/stdout; `python tools/tas_explore.py --help` prints the full
protocol. In short: `save`/`load`/`free` savestate slots, `run N` frames of
pad words (reporting new landings and newly executed instructions), and
`dump` the landings as CSV. Loads roll back the machine, never what was found.

The Plok numbers above come from a headless build of BizHawk's bsnes 0.87 core,
the "BSNES" core that TASVideos SNES movies from BizHawk 2.x use, with
whole-memory savestates and this protocol. bsnes is GPLv3, so that build is
kept out of this repository.

## How it explores

The schedule follows deepeel's campaign (github.com/r043v/deepeel,
`src/explore`), with its constants:

| Phase | What runs | deepeel |
| --- | --- | --- |
| Movie | the whole movie, a savestate every 300 frames (`--cut-frames`) | movie replay |
| Boot attract | no input from power-on: at least 36,000 frames, until 3,600 pass with nothing new, at most 216,000 | `CAMP_ATTRACT_MIN` / `STALL` / `MAX` |
| Post-movie | no input from the movie's end: at least 14,400 frames, until 7,200 pass with nothing new | `CAMP_POST_ATTRACT_MIN` / `STALL` |
| Tasks | from each savestate: four runs of random pads (two never press Start, one of those never Select), or four runs of random 5 s movie segments | `CAMP_RANDOM_RUNS 4` |

A run lasts at least 3,600 frames and stops after 600 with no new
instruction (`CAMP_RANDOM_MIN` / `STALL`), capped at 36,000. A 300-frame
chunk that executes 32 or more new instructions leaves a savestate that joins
the pool (`CAMP_DEEP_MIN`), scored by what it found. A task that finds 64 or
more is played again with fresh seeds, up to 12 passes (`CAMP_RANDOM_AGAIN` /
`PASSES`). Four more power-on pad tasks start the pool
(`CAMP_BOOT_RANDOM_TASKS`). The no-input runs feed results only; their states
are not queued, as in deepeel.

The next task is the one expected to find the most new instructions per
second. That estimate comes from what its technique found on items of the
same kind (first play or replay) and score size, plus a prior that grows
with the item's score. It is then corrected by how its 30-second
neighbourhood of the movie did against expectations. One start in eight goes
to the technique served least (`CAMP_PRIOR_*`, `CAMP_REGION_*`,
`CAMP_FLOOR_EVERY`). Progress counts executed (PC, E, M, X) instructions, as
deepeel counts ROM bytes; the result is the landings.
