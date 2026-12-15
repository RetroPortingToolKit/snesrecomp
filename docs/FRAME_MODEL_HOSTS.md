# Frame-Model Hosts

This note is for hosts that drive game time with their own frame or scanline
loop and call `interp_bridge_run_loop()` or related bridge entry points
directly. Hosts that use `RtlRunFrame()` normally inherit the framework's timing
contracts and do not need this integration layer.

## Beam Ownership

Use one beam owner. The framework updates `snes->hPos` and `snes->vPos` from
`snes_sync_master_clock()` while interpreted code runs, so a host that also
advances an independent beam can split a frame between two clocks. Device work
derived from only the host-side clock can then miss edges that the bridge-side
clock crossed.

`interp_bridge_run_loop()` and related LLE bridge entry points are therefore not
"CPU only" helpers. While they execute guest instructions, they also advance the
shared `Snes` beam to the interpreted CPU master clock. Prefer scheduling host
device work from that shared `Snes` beam state, or keep a single explicit
host-owned beam and audit every framework edge that must be called manually.

Frame-model hosts that own HBlank/VBlank edges are responsible for hardware
work normally driven by the framework timeline, including:

- `ppu_checkOverscan()` and `ppu_handleVblank()` at VBlank entry.
- NMI and automatic joypad-poll handling at the documented hardware edge.
- `dma_initHdma(snes->dma)` on frame wrap and `dma_doHdma(snes->dma)` once per
  visible HBlank when using LLE HDMA.
- APU catch-up at a cadence that does not depend on one frame-sized catch-up
  call.

Choose one owner for the read-clear `$4210.7` (RDNMI) edge as well. Beam-owned
hosts keep the default `snes_set_rdnmi_beam_enabled(true)`. A custom frame host
that supplies its own `snes->inNmi` pulse selects
`snes_set_rdnmi_beam_enabled(false)` during setup. Otherwise a guest can consume
the manual pulse, then observe a second beam-latched edge before the next
host frame refreshes input. Manual hosts must supply their edge independently
of NMITIMEN; that register controls interrupt delivery, not RDNMI visibility.

This selects ownership rather than disabling beam progression. IRQ/HDMA,
joypad timing and raster field observers retain their existing behavior.

VRAM access restrictions use `snes_set_ppu_beam_enabled(true)` ownership,
which the shared beam driver establishes. A projected CPU/APU clock alone
does not establish a custom render-owned host's NMI/upload boundary. Such
hosts retain their existing VRAM port access until they use a beam-owned
PPU; no per-title environment setting is required.

With the master-clock APU timeline, `RtlRunFrame()` completes the elapsed
video period when a render-owned host yields early at its NMI wait. This
advances elapsed master time without inventing CPU instructions or replaying
the renderer's raster/HDMA work. Beam-owned hosts retain their existing field
clock, and a loader that takes longer than one period retains its full time.

Reading RDNMI still clears both pending fields; a stale serialized beam latch
is ignored under manual ownership. The choice is host configuration outside
guest save states: select it when setting up a host and restore the proper
policy when switching host models in the same process.

## Beam-Aligned Driver and the Raster Journal

Independently clocked native reads must not also take HVBJOY's legacy
64-master-clock polling step. The `cpu_read8_paced` / `cpu_read16_paced`
accessors establish a clocked read scope automatically; `ReadRegOpenBus`
synchronizes `$4212` to that charged master clock. A custom per-access host
using raw register dispatch can bracket the read with
`snes_set_cpu_read_clocked(snes, true)`, synchronize its beam to the charged
read clock, and restore the returned previous scope afterward. This host
scope is excluded from snapshots and does not change APU ownership.
Ordinary block-clocked raw reads retain their polling step. Selecting this
scope alone does not establish compiled/interpreted instruction-cycle parity.

