# SPC700 sound-driver recompiler

An opt-in, exact execution optimization for the audio CPU. A title's sound
driver is captured from ARAM, translated to C at build time, and run instead
of the interpreter while ARAM still holds the bytes it was compiled from. The
interpreter in `runner/src/snes/spc.c` stays the reference and the fallback;
a build without the option is unchanged.

Status: measured on six titles, identical output, 2-5% less main-thread CPU.
Not enabled by any port.

## Why (the gate)

Before building it, host CPU was split by sampling the main thread (~1 kHz,
line tables, 4 runs x 3,000 frames per title, unpaced, SDL dummy drivers,
share of samples outside OS waits). "SPC exec" is fetch/decode/ALU plus the
SPC bus paths; "probe" is the port-access dry run (`spc_probePortCycle`),
undercounted because it shares the decoder.

| Title | SPC exec | + probe | DSP synthesis | APU catch-up/timers |
|---|---|---|---|---|
| Chrono Trigger | 6.4% | 1.1% | 4.6% | 5.4% |
| Kirby Super Star | 2.7% | 0.4% | 2.0% | 1.9% |
| Mega Man X | 6.8% | 1.1% | 5.4% | 4.8% |
| Super Mario Kart | 5.6% | 0.7% | 4.4% | 3.1% |
| Super Mario World | 7.4% | 1.0% | 6.1% | 5.0% |
| FF Mystic Quest | 4.8% | 0.6% | 3.7% | 2.7% |

Four titles were over the 5% threshold set for going ahead. The SPC and DSP
run on the main thread (master-clock sync); the audio thread only resamples.

## How it works

- **Capture.** On a build with `-DSNESRECOMP_SPC_RECOMP=ON`, setting
  `SNESRECOMP_SPC_CAPTURE=<dir>` records, for every ARAM address, whether the
  interpreter executed an instruction there and the last opcode it ran there.
  At exit it writes `spccap-<hash>.bin` (ARAM, executed flags, opcodes).
  Compiled code is off during a capture.
- **Compile.** `tools/spcrecomp/spcrecomp.py` turns captures into one C file:
  a `switch (pc)` with one case per executed address whose opcode still
  matches. No speculative static walk, so data is never compiled as code.
  Instructions whose bytes lie in `$00F0-$00FF` or at/above `$FFC0` (I/O and
  IPL ROM) are left to the interpreter. Cycle totals and the cycle of every
  bus access are parsed from the interpreter's own tables in `spc.c`
  (`cyclesPerOpcode`, `kAccessCycle`, `kAccessRow`).
- **Run.** Each case first compares the instruction's 1-3 bytes in ARAM with
  the compiled bytes (one 4-byte load and mask) before any side effect. On a
  mismatch it returns 0 and the interpreter runs the instruction. So uploads,
  self-modifying code, echo-buffer writes over code and savestates need no
  invalidation hooks; several drivers (or versions) merge into one switch.
- **Same bus, same timing.** Plain RAM accesses go straight to ARAM. Any
  access to the I/O page or IPL ROM goes through `apu_cpuRead`/`apu_cpuWrite`
  with `accessCycle` set exactly as the interpreter sets it, so timers, the
  CPU port queue, DSP register access and `$F1` behave the same; once an
  instruction touches I/O, its later accesses take the full path too. On exit
  the `Spc` state (pc, opPc, op, busIdx, accessCycle, cycles) is what the
  interpreter leaves.
- **Port probe.** A compiled probe answers `spc_probePortCycle` from
  registers. Where the port cycle depends on memory (indirect pointer modes)
  it answers "unknown" and the interpreter's dry run is used.
- The compiled path is skipped while the per-clock reference DSP
  (`dsp_usesClock()`) or SPC tracing is on.

## Usage

```
# 1. Capture-capable build, then capture (any workload that plays the music you care about)
cmake ... -DSNESRECOMP_SPC_RECOMP=ON
SNESRECOMP_SPC_CAPTURE=caps/ SDL_VIDEODRIVER=dummy SDL_AUDIODRIVER=dummy \
  Game.exe --rom game.sfc --input-script input.txt --exit-at-frame 3000 --unpaced
# 2. Compile one or more captures
python tools/spcrecomp/spcrecomp.py caps/spccap-*.bin -o spc_driver.c
# 3. Build with the driver
cmake ... -DSNESRECOMP_SPC_RECOMP=ON -DSNESRECOMP_SPC_RECOMP_SOURCE=/abs/path/spc_driver.c
```

