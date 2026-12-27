# Compiled-code oracle

The runtime can check compiled code against the interpreter while a game runs.
Both are switched on by environment variables, need no special build, and leave
the run itself unchanged: every check runs speculatively from a kept copy of
the machine, and the real execution always runs last from that copy.

There are two modes:

| Mode | Switch | Checks | Catches |
| --- | --- | --- | --- |
| Per call | `SNESRECOMP_ORACLE=1` | each compiled variant on its first few real calls | a body whose exit registers, M/X/E widths or memory differ from the interpreter's |
| Per frame | `SNESRECOMP_ORACLE_FRAMES=1` | every frame, compiled against all-interpreted | anything that changes the machine, including code that only returns after an interrupt, and hangs |

Run headless (`SDL_AUDIODRIVER=dummy`, plus `SDL_VIDEODRIVER=dummy` for
`--script` runs).

The oracle lives in `runner/src/snes/aot_oracle.c` and starts with the first
frame of the beam frame driver (`beam_frame_driver.c`), which new ports use.
The interpreter bridge only carries two hook pointers and the state it keeps
for the oracle, so tests that link the bridge alone are unaffected.

## Per call

At each interpreter-to-compiled call (the paired bounce), the oracle:

1. keeps the whole machine: devices, CPU, clocks and the bridge's control state;
2. runs the call in the interpreter alone, to its return, and records the exit;
3. restores the machine and runs the compiled body, also to its return, and
   records that exit;
4. restores the machine again and compares the two exits;
5. lets the real call run as usual.

Both speculative runs have no H/V IRQ unwind. The compiled run has a budget of
four frames, and the interpreted run is bounded by the interpreter's step cap.

The comparison covers:

- the registers: A, X, Y, S, D and DB;
- P, rebuilt from the flag mirrors that compiled code keeps current;
- the M/X/E widths;
- WRAM, apart from the dead stack under the exit S;
- VRAM, CGRAM and OAM.

Each variant (entry PC, E, M, X) is checked on its first
`SNESRECOMP_ORACLE_CALLS` calls (default 4), and not after a failure.

| Variable | Default | Meaning |
| --- | --- | --- |
| `SNESRECOMP_ORACLE` | off | `1` turns per-call checking on |
| `SNESRECOMP_ORACLE_CALLS` | 4 | calls checked per variant |
| `SNESRECOMP_ORACLE_OUT` | `oracle.csv` | the results file |

Results go to the CSV, with columns `frame,target_pc24,entry_emx,result,detail`:

- **`pass`:** the exits match.
- **`fail`:** they differ. The detail names the first difference, for example
  `exit width: compiled E0M0X0, interpreted E0M1X0`, or
  `WRAM: 3 bytes differ, first $7E:0042 ...`.
- **`unjudged`:** the compiled run did not return normally, or the interpreter
  bailed. A call that waits for an interrupt (a frame wait, and every routine
  that calls one) cannot return here, because interrupts are taken between
  frame slices, never inside a call. Use the per-frame mode for those.
- **`uncovered`:** a compiled entry never called in the run. Uncovered entries
  are listed at exit; they are never counted as passing.

A summary goes to stderr at exit:
`[oracle] calls checked=… passed=… failed=… unjudged=…; variants=… failing=…; compiled entries=… uncovered=…`.

A call nested inside a checked call is not checked separately.

## Per frame

Before each frame the machine is kept. Then:

1. The frame runs with every call interpreted, including resumes into paused
   compiled bodies. Its result is recorded.
2. The machine is restored, and the frame runs for real.

The two results are compared: WRAM, VRAM, CGRAM, OAM and the whole serialized
machine (CPU and I/O registers, APU, DMA, cartridge). The S-DSP output ring is
skipped, because the audio thread drains it on its own schedule.

Each differing frame is classified:

- **`frame_diff` (a failure):** both runs ended the frame at the same
  instruction, but the machine differs. That's a code generation difference.
- **`timing`:** the compiled run ended the frame at a different instruction and
  clock. This happens when a compiled body doesn't poll the frame deadline after
  every instruction (the aggregate-block overshoot in
  [REGION_PACED_TIMING.md](REGION_PACED_TIMING.md)). Everything else in that
  frame follows from it, so it is reported apart from failures.