`runner/src/beam_frame_driver.h` is the framework's driver for whole-program
LLE ports, and what `tools/new_project` scaffolds call. One host frame is one
PPU field, ending where the beam reaches V=225; interrupts (raster H/V matches
and a coprocessor's IRQ line) are taken in the CPU half at the beam position
they latch at; parked time runs the beam, APU and coprocessors; and the field
is rasterized from the raster journal with the real HDMA unit. Two rules it
encodes, both learned from Doom's raster chain:

- Measure the boundary from the beam, not from a CPU-time grid, and never walk
  the beam past it: CPU clocks spent beyond V=225 belong to the next field.
- Do not deliver an interrupt once the CPU clock is past the boundary. With the
  deadline spent, the handler yields at its first instruction and the next
  delivery stacks a second interrupt frame on top of it.

The raster journal (`ppu_raster*`, ppu.c) records every display-register write
-- `$2100-$2133` except the VRAM/CGRAM/OAM data ports, plus HDMAEN -- with its
beam line, from `ppu_write` itself, so CPU stores, DMA and beam HDMA are all
seen. The beam cuts it into fields at V=225 (`ppu_rasterFieldBoundary`), not
the host: a CPU half may legitimately run past V=225 (Doom DMAs its frame from
line 199 into the next field's top border), and those writes belong to the
next field. A host arms it with `ppu_rasterBegin`, and brackets its render loop
with `ppu_rasterRenderBegin`, `ppu_rasterApplyLine` per line and
`ppu_rasterRenderEnd`, which reapplies the writes made since the field ended.

### Hardware timing rules

With the master-clock timeline, `$2138` reads use the modeled OAM evaluation
address while the CPU's OAM address/latch still advances. `$213B` reads use the
backdrop palette entry during active display when no sub-screen layer is
enabled. Sub-screen pixel palette fetches are not modeled: those reads retain
the CPU address, as do forced blank, free CGRAM periods and hosts without the
register-access beam hook. `SNESRECOMP_PPU_RENDER_READS=0` retains the CPU-address
behavior throughout. This is a limited register-read model, not full PPU bus
fetch emulation.

The master-clock APU timeline is the runtime default. `SNESRECOMP_APU_MASTER_CLOCK=0`
or `RtlApuUseMasterClock(false, lead)` selects the older frame-quantized model
(frame-sized SPC steps, phase-accumulated refresh, no 60-clock interrupt entry,
CPU addresses for PPU register reads); any other env value, or none, keeps the
timeline. The call overrides the env var and `lead` (master clocks from an
instruction's start to its port access) is 0 unless the call sets it. The
choice is made on the first query, so a host that opts out calls the API (or
sets the env var) before the first frame or state load. Save states do not
record the mode: loading one made in the other mode re-anchors the SPC clock
but is not otherwise reconciled, so keep one mode per session.

With the timeline the beam and the driver follow MesenCE's timing; each rule
has its own switch (`=0` turns it off, `=1` on regardless of the timeline):

| Switch | Where | Rule |
|---|---|---|
| `SNESRECOMP_SHORT_LINE` | snes.c | Line 240 of every other non-interlaced field lasts 1360 clocks, no long dots (`Snes.fieldParity`, savestate v12) |
| `SNESRECOMP_RESET_CLOCK` | driver | The CPU starts at master clock 186, the beam at 0 |
| `SNESRECOMP_HVBJOY_EXACT` | snes.c | `$4212` bits 7 and 0 at the read's own clock, as bit 6 (`SNESRECOMP_HBLANK_EXACT`); the automatic read from the first clock 128 mod 256 at least 3 after line 225 begins, for 4352 clocks |
| `SNESRECOMP_REFRESH_AT_BEAM` | runtime | DRAM refresh: 40 clocks at H = 538 - (line start & 7) of every line, per point the CPU crosses, also in front of an APU port access |
| `SNESRECOMP_BEAM_EXACT` | driver | The interrupt sequence (8 cycles, 60 clocks); the field's NMI after the first instruction with a cycle from V=225 H=6 (`snes/last_cycle.h`); an NMI enabled inside vblank fires after the next instruction; slices end at each refresh point; the beam follows the CPU after each slice |

To find an NMI enabled inside vblank, the exact rules run one instruction per
slice while NMI is off and RDNMI is still set. Compiled code yields at once in
such a slice, so on a game that keeps NMI off into vblank most of that window
runs interpreted. The late-NMI event stop (`SNESRECOMP_LATE_NMI_EVENT=1`, or
`snes_beam_frame_driver_set_late_nmi_event`; off by default) runs ordinary
slices there instead and lets the `$4200` write that raises NMITIMEN.7 end the
slice at the next instruction boundary. That write is the only CPU action
that can fire the late NMI. The NMI still follows one instruction later, so
the clock it is taken at is unchanged (`tests/frame_driver/late_nmi_event_test.c`).
On FFMQ (three 3,000-frame sessions from save points), WRAM was identical
every frame with it on. Compiled S-CPU cycles rose 38%, and unpaced host time
fell 23% and 51% at the two points timed. Most of the saving is the
thousands of one-instruction slices per field, not the interpreter.

No host needs to walk the beam ahead of the CPU or move it after a field for
these. A host adds its own work through `SnesBeamFrameHooks` (field start,
interrupt entry, NMI taken, a field NMI it takes itself, slice end) and reads
the running slice's deadlines with `snes_beam_frame_driver_deadlines`.

Opt-in lag-frame removal (`SNESRECOMP_NATIVE_PACE`, off by default) and the
field-end load counter (`SNESRECOMP_LAGSTAT`) live in the same driver; see
[NATIVE_PACE.md](NATIVE_PACE.md).

## APU Pacing

Whole-program hosts using the beam driver must wire its `state_save`,
`state_load`, `state_loaded`, `state_identity` and `state_preflight` callbacks
into `RtlGameInfo`, as the current scaffold does, and use its reset hook for
both session and hardware reset. The device-only RTLS stream does not contain
the recompiled CPU registers or execution cursor. The guarded beam-driver
extension preserves those, the bridge's scheduling context and beam debt.
Device-only or malformed states are rejected before restoration. The chunk
is build-specific; old-state conversion is not part of this contract.

`snes_catchupApu()` has a per-call runaway clamp. That guard assumes callers
catch up regularly; a host that batches an entire frame into one call can discard
part of the requested SPC time. Frame-model hosts should catch up the APU at
smaller timing slices or use the framework frame runner that owns the audio
timeline.

Ordinary SNES interpreter fallback still applies relative bridge catch-up for
interpreted CPU time. Only the active SA-1 absolute frame timeline suppresses
that relative catch-up, because its port accesses and frame boundary sync to the
same guest timestamp. Hosts outside that model should not assume bridge exits
alone have advanced all deferred SPC time; flush or catch up at explicit
integration points.

## Bridge Hooks

Compiled continuation is generated with `--instruction-blocks --region-paced
--aot-resume`. A timed unwind records the abandoned compiled frames and their
guest return contracts; only those frames can resume in compiled code, each in
the variant it was running, and no IRQ is taken before a resumed run's first
instruction (as when it is interpreted).
`SNESRECOMP_AOT_RESUME=0` keeps their continuations interpreted. Arbitrary
interpreter PCs do not trigger speculative compiled entry. Loading a snapshot
discards the host-only frame records, so execution continues through the normal
interpreter/call-dispatch contract until a compiled call creates a new frame.
Selected alternate/interpreted content cannot enter the stock resume table.

`interp_bridge_set_pre_opcode_hook()` is the supported pre-opcode extension
point. The older `interp816_opcode_hook` symbol is a legacy no-op and is not
called by the bridge.

`interp_bridge_run_interrupt()` expects the caller to have already pushed the
hardware interrupt frame, for example with `cpu_push_interrupt_frame_at()`. If
the host has not materialized that frame, use the normal resume path after
pushing it rather than entering the interrupt body directly.

### Deadlines inside an interrupt handler

A host can arm a master deadline before `interp_bridge_run_interrupt()`. The
beam frame driver does this; see `run_interrupt` and `take_interrupt` in
`beam_frame_driver.c`. The interpreter then leaves the handler at the deadline,
or when the IRQ line asserts with I clear, and publishes the PC it stopped at
(`interp_bridge_lle_resume_pc()`). The host continues from that PC as an
ordinary slice. This is how a handler that never returns becomes the main
thread. Final Fantasy Mystic Quest's Start handler at `$8BCF` is an example:
it runs `CLI`, waits frames at `$0C:8000`, then jumps into the main loop with
no `RTI`.

Compiled code that such a handler calls yields at the same points:

- **The deadline poll fires inside the handler.** It normally needs a
  scheduler frame. It also accepts the outermost bridge frame when that frame
  is an interrupt run with a deadline armed.
- **The handler run publishes the compiled unwind's resume PC,** as a
  scheduler frame does.
- **The beam driver arms the IRQ-latch deadline for the handler,** as it does
  for slices (`interp_bridge_set_irq_deadline`). Paced code then stops at the
  first boundary after a nested IRQ latches.

Without these, a compiled frame wait called from the handler spins until the
watchdog fires, because no interrupt can reach it.

These rules apply only to an interrupt run that is the outermost bridge frame
and has a deadline armed. Handlers run with no deadline, or nested inside
another bridge frame, behave as before. `tests/interp816/bridge_test.c` S8j
covers both the armed and unarmed cases.

### Interpreted code under a compiled caller

When a compiled body tiers down to the interpreter, for example a call to a
routine kept interpreted, that interpreted stretch runs as a nested bridge
frame. A nested frame cannot return to the host. It used to ignore the
deadline and the IRQ line, so an interpreted wait under a compiled caller spun
past the raster IRQ's line, and the IRQ landed later in other code.

Final Fantasy Mystic Quest showed this. With `$0C:8000` (its frame wait) kept
interpreted and its callers compiled, 26 of the 31 sweep points BRK in the
raster handlers (`$00:B846`, `$00:B862`) or at `$0C:D0C1`.

Now, when the host walks the beam (the IRQ-latch deadline is armed), a nested
frame stops where a top-level run stops: at the master deadline, or when the
IRQ line asserts with I clear. It raises the same deadline unwind compiled
code raises. Every frame passes it outward until the frame that owns the
deadline publishes the nested frame's PC, and the host resumes there after
the interrupt. The compiled callers above it continue interpreted after their
callee returns.

Unlike a top-level run, a nested frame checks before its first instruction
too. The host checks the IRQ line before it starts a top-level run, but a
nested frame starts mid-slice, where compiled code would poll before the
callee's first instruction. Skipping that check took an IRQ that latched
during the call one instruction late. On FFMQ, a game-flag routine run as ROM
from its `hle_func` helper drifted from the plain build at 3 of 7 test points
this way.

Hosts that arm no IRQ-latch deadline are unchanged. S8k in
`tests/interp816/bridge_test.c` covers both cases, and S8l the first
instruction.

An `hle_func` helper runs straight through such stops. `max_master` makes its
stub run the ROM bytes, as a nested frame, near one; see
[HLE_FUNC.md](HLE_FUNC.md#deadlines). It only counts stops that are events:
the exact beam driver also publishes, with each slice, the first stop that is
not a refresh point or a late-NMI watch step
(`interp_bridge_set_event_deadline`; `tests/frame_driver/event_deadline_test.c`).
