# Per-function differential tester (funcdiff)

`SNESRECOMP_FUNCDIFF` calls one compiled function many times with seeded random
inputs, once through its compiled body and once with every instruction
interpreted, from identical copies of one machine, and compares how each call
leaves the machine. It finds recompiler and interpreter disagreements in a
single routine, with a seed and trial number that reproduce each one.

It complements the other differential tools:

| Tool | Unit | Inputs |
| --- | --- | --- |
| [INSN_FUZZ.md](INSN_FUZZ.md) | one instruction | random, no ROM |
| funcdiff (this page) | one function, called from a real machine | random registers, flags and WRAM ranges |
| [ORACLE.md](ORACLE.md) | every call, or every frame, of a run | whatever the game does |

## Running it

The port must be built from this engine (any build directory works; the code is
in every build and costs one predictable branch per frame and per bus access
outside WRAM while off). Run it headless and unpaced, as for any gate
([HEADLESS_GATES.md](HEADLESS_GATES.md)):

```text
python tools/funcdiff/funcdiff.py --exe build/SupermarioworldSNESRecomp.exe \
    --rom "Super Mario World (USA).sfc" --data-dir cfg/smw \
    --input-script generic_input.txt --frame 2000 \
    --trials 400 --seed 1 --db pb --ram 7E0000:7E00FF --ram 7E1400:7E1FFF \
    01ACF9 00B888 019140
```

The wrapper starts one process per address, `--jobs` at a time (default: one
per physical core), each with `SDL_VIDEODRIVER=dummy`, `--unpaced`,
`--no-launcher` and its own copy of `--data-dir`. It prints the `[funcdiff]`
lines and keeps `OUT/<addr>/log.txt` and `OUT/<addr>/trials.csv` (`--out`).
Exit status: 0 no failing trial, 1 a failing trial or an untestable target, 2 a
setup error. Sixteen targets of 400 trials took two minutes on SMW.

Rerun one trial, with the same seed and options, to look at it:

```text
python tools/funcdiff/funcdiff.py ... --seed 1 --trial 75 01802A
```

Every reported trial prints its rerun line.

### Without the wrapper

The same options are environment variables of the port binary:

| Variable | Meaning (default) |
| --- | --- |
| `SNESRECOMP_FUNCDIFF` | targets, hex, comma separated (`01ACF9,00B888`; `01:ACF9` also works) |
| `SNESRECOMP_FUNCDIFF_FRAME` | frame boundary of this process to stop at (1, the first, right after `--load-state`) |
| `SNESRECOMP_FUNCDIFF_TRIALS` / `_SEED` / `_TRIAL` | trials per target (100), seed (1), one trial only |
| `SNESRECOMP_FUNCDIFF_RAM` | WRAM ranges to randomise, `LO:HI` inclusive, comma separated, in `$7E`/`$7F` |
| `SNESRECOMP_FUNCDIFF_MX` | variants to test (`M1X1,M0X0`; default every compiled one) |
| `SNESRECOMP_FUNCDIFF_DB` / `_DP` | `keep` (the machine's), `pb` (DB = the target's bank), `random`, or hex |
| `SNESRECOMP_FUNCDIFF_FLAGS` | P bits to randomise, letters of `NVMXDIZC` (`NVZC`; empty for none). M and X always follow the variant |
| `SNESRECOMP_FUNCDIFF_CALL` | `jsr`, `jsl`, or `auto` (probe: the interpreted run's exit S tells RTS from RTL) |
| `SNESRECOMP_FUNCDIFF_RET` | return address pushed, 24-bit hex (the target's bank : `$8000`) |
| `SNESRECOMP_FUNCDIFF_S` | S at the call, hex (the machine's; `$1FFF` if the machine's is outside `$0100-$1FFF`) |
| `SNESRECOMP_FUNCDIFF_LEAD` | `interp` (default): the frames before the test run with every call interpreted, so the starting machine is the reference's; `native` runs them as built |
| `SNESRECOMP_FUNCDIFF_WRAM` | a 128 KiB WRAM dump laid over the machine before the trials |
| `SNESRECOMP_FUNCDIFF_BUDGET` | guest-scope checkpoints per run (compiled blocks plus interpreted instructions; 5,000,000, about 80 frames of guest code) |
| `SNESRECOMP_FUNCDIFF_FRAMES` | the compiled side's clock deadline, in frames of master clock (60) |
| `SNESRECOMP_FUNCDIFF_LOCALISE` | failing trials per target to localise (1; 0 is off) |
| `SNESRECOMP_FUNCDIFF_MAX_PRINT` / `_OUT` | report lines per target (10), CSV path |

The process runs every trial at that frame boundary, prints the report and
exits; nothing of the trials reaches the game, SRAM or the settings.

## What a trial does

1. The inputs come from a hash of (seed, target, trial): the M/X variant (one
   of the compiled ones), A, X and Y (16-bit, with a quarter of draws from
   edge values such as `$0000`, `$7FFF`, `$8000`, `$FFFF`; with X=1 the high
   bytes of X and Y are zero), the requested P bits, DB and D, and every byte
   of the `--ram` ranges. A trial is reproducible from its number alone.
2. From the kept machine, the inputs are applied, PB is the target's bank and a
   JSR or JSL return frame is pushed.
3. The interpreted side runs `interp816` from the target until the frame
   returns. No call bounces into compiled code; `hle_func` PCs run their ROM
   bytes.
4. The machine is restored and the compiled side calls the target's compiled
   body through the paired-call ABI, as the bridge does. A compiled RTL that
   returns to its host caller leaves PB to that caller (the JSL envelope and
   the bridge both set it to the return bank), so after a JSL frame that was
   popped whole the tester does the same.
5. Each side runs inside a budgeted guest scope (`RtlGuestScopeRun`): a run
   that does not return is stopped and reported, and the machine is restored
   either way.

Trial 0 (and any `--trial`) runs the interpreted side twice. If the two runs
differ, the kept machine does not determine the call (some state escapes the
copy) and the target's results are flagged as untrustworthy.

## What is compared, and the classes

In this order; the first difference is reported:

| Class | Fails | Meaning |
| --- | --- | --- |
| `unisolated` | no | the call wrote MSU-1 (`$2000-$2007`), whose files the copy cannot restore. Not compared |
| `hung_interp`, `hung_compiled` | yes | one side did not return within the budget |
| `hung_both` | no | neither returned: the inputs make the routine spin (a property of the code) |
| `no_return` | no | a side yielded or bailed out of the call (scheduler yield, unwind) |
| `FAIL` | yes | exit registers (A X Y S D DB PB P, E, the widths), WRAM, VRAM, CGRAM, OAM, or the ordered list of bus writes outside WRAM differ |
| `open_bus` | no | they differ, and the first read that returned different values at the same address was open bus (below) |
| `hw_timing` | no | they differ, and a side read a register whose value depends on time (H/V counters and latches, `$4210-$4212`, APU ports, coprocessor windows) |
| `pass_dead_stack` | no | only bytes under the exit S (within `$200`) differ: scratch left on a dead stack |
| `machine_only` | no | everything above agrees, but the serialized machine (CPU, PPU, APU, DMA registers) does not. Usually cycle counters: compiled code charges time per block |
| `pass` | no | identical |

Reads and writes outside WRAM are recorded through `g_cpu_bus_observer`
(`cpu_state.h`), which also sees unmapped cartridge windows. Writes are compared
in order (address and value); reads explain a difference rather than make one.

The summary line per target also gives how many returned trials took a
different number of master clocks, and the mean difference.

### Localising a FAIL

For the first failing trial of each target (`--localise N` for more), the
trial is rerun with the target interpreted and exactly one compiled callee
allowed to run compiled (`interp_bridge_oracle_allow`), for every compiled
callee the interpreted run reached. The line names the callees that reproduce
the difference alone, in call order; if none does, the difference is in the
target's own compiled body.

## Limits

- **RTS and RTL routines only.** An interrupt handler ends in RTI and pops a
  frame the tester did not push; a routine that pulls its caller's return
  address (a jump-table dispatcher) leaves through a frame of its own making.
  Both show as `hung_*`, `no_return` or a P/S difference on every trial.
- **The target must be a compiled entry in this port.** LLE-first ports compile
  a handful of entries; seed and regenerate one first
  ([COMPILE_LIST_SEEDING.md](COMPILE_LIST_SEEDING.md)). An address with no
  compiled variant is reported with the nearest entries.
- **Random inputs reach states the game never makes.** A sprite routine with
  X = `$C3` indexes past its tables; a decompressor with a random pointer reads
  hardware registers. Constrain with `--mx`, `--db`, `--ram` and a start frame
  where the routine runs, or read the class before the detail.
- **Open bus.** Compiled code fetches no instructions, so its data bus holds
  the last data byte where the interpreter's holds the last operand byte.
  Unmapped reads therefore differ. This is a real accuracy difference of the
  compiled tier, not modelled; it is classed `open_bus` so it does not hide
  others.
- **Time.** The compiled side charges clocks per block, so code that reads the
  beam position, the APU ports or the NMI/IRQ flags can legitimately take a
  different path (`hw_timing`).
- **One frame boundary.** The machine is kept between frames, outside any
  interrupt or guest call (the guest scope refuses to nest; if it is refused
  the tester says so and runs bounded by the clock deadline and the
  interpreter's step cap only).

## HLE helpers and LLE references

An `hle_func` target ([HLE_FUNC.md](HLE_FUNC.md)) is compared helper against
ROM bytes without options: the compiled side dispatches to the helper, and the
interpreted side runs the ROM bytes. None of the ports used below declares one,
so this path is untested on a real title.

DSP-1 HLE and LLE are a build-time choice ([DSP1_IMPLEMENTATIONS.md](DSP1_IMPLEMENTATIONS.md));
both sides of a trial run in one binary and therefore one implementation, so
funcdiff cannot compare them. Use the DSP-1 tests named there, or run funcdiff
in each build and compare the CSVs of trials that touch the DSP-1 window.

## The ROM-free test

`tests/test_funcdiff.py` (a few seconds) recompiles four synthetic routines with
the real v2 emitter (`tests/funcdiff/synth.py`) and runs them through
`funcdiff_core.c` against `interp816` on a flat bus (`tests/funcdiff/harness.c`):
two correct routines pass every trial, a routine that spins on a quarter of its
inputs is stopped and classed `hung_both`, a routine whose interpreter image
differs by one byte fails and its `--trial` rerun reproduces the same first
difference, and a self-test covers input generation, option parsing and every
class.