- **`hang` (a failure):** the compiled run hung (the watchdog fired) in a frame
  the interpreter finished. The report names the innermost compiled function
  and the compiled variants the frame entered, just before the watchdog's
  `longjmp` abandons the frame.
- **`note`:** a register-only difference at the frame boundary, while memory
  and the machine agree. Compiled code can leave a frame through a deadline
  unwind with a different register snapshot and still continue identically.

For the first `SNESRECOMP_ORACLE_FRAMES_BISECT` differing frames (default 3),
the frame is rerun once for each compiled variant it entered, with that variant
kept interpreted. The variant whose exclusion makes the frame match the
interpreted run is reported, as `fail` or `timing_cause`.

| Variable | Default | Meaning |
| --- | --- | --- |
| `SNESRECOMP_ORACLE_FRAMES` | off | `1` turns per-frame checking on (and per-call checking off) |
| `SNESRECOMP_ORACLE_FRAMES_BISECT` | 3 | differing frames to search for the variant responsible |
| `SNESRECOMP_ORACLE_OUT` | `oracle.csv` | the results file |

The summary on stderr reads `[oracle] frames checked=… differing=… timing=…`.

Host hooks that count guest reads across a frame see each frame twice in this
mode, so they must be off. An example is a poll-synced input feeder.

## Which games it can check, and what to expect

This is the default tool for finding wrong compiled code. It needs a game that
runs on the beam frame driver; a title with its own frame loop reports nothing.

Reports on a clean build that are not a wrong body:

- **Code replaced on purpose.** A body behind `hle_func` or `hle_spc_upload`
  does the same job without the original's exit registers. It and its callers
  are listed as `fail`.
- **Jump-table helpers, only the unusual ones.** A compiled jump-table call
  (`JSL ExecutePtr` and similar) runs the helper's own instructions, so it
  leaves the same A, Y, flags and scratch bytes. A helper that is not
  straight-line code is not run, and its callers may be reported. So may every
  caller in code generated before 2026-12-26.

Per frame, compiled code must keep instruction-exact time (instruction blocks
and region pacing). With ordinary blocks most frames differ in APU state or stop
a few clocks apart, which hides real failures. Use the per-call mode there.

## Checked on Final Fantasy Mystic Quest

The port uses instruction blocks and region pacing.

- **Clean build, per call** (bridged in at movie frame 40,000, 300 frames):
  - 674 calls checked: 422 passed, 0 failed, 252 unjudged (interrupt waits).
  - The run's state matched bsnes v115 exactly as it does without the oracle.
- **Deliberately broken body:**
  - One compiled function was edited to corrupt Y.
  - The oracle failed it on its first call:
    `$00:B21D E0M0X0: A/X/Y: compiled …/019A, interpreted …/009A`.
  - The game itself ran on unaffected, because nothing read Y afterwards.
- **A mis-declared exit width:**
  - The game's `exit_mx_variant 009BC4 0 0 0 0` directive mis-compiles code
    around its IRQ frame wait, `$0C:8000`. The game then reaches a BRK at
    `$00:930D` after Start on the title.
  - Per call, that code is unjudged: it only returns after an interrupt.
  - Per frame, from power-on with the TAS input, it is flagged:
    `frame 457: compiled code hung (watchdog) in ffmq_wait_frame_M1X1; the
    interpreted frame finished. Compiled variants entered this frame:
    0C8000:E0M1X1`.
- **Clean build, per frame** (3,000 frames from power-on):
  - 0 failures.
  - 72 timing frames, traced to `$00:8DDF` and `$00:9891`, which end frames
    past the deadline.
  - The run took about 70 seconds.

## Checked on Super Mario World and A Link to the Past

Both were moved to the beam frame driver for this test and use ordinary blocks.

- **Clean, per call:** only sound-upload loops were reported (six variants in
  Super Mario World, one in A Link to the Past). Before jump-table helpers ran
  at the call site, four and three jump-table callers were reported as well.
- **Deliberately broken body:** one bit flipped in the X that Super Mario
  World's `HexToDec` (`$00:9045`) returns. The oracle named that routine and its
  caller `$00:8E1A` on their first calls. Nothing else changed in the report,
  and the pictures looked the same.
- **Per frame:** not usable on these builds, for the reason given above.
