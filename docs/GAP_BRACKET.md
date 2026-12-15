# Gap bracket: how much of a game is native

The execution counters ([EXECUTION_COUNTERS.md](EXECUTION_COUNTERS.md)) say
how much *time* one run spent in compiled code. They cannot say how much of
the game's *code* is native, or how much is left, because nothing counted the
code. The gap bracket adds that count, and splits the interpreter's runtime
work by why it was not native.

## The numbers

All counts are **instruction locations**: physical ROM bytes where an
instruction starts, with bank mirrors folded together. Code with no ROM home
(RAM routines) is keyed by its 24-bit PC and reported separately.

| Number | What it counts | Source |
|---|---|---|
| Floor | Locations compiled to native code: every instruction of every `aot_eligible` variant | The analyzer, `--native-coverage` |
| Known gap | Locations proven to be code but not native: decoded only in `lle_only` variants, or executed by the interpreter and never decoded | The analyzer, plus Coverage Capture |
| Misses | The interpreter's runtime work, in instructions and cycles, split by cause | Coverage Capture |

**Native share of known code = floor / (floor + known gap).** The known gap
only grows with evidence, so this share is an *upper bound*: every new
capture can only lower it toward the truth. A game is fully bracketed when
further play stops adding never-decoded locations.

**Native share of time** comes from the runtime's own exit line, summed over
the given sessions, and is printed twice: as is, and with interpreted wait
loops removed. Waits in compiled code cannot be separated and still count as
native.

## Causes of interpreted work

| Cause | Meaning | Lever |
|---|---|---|
| wait loop | A wait loop from the idle-loop table (`recompiler/v2/idle_loops.py`): the CPU is waiting, not working | Idle fast-forward ([IDLE_POLL.md](IDLE_POLL.md)) |
| never decoded | Code no analysis root reaches | New roots: dispatch tables, cfg, captured entries ([COVERAGE_FEEDBACK.md](COVERAGE_FEEDBACK.md)) |
| decoded, LLE-only | A variant was decoded but refused; the report names the blocker (`unproven_callee_exit`, `structural_poison`, ...) and the variant | Exit proofs ([NATIVE_EXIT_PROOF_TRIAGE.md](NATIVE_EXIT_PROOF_TRIAGE.md)) |
| compiled at this width, not re-entered | A compiled variant covers this location at this width, but the interpreter was already running and never transferred back | Compiled resume (`aot_resume`), so a frame that yielded at a slice end continues compiled; the late-NMI event stop ([FRAME_MODEL_HOSTS.md](FRAME_MODEL_HOSTS.md)), so vblank is not run one instruction per slice |
| compiled only at another width | Compiled, but not at the width the interpreter ran it | More width variants |

`decode conflicts` lists runtime instruction starts that fall inside a
compiled instruction. Each one means the compiled decode of that region
disagrees with what the game executes (a width guess, an undeclared inline
argument after `COP`/`JSR`); check those regions before trusting them.

## Workflow

1. Generate with coverage. The generated tree is byte-identical with or
   without the flag; only the extra file is written:

   ```sh
   sh tools/regen.sh --native-coverage build/native_coverage.json
   ```

   `snesrecomp_cli.py generate`, `regen_project.py`, `v2_emit.py` and
   `v2_analyze.build_manifest_native` accept the same option. A reused cached tree is re-analyzed so the file
   always matches it.

2. Play with Coverage Capture on and keep stderr (the exit line):

   ```sh
   SNESRECOMP_TIER2_CAPTURE=1 SNESRECOMP_TIER2_MANIFEST=run1.json \
       ./Game --rom game.sfc 2> run1.log
   ```

3. Report:

   ```sh
   python tools/gap_bracket.py --rom game.sfc \
       --coverage build/native_coverage.json \
       --manifest src/gen/program_manifest.json \
       --capture run1.json --execution-log run1.log \
       --json bracket.json
   ```

   `--capture` and `--execution-log` repeat for several sessions. Without
   them the report is the static half (floor and decoded LLE code). With
   `--manifest`, coverage from a different analysis is refused (exit 2); a
   capture from a different ROM is refused. `--json` writes the full report
   with every known-gap location and the hottest gap regions.

## Limits

- S-CPU only. SA-1 interpreted work is totalled but not bracketed.
- HLE bodies are not counted in the floor.
- "Decoded, LLE-only" is everything a refused variant decoded. A variant
  refused for `structural_poison` may have run into data, so that blocker's
  share of the known gap can include non-code bytes; the report lists it
  separately.
- A capture's cost table is bounded; dropped samples are warned about and
  undercount the misses.
- An instruction compiled code hands back to the interpreter (an MMIO
  access, `MMIO remains authoritative LLE` in the generated code) counts as
  "compiled at this width, not re-entered", and so does the rest of its
  frame, which compiled resume does not take back. On FFMQ with compiled
  resume and the late-NMI event stop, that was most of what remained in
  this cause, led by an APU upload loop. Resuming right after each
  hand-back moved 40% of it to compiled code, but cost 4-5% more host
  time, so it was not kept.
- The floor is what the analyzer decoded for compiled variants. On Illusion
  of Gaia, 7 of 13,018 floor locations (0.05%) sit inside instructions the
  game was recorded executing, i.e. decoded at a width or alignment the game
  never uses there.

## Example (FFMQ, 2026-12-06)

Three 3,000-frame sessions from save points, fork build without idle
fast-forward:

```
floor (compiled):             26,836 instruction locations
known gap (code, not native): 10,023  (6,109 decoded LLE-only, 3,914 never decoded)
native share of known code:   72.81%
interpreted cycles:  75.90% wait loops
                     18.65% compiled at this width, not re-entered
                      3.39% never decoded
                      2.05% decoded, LLE-only (98% unproven_callee_exit)
native share of time: 3.56%, 13.27% without interpreted waits
```

Most interpreted time was waiting. Of the interpreted work, three quarters
ran through code that already had a compiled copy at the same width. That
build had compiled resume off, and the exact beam driver ended every slice
at each line's refresh point, so a compiled frame that yielded there finished
interpreted. In vblank with NMI off, it ran one instruction per slice. In two
of the sessions, compiled resume and the late-NMI event stop together raised
the native share of time from 3.5% to 68% (82% without interpreted waits),
with WRAM identical every frame.
