# Native Pace: opt-in lag-frame removal

A lag frame happens when a game's main loop has not finished its frame's work
by V=225: the NMI lands in the middle of it, the game skips a logical step and
the player sees a slowdown. Native Pace removes that on purpose. When a field
reaches the end of its last visible line (256 master clocks before V=225) with
the main loop still running, the beam frame driver *holds* the clock there.
The CPU runs on, but the beam, PPU, HDMA, raster IRQs and the SPC never see
that time. When the main loop reaches its wait, the field ends and the NMI
follows, as if the work had fit.

It is a gameplay mod, off by default, for titles on the beam frame driver's
exact rules. Off, nothing the driver does changes.

## Offering it in a title

Call `snes_native_pace_mod_register()` (`runner/src/native_pace_mod.h`) before
`snesrecomp_desktop_main()` and add this package to the title's mod catalog:

```toml
format_version = 1
id = "snes.enhancement.native-pace"
version = "1.0.0"
name = "Native Pace"
author = "rages4calm, snesrecomp"
description = "Removes slowdown the original console had when a frame's work did not fit."
license = "PolyForm-Noncommercial-1.0.0"
resolver = "declarative"
save_compatibility = "shared"

[[target]]
game_id = "<game id>"
rom_sha256 = "<retail image>"

[[feature]]
id = "native_pace"
name = "Native Pace"
description = "Fewer lag frames. Changes game timing: loads get shorter."
group = "Gameplay"
default_enabled = false

[[option]]
feature = "native_pace"
id = "limit_lines"
label = "Longest wait per frame (lines)"
type = "integer"
default = 262
min = 20
max = 1048
step = 1

[[plugin]]
feature = "native_pace"
id = "snes.enhancement.native-pace"
```

At exit the mod prints how many fields were held, how many ran to the limit
and how many lines were not counted.

## How the driver knows the main loop is waiting

- **WAI**, or a poll the interpreter reports as quiescent.
- **A repeated state.** Compiled code spins a wait loop to the slice deadline,
  so running into a deadline does not mean busy. The driver samples registers,
  resume PC and a hash of WRAM at each slice end in the field's last three
  lines and after each step of a hold; a state seen twice in one field is a
  loop that changes nothing.
- **The limit** (`limit_lines`, 262 = one field). Then the NMI lands in the
  work, as without the mod. A wait loop that writes WRAM (a random-number
  spin) is not recognised and runs to it in every field: check the report at
  exit before offering the mod in a title.

## Keeping held time invisible

- Beam, PPU, HDMA, raster IRQs: `snes_beam_hold`, and no IRQ deadline. After
  the hold the CPU's clock goes back to the field end.
- SPC: `rtl_apu_hold_clock` pins the time of every port access to the hold
  point.
- DRAM refresh restarts at the field end; DSP-1 and S-DD1 follow the CPU.
- A hold starts and ends inside one field, so no save state, rewind snapshot
  or run-ahead frame sees one in progress, and nothing is kept between fields.

Forced off, with one `[native_pace] off: <reason>` line: SA-1, Super FX and
Cx4 carts (their own clocks keep running), netplay, an armed rollback probe
and the frame-quantized APU.

## Caveats

- It changes game timing: random numbers and frame-counted logic that depended
  on lag frames behave differently. Gameplay recordings name the active mods
  and their options, and play back only under the same set.
- The host does not get faster: held time is still executed, so a field can
  cost up to the limit plus one field of CPU work.

Test: `tests/frame_driver/native_pace_test.c`.
