# Finding coverage gaps with TAS movies

A tool-assisted speedrun (TAS) plays most of a game in minutes, which makes it
a fast way to reach code the static recompiler never saw. `tools/tas_explore.py`
plays a published TAS movie, explores from savestates along its route, and
reports every call or indirect jump that landed somewhere with no compiled
entry. These are the same `call_gap` / `goto_gap` landings that
[coverage capture](COVERAGE_FEEDBACK.md) records while the port runs.

A movie only plays back correctly on the emulator it was recorded on.
Anywhere else, timing drifts within seconds and the recorded buttons steer the
wrong scene. So the tool does not ask the port to replay anything. It drives
the **recording emulator** through a small stdin/stdout protocol, and the port
is never run.

## Results on Plok

Plok (TASVideos 4365M, 26 minutes, recorded on BizHawk's bsnes 0.87 core),
against a build that compiles almost nothing, so every landing is a gap:

| Method | Gaps | Time |
| --- | --- | --- |
| Port replays the movie, no timing work | 393 | leaves the route within a minute |
| Port replays the movie, cycle-synced to bsnes 0.87 | 606 | 8.5 min |
| **Recording emulator plays the movie** | **606**, the identical set | **3.5 min** |
| Exploration driven through the port | 606 / 654 | 10 min / about 45 min |
| **Exploration in the recording emulator** | **650 / 653** | **10 min / 15 min** |

Every gap the emulator found was also found through the port. It is faster
for two reasons. Nothing has to be synchronized, and each exploration run
loads one savestate and plays on, where the port relaunches the game for
every 5-second chunk.

## What you need

- **The game's ROM**, the exact dump the movie was made for. TASVideos lists
  the ROM checksum on each movie's page.
- **The movie file:** BizHawk `.bk2` or lsnes `.lsmv`.
- **An emulator server for the movie's core.** For BizHawk 2.x movies made
  with the "BSNES" core (bsnes 0.87, most SNES movies from 2015–2020), build
  [bsnes-oracle](https://github.com/rages4calm/bsnes-oracle). It is Windows
  x64 and GPLv3, so it lives outside this repository. Movies from other cores
  (Snes9x, lsnes's bsnes v085, newer BizHawk cores) need a server built from
  that core; see [The emulator protocol](#the-emulator-protocol).
- **Your port's `src/gen/program_manifest.json`,** so gaps the build already
  compiles are left out.

## Step by step

### 1. Build the emulator

```sh
git clone https://github.com/rages4calm/bsnes-oracle
cd bsnes-oracle && sh build.sh        # llvm-mingw or MinGW-w64 clang on PATH
```

### 2. Import the movie

```sh
python tools/tas_inputs.py import-bk2 movie.bk2 --rom game.sfc --output movie.json
```

This checks the ROM against the movie's checksum and keeps only the pad
inputs. Use `import-lsmv` for lsnes movies.

### 3. Check that the movie plays (recommended)

A movie that desyncs in its recording emulator means the wrong ROM, the
wrong core or the wrong settings, and every result after that point is
noise. Play it once and look at the end:

```sh
python tools/tas_inputs.py export movie.json --rom game.sfc --output movie.txt
bsnes-oracle.exe --rom game.sfc --script movie.txt --frames N --out check --png-every 3600
```

`N` is the movie's frame count (printed by `import-bk2`). The screenshots
in `check/` should follow the run and end where the TAS ends, usually the
credits.

### 4. Explore

```sh
python tools/tas_explore.py movie.json --rom game.sfc --out discovery \
  --minutes 15 --program-manifest src/gen/program_manifest.json \
  -- C:\path\to\bsnes-oracle.exe --rom {rom} --serve 1
```

Everything after `--` is the emulator's command line, run as is, so give a
native path on Windows. `{rom}` is replaced by the ROM path.

`--minutes` is the wall-clock budget. The movie itself comes first and takes
about 1/7 of its own running time. On Plok, most gaps beyond the movie arrived
in the first 10 minutes of exploration. The run prints a one-line JSON summary
when it ends.

### 5. Read the results

`discovery/gaps.json` lists one entry per gap:

```json
{"target_pc24": "0x009F7B", "entry_mx": "M0X0", "emulation": 0,
 "site_kinds": ["call_gap"], "site_pc24": "0x00A016",
 "first_frame": 542, "hits": 81555}
```

- `target_pc24` and `entry_mx`: where execution landed, and the M/X flags on
  arrival. Together they are the exact variant the recompiler would need.
- `site_kinds`: `call_gap` (reached by `JSR`/`JSL`) or `goto_gap` (reached by
  an indirect `JMP`/`JML`), or both.
- `site_pc24`: the instruction that first made the transfer.
- `first_frame`, `hits`: when it was first reached, and how often.

### 6. Turn gaps into analysis roots

Treat gaps like coverage-capture candidates. They show what the game does, not
that generated code for them would be correct.

- **Call gaps in native mode** (`emulation: 0`) can become functions. Add a
  `[[func]]` to `recomp/symbols.toml` with `emit = true` and the landing's
  flags (`entry_m`, `entry_x`). Then regenerate (`tools/regen.sh`) and
  rebuild. See [GAME_PROJECT_SETUP.md](GAME_PROJECT_SETUP.md), step 6.
- **Goto gaps** (jump-table targets, task entry points) need an independently
  declared function boundary first. **Emulation-mode landings** are not
  automatic candidates. The same rules apply to coverage capture; see
  [COVERAGE_FEEDBACK.md](COVERAGE_FEEDBACK.md).

Then run the port with coverage capture over the same ground. Fewer fallbacks
is the evidence the new entries hold.

## Output files

| File | Contents |
| --- | --- |
| `landings.csv` | every landing the emulator saw: kind, target, flags, site, first and last frame, hits |
| `gaps.json` | landings whose exact `PC:MxXy` variant is not a node of the program manifest, merged across call/goto |
| `summary.json` | time spent, movie time, trials run, landings per phase, savestate memory, gap count |

Gap matching is exact. A landing in a mirror bank of a compiled entry (for
example `$80:9F7B` when `$00:9F7B` is compiled) is still reported.

## The emulator protocol

Any emulator that runs the movie's original core can serve. It reads commands
on stdin and answers each with one `ok …` or `err …` line:

| Command | Reply |
| --- | --- |
| `save S` | `ok FRAME BYTES` |
| `load S` | `ok FRAME` |
| `free S` | `ok BYTES` |
| `run N`, then N lines `P1 P2` (hex pad words, bit 0 = B … bit 11 = R) | `ok FRAME NEW_LANDINGS TOTAL_LANDINGS NEW_INSNS TOTAL_INSNS` |
| `dump PATH` | `ok COUNT`, after writing the landings CSV |
| `quit` | none |

A landing is the address and E/M/X flags reached right after `JSR`, `JSL`,
`JSR (abs,X)` (kind `call`), `JMP (abs)`, `JMP (abs,X)` or `JML [abs]` (kind
`goto`). Instructions are executed (PC, E, M, X); their growth tells the
explorer whether a run is still finding anything. Both sets must survive
loads: a load rolls back the machine, never what was found.
`python tools/tas_explore.py --help` prints the protocol, and bsnes-oracle's
[PROTOCOL.md](https://github.com/rages4calm/bsnes-oracle/blob/main/docs/PROTOCOL.md)
documents it in full.

## How it explores

The schedule follows deepeel's campaign
([r043v/deepeel](https://github.com/r043v/deepeel), `src/explore`) and uses
its constants:

| Phase | What runs | deepeel |
| --- | --- | --- |
| Movie | the whole movie, a savestate every 300 frames (`--cut-frames`) | movie replay |
| Boot attract | no input from power-on: at least 36,000 frames, until 3,600 pass with nothing new, at most 216,000 | `CAMP_ATTRACT_MIN` / `STALL` / `MAX` |
| Post-movie | no input from the movie's end: at least 14,400 frames, until 7,200 pass with nothing new | `CAMP_POST_ATTRACT_MIN` / `STALL` |
| Tasks | from each savestate: four runs of random pads (two never press Start, one of those never Select), or four runs of random 5 s movie segments | `CAMP_RANDOM_RUNS 4` |

- **Run length:** a run lasts at least 3,600 frames and stops after 600 with
  no new instruction (`CAMP_RANDOM_MIN` / `STALL`), capped at 36,000.
- **Snapshots:** a 300-frame chunk that executes 32 or more new instructions
  leaves a savestate in the pool (`CAMP_DEEP_MIN`), scored by what it found.
- **Replays:** a task that finds 64 or more plays again with fresh seeds, up to
  12 passes (`CAMP_RANDOM_AGAIN` / `PASSES`).
- **Extra starts:** four power-on pad tasks also start the pool
  (`CAMP_BOOT_RANDOM_TASKS`).
- **No-input runs:** these only add results; their states are not queued, as
  in deepeel.

Each pick is the task expected to find the most new instructions per second:

- what its technique found on items of the same kind (first play or replay)
  and score size;
- plus a prior that grows with the item's score;
- corrected by how its 30-second neighbourhood of the movie did against
  expectations.

One start in eight goes to the technique served least (`CAMP_PRIOR_*`,
`CAMP_REGION_*`, `CAMP_FLOOR_EVERY`).

## Limits

- **One movie per run.** The gaps cover the movie's route plus what
  exploration reaches from it. A speedrun skips most of a game; combine
  several movies, attract mode and ordinary coverage capture.
- **The core must match the movie.** bsnes-oracle replays BizHawk's BSNES
  (bsnes 0.87) movies; movies from other cores desync in it.
- **Savestate memory** grows by about 2 MB per state (740 MB after 15 minutes
  on Plok). New snapshots stop at 6 GB, and exploration continues from the
  states it already has.
- **Results vary between seeds.** `--random-seed` changes every random run;
  the movie phase is fully deterministic.

## Troubleshooting

| Message | Cause |
| --- | --- |
| `The system cannot find the file specified` | the emulator path is wrong; on Windows use a native `C:\...` path |
| `emulator: 'save 0' -> no reply` | the emulator started but exited, usually because the ROM did not load |
| `BK2 ROM SHA256 differs from ROM` or `Recording ROM binding mismatch` | the ROM is not the dump the movie (or the imported recording) was made for |
| `landing total went down` | the emulator rolled back what it found on a load; it must keep landings outside its savestates |
| `give the emulator command after --` | the `--` separator or the command after it is missing |
