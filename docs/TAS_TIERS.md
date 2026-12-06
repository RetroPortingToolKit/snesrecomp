# TAS tiers: checking a build against BizHawk

A "tier" is a recorded input sequence (a TAS movie, or a script) with saved checkpoints, used to check that a native
build behaves like an emulator over a long run. `tools/tas/segments.sh` splits the run into segments that start from saved
states and runs them in parallel, so a 30-minute movie is checked in a few minutes, and compares the work RAM at every
checkpoint with BizHawk's. The rest of `tools/tas/` produces the BizHawk side, converts movies, and helps locate where a
build drifts.

## Game frames

The checkpoints are counted in *game frames*: game frame N is the Nth controller read since power-on
(`SNESRECOMP_INPUT_CLOCK=joypad`; on the BizHawk side the Nth non-lag frame), so a lag frame does not shift the counting
between the two sides. Inputs are an `--input-script` for the build (`tools/tas/tas_to_script.py` makes one from a
`.bk2`).

## segments.sh

```
tools/tas/segments.sh setup SEGDIR EXE ROM SCRIPT END STEP [--poweron DIR] [--bizhawk EMUHAWK MOVIE|- BIZHAWK_ROM]
                      [--env NAME=VALUE]... [--place MODE_ADDR LEVEL_ADDR] [--ppu]
tools/tas/segments.sh check SEGDIR EXE ROM [--jobs N] [--out DIR] [--known-ok]
```

- `setup` plays SCRIPT once with a reference build, saving a full state and a RAM dump at every checkpoint
  (0, STEP, 2*STEP ... END), and has BizHawk (`--bizhawk`) play the movie to dump the work RAM at the same game frames
  (`bizhawk_dump_game_frames.lua`). `--bizhawk EMUHAWK - ROM` has BizHawk play SCRIPT itself instead of a movie.
  `--poweron DIR` starts both sides from the same power-on memory (`bizhawk_dump_poweron.lua`; BizHawk's core fills
  WRAM with a pattern, and games that read what they never wrote depend on it). `--env` sets a runner variable the
  run needs, saved for every later check. `--ppu` also dumps VRAM, CGRAM, OAM and a rendered frame on both sides.
- `check` runs every segment from its state, in parallel, and compares the work RAM (and cartridge RAM, I-RAM on SA-1)
  at its end with BizHawk. A segment passes when no byte differs (scratch `$0000-$000F` and the stack page excepted)
  and the two "place" bytes agree (`--place`: the game's mode and level/room addresses, hex WRAM offsets, optional).
  The last lines count the failed segments and the segments that differ at all. Any byte differing fails the
  segment; `--known-ok` passes a segment that has no byte differing from the reference build beyond what the reference
  build already differed on. A saved state a build refuses to load is named and counted as a failure ("never ran").

The saved states are guest state plus the runner's state-format version: **a state is only valid for runner builds of
the same format version**, so a bump of the format needs `setup` again (BizHawk's dumps are kept when `setup` is run
without `--bizhawk`).

## Other tools

| tool | purpose |
|---|---|
| `buildcmp.sh SEGDIR ROM EXE_A EXE_B` | run `check` for two builds of one game and compare the tables and the per-segment counters: proves a rebuild or a refactor changed nothing |
| `ramcmp.py DIR_A DIR_B` | compare two sets of `wram_N.bin` dumps, printing the first differing bytes per game frame |
| `cmp_frames.py A.png B.png` | compare a BizHawk screenshot with the runner's frame (5-bit channel expansion differs) |
| `tas_to_script.py` | `.bk2` input log + lag trace to an input script on the game-frame clock |
| `bizhawk_dump_loads.lua` | play a movie, log per-frame state and dump RAM at level/room loads (`TAS_MODE_ADDR`, `TAS_LEVEL_ADDR`, `TAS_ANIM_ADDR`, `TAS_LOAD_MODE` name the bytes) |
| `bizhawk_dump_game_frames.lua`, `bizhawk_dump_poweron.lua`, `bizhawk_checkpoint_states.lua` | the BizHawk side of `segments.sh`; BizHawk save states every N frames |
| `lagmap.py` | where a build gains or loses lag frames against BizHawk |
| `nmicheck.sh`, `nmicheck.py`, `bizhawk_nmi_log.lua` | compare NMI entry times with BizHawk's over the segments |
| `beamdiff.py`, `bizhawk_trace_window.lua` | line a beam trace of the build up with a BizHawk Trace Logger file and report where timing drifts |
| `spcwait.py`, `spchandshakes.py`, `bizhawk_spc_waits.lua`, `bizhawk_port_pcs.lua` | time the sound driver's handshakes (command to ready) on both sides |
| `msu_catalog.sh` | a local mod catalog that turns an MSU-1 pack on for a headless run |
| `acc-replay/` | short power-on replay of an SA-1 game against BizHawk with FastCoprocessors off, comparing RAM and the H/V-counter reads |
| `sa1speed/` | run an SA-1 speed-test ROM and compare the results with a hardware table you supply |

BizHawk runs should have sound off. Nothing recorded (movies, dumps, states, screenshots) belongs in the repository.

## What it needs from the runner

`segments.sh` is useful only against a runner that provides these, all of which are environment variables or options of
the generated project's executable:

- `--input-script`, `--capture-out`, `--capture-every`, `--exit-at-frame`, `--load-state`, `--config`;
- `SNESRECOMP_INPUT_CLOCK=joypad`, `SNESRECOMP_GAME_FRAME_START`, `SNESRECOMP_EXIT_AFTER_GAME_FRAME`
  (the game-frame clock);
- `SNESRECOMP_STATE_SAVE` (states at game frames), `SNESRECOMP_RAM_SAVE` / `SNESRECOMP_RAM_LOAD` (WRAM dumps at game
  frames, power-on memory), `SNESRECOMP_SAVE_DIR`;
- with `--ppu`: `SNESRECOMP_PPU_DUMP`.

The other tools read further runner logs (`SNESRECOMP_BEAM_TRACE`, `SNESRECOMP_NMI_LOG`, `SNESRECOMP_INPUT_CLOCK_LOG`,
`SNESRECOMP_PORT_LOG`, `SNESRECOMP_PPU_READ_LOG`, `SNESRECOMP_REGWRITE_DIAG`, `SNESRECOMP_SA1_TIMING`). A runner that
lacks one of them fails the step that needs it and nothing else; the BizHawk scripts and the comparison scripts have no
runner dependency.

## Setting up a tier

1. Build the ROM as a native project (an interpreter-only build if the reference should be the interpreter).
2. Dump the power-on memory: `TAS_OUT=poweron EmuHawk --movie=MOVIE --lua=tools/tas/bizhawk_dump_poweron.lua ROM`.
3. Make the input script: `tas_to_script.py` (or write one).
4. `segments.sh setup SEGDIR EXE ROM SCRIPT END STEP --poweron poweron --bizhawk EMUHAWK MOVIE ROM`.
5. `segments.sh check SEGDIR EXE ROM`: `0 of N segments failed` and `0 of N segments differ` is a pass.

## Tests

`tests/test_tas_tools.py` checks the comparison scripts on synthetic dumps.