Options:

| Option | Effect |
|---|---|
| CMake `SNESRECOMP_SPC_RECOMP` (default OFF) | Builds the runtime. OFF compiles every hook out of `spc.c`. |
| CMake `SNESRECOMP_SPC_RECOMP_SOURCE` | Generated driver C. Empty: capture-only build. |
| `SNESRECOMP_SPC_RECOMP=0` | Runtime off: interpreter only, same exe. Default on when a driver is linked. |
| `SNESRECOMP_SPC_CAPTURE=<dir>` | Write a capture at exit; turns compiled code off. |

At exit the runtime prints one JSON line, `{"snesrecomp_spc_recomp":{...}}`,
with the number of compiled instructions and probes, probe fallbacks and
whether a capture was taken. `snesrecomp_processor_work_detail` keeps counting
the instructions the interpreter still ran.

## Validation

- **Differential fuzzer** `fuzz/spcfuzz/`: one random instruction at a time
  (registers, flags, ARAM with I/O-page-biased pointers, timers, a port queue
  with targets inside the instruction, IPL ROM on/off, DSP address), compiled
  vs `spc.c`: cycles, `Spc` fields, ARAM, timers/ports, port queue, DSP state,
  and the ordered log of writes and non-plain reads with their cycles. Also
  compares the port probe.
  `python fuzz/spcfuzz/run.py --quick` (4,096 cases, 16 per opcode),
  `--full` (51,200), `--seed N --count N`, `--case N`, `--opt=-O2`.
  Results: 0 mismatches at 51,200 cases (seed 1) and 20,000 at `-O2`
  (seed 99). Mutation checks (one access cycle +1, a probe condition dropped,
  an ADC flag inverted, a dummy read removed) were each caught.
- **Unit test** `tests/spc/spc_recomp_test.c` (in `tests/run_c_tests.sh`, no
  ROM): a test program and its translation (`make_spc_recomp_test.py`
  regenerates `spc_recomp_test_gen.c`) run in two APUs, interpreter vs
  compiled, through `apu_runThroughCycle` with CPU port writes on exact
  cycles; the whole APU/SPC/DSP state must match after every slice. The
  program rewrites one of its own operands, so the byte-check fallback is
  exercised. `tests/test_spc_recomp.py` runs the fuzzer's quick tier and
  checks the generated driver is current.
- **Whole titles** (3,000 frames, generic input script, unpaced, each title
  built with its own captured driver): WRAM every frame, the end-of-run state
  dump and the captured WAV are byte-identical between cced3313, the same
  exe with `SNESRECOMP_SPC_RECOMP=0`, and with it on. Compiled share of SPC
  instructions: CT 98.8%, KSS 99.8%, MMX 95.2%, SMK 96.9%, SMW 99.4%,
  FFMQ 99.1%. (The WAV comes from capture mode, which needs a GL window:
  those runs use a hidden window with the real video driver and the dummy
  audio driver.)
- **Default off:** `spc.c` compiled without the option produces the same
  machine code as at cced3313.

## Measured gain

Main-thread CPU for 3,000 frames, same exe on vs off, interleaved, paired
per round (desktop, 20 cores, other jobs running; noise is a few percent):

| Title | Paired median | Rounds faster |
|---|---|---|
| CT | -2.3% / -3.4% | 5/6, 6/8 |
| KSS | -2.4% | 6/6 |
| MMX | -4.5% | 5/6 |
| SMK | -1.9% / -3.0% | 5/6, 6/8 |
| SMW | -5.0% | 5/6 |
| FFMQ | -2.5% / -3.6% | 5/6, 8/8 |

Roughly the decode share of SPC execution. DSP synthesis and APU catch-up are
untouched and now cost more than SPC execution. Cost: 0.6-1.1 MB of generated
C per driver, +0.1-0.25 MB exe.

## Limits

- Only code the interpreter ran during the capture is compiled; anything else
  (other songs' code paths, sound effects not triggered) is interpreted. Use
  several captures for coverage.
- A driver that is uploaded at a different address, or patched, falls back
  per instruction; nothing breaks, it just runs interpreted.
- One instruction per dispatch (no block chaining), so the remaining cost is
  the per-instruction switch plus the byte check. Chaining straight-line code
  would need the port-hold and timer catch-up checks between instructions.
- Not measured on mobile or the original Xbox.
- The generated file is per title and built by the port; nothing is
  committed for any retail driver.
