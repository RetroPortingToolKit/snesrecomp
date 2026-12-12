# Native Pace: opt-in lag-frame removal

A lag frame happens when a game's main loop has not finished its frame's work
by V=225. The NMI lands in the middle of the work, the game skips a logical
step, and the player sees a slowdown. Native Pace removes that, as a
deliberate enhancement: when the field reaches the end of its last visible
line (256 master clocks before V=225) and the main loop is still running, the
beam frame driver *holds* the clock there. The CPU keeps running, but the
time it spends past that point is not counted, so the beam, PPU, HDMA, raster
IRQs and the SPC never see it. When the main loop reaches its wait, the field
ends and the NMI fires right after the wait, as if the work had fit.

Default: off. Off, nothing the driver does changes. The six-title harness
(CT, KSS, MMX, SMK, SMW, FFMQ, 3,000 frames each) is identical to the base
build in every frame's WRAM and in the end dump.

## Options

| Setting | Effect |
|---|---|
| `SNESRECOMP_NATIVE_PACE=1` / `=0` | On / off. Overrides the host either way, also during a replay. |
| `snes_beam_frame_driver_set_native_pace(bool)` | The host's or port's setting, used when the variable is unset. |
| `snes_beam_frame_driver_set_native_pace_replay(bool)` | An input replay runs: the host setting yields (the desktop host sets this for `--input-script` and replay sessions). |
| `SNESRECOMP_NATIVE_PACE_CAP=<lines>` | The most lines one hold may run (default 262, one field). |
| `SNESRECOMP_NATIVE_PACE_STAT=1` | A stderr line per 60 fields: fields held (ended by idle poll, WAI, port signal, cap), lines not counted, holds whose wait came before V=225 anyway, holds too late to start, and a total at exit. |
| `SNESRECOMP_LAGSTAT=1` (or a file path) | Measurement only, works with or without Native Pace: per 60 fields, how many ended with the main loop still busy, how many of those with NMI on, and the PCs. |

API in `runner/src/beam_frame_driver.h`.

## How the driver knows the main loop is waiting

Any of these ends a hold:

- **WAI.**
- **A quiescent poll.** Compiled code spins a wait loop until the slice
  deadline, so "ran to the deadline" does not mean busy. While a hold may
  happen (and while `SNESRECOMP_LAGSTAT` is on), the driver samples the CPU
  registers, resume PC and a hash of WRAM at each slice boundary in the last
  three lines of the field. A state seen twice is a loop that changes
  nothing: the main loop's wait. Its PC is remembered, so a later field that
  enters the same loop late is recognised on the first sample.
- **The port's signal** (optional): `set_native_pace_wait_flag(offset, mask,
  value)` for a WRAM "frame done" byte, and/or `set_native_pace_wait_pc(lo,
  hi)` for the wait loop's address range. Use these for a wait loop that
  keeps writing (a random-number spin), which the poll test cannot see.
- **The cap.** Then the NMI lands in the work, as without Native Pace.

## Keeping held time invisible

- **Beam, PPU, HDMA, raster IRQs:** `snes_beam_hold` freezes the beam at the
  hold point; the IRQ deadline is cleared for the hold. After it, the CPU's
  clock is set back to the field end (the time past it is dropped), so the
  beam resumes exactly at V=225.
- **APU (SPC700/DSP):** the master-clock APU derives SPC time from the CPU
  clock. During a hold, `rtl_apu_hold_clock` pins that to the hold point, so a
  port access sees the SPC as it was there; after it, the CPU clock and the
  APU agree again.
- **DRAM refresh, ALU, coprocessor clocks:** the refresh watermark restarts at
  the field end; multiply/divide results settle; DSP-1/S-DD1 clocks follow
  the CPU and are clamped to the field end.
- **Save states and rewind:** a hold starts and ends inside one field, so no
  save point, rewind snapshot or run-ahead frame ever sees one in progress.

## Forced off

SA-1, Super FX and Cx4 carts (their own clocks keep running against the CPU's;
not proven safe), netplay, an armed rollback probe, the compiled-code oracle
(`SNESRECOMP_ORACLE`, `SNESRECOMP_ORACLE_FRAMES`), and the frame-quantized APU
timeline. The driver prints `[native_pace] off: <reason>` once.

## Results (3,000-frame harness runs, unpaced)

Busy field ends with NMI on (`SNESRECOMP_LAGSTAT`), off → on:

| Title | Off | On | Holds | Cap hits |
|---|---|---|---|---|
| Chrono Trigger | 33 | 11 | 94 | 5 |
| Mega Man X | 305 | 99 | 213 | 74 |
| Super Mario World | 57 | 27 | 30 | 27 |
| Kirby Super Star | 710 | 710 | forced off (SA-1) | |
| Super Mario Kart, FFMQ | 0 | 0 | 0 | 0 |

The game's own logical-frame counters advance more often: SMW `$13` stalls on
413 frames instead of 443 (a 43-frame stall at frame 150 became 21); MMX
`$0B9B` on 116 instead of 127. The remaining busy fields and the cap hits are
level and stage loads (MMX's decompressor at `$80B2xx`, SMW's at `$04DAxx`)
whose work spans several fields; each hold there runs the cap and the load
finishes in fewer fields than before.

## Caveats

- **It changes game timing on purpose.** Loads get shorter, and RNG or
  frame-counted logic that depended on lag frames behaves differently.
- **Recordings made without it do not replay with it** (and the reverse).
  That is why a replay turns the host setting off.
- **RetroAchievements hardcore** may treat it as an enhancement that is not
  allowed; leave it off there.
- A wait loop that writes WRAM is not recognised without the port's signal:
  each field then holds to the cap. Check `SNESRECOMP_NATIVE_PACE_STAT` for
  cap hits outside loads and declare a flag or PC range.
- The host does not become faster: held time is still executed, just not
  counted, so a field can cost up to cap + 1 fields of CPU work.

## Tests

`tests/frame_driver/native_pace_test.c` (in `tests/run_c_tests.sh`): off,
host-on during replay and `=0` never hold and lag every other field; on (poll,
WAI, port flag, plain driver) removes every lag NMI with the NMI on the field
grid and neither the beam nor the APU seeing a clock past the field end; a
writing wait loop without the flag holds to the cap; a 100-line cap stops
each hold and the NMI lands in the work.
