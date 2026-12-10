# Declared idle polls: replaying an interrupt wait

A whole-program LLE run (`interp_bridge_run_until_quiescent` under a master
deadline) interprets a vblank wait instruction by instruction until the
deadline, every frame, when the wait polls direct page:

```
LDA #$FF / STA $01      ; the NMI handler clears $01
LDA $01  / BNE -4       ; interpreted to the deadline
```

The quiescent detector treats every read below `$2000` as live, because
decompressors poll direct page too. So it never recognises this loop as a
wait. Letting it yield instead would end the window at a different clock than
spinning, which in a frame that only just fits decides a lag frame.

`interp_bridge_set_idle_poll` lets the host say which instruction is such a
poll. The bridge then **replays** the wait's cycle to the deadline instead of
interpreting it, with the same result as interpreting it.

## API and lifetime

```c
bool interp_bridge_set_idle_poll(uint32_t pc24);
void interp_bridge_clear_idle_polls(void);
```

- Up to 8 PCs. LoROM FastROM bit 7 is masked, so `$00:8904` and `$80:8904`
  are the same declaration. Declaring a PC twice is accepted. A ninth PC
  returns `false` and is not declared.
- A declaration is host configuration, not guest state. It lasts until
  `interp_bridge_clear_idle_polls()`: across runs, frames, resets and
  savestate loads. It is not saved in a savestate. A host declares after
  loading its ROM and clears when it loads a different one.
- Declaring a PC is a promise that what the instruction reads changes only
  when an interrupt handler runs. The guards below catch the cases the bridge
  can see. A promise that is wrong in a way it cannot see (memory that some
  other path writes during the wait) is the host's error.

## When a cycle is replayed

The detector records the architectural state before every interpreted step.
A cycle is replayed when, under a master deadline, all of the following hold:

1. **Stable state.** The same registers, flags, widths and PC recur, at least
   twice, within 32 steps.
2. **No write** in between (write epoch unchanged).
3. **No volatile read.** Every read was WRAM or ROM: no MMIO, APU port,
   coprocessor window, cartridge RAM or open bus (volatile epoch unchanged).
4. **No live read but the declared poll's.** A direct-page read from any
   other instruction is still live.
5. **The cycle contains a declared PC.**
6. **No IRQ can be taken.** Either I is set at every step in the recorded
   cycle, or neither the H nor the V timer is armed. Equal endpoint flags
   alone do not establish this: a cycle can contain both `SEI` and `CLI`.
7. **No self-running coprocessor:** Super FX, Cx4 and SA-1 carts are never
   replayed.
8. **No HDMA into the WRAM data port.** No active HDMA channel targets
   `$2180-$2183`. That is the one device that can change the polled byte
   without the CPU.
9. **Every step ran its opcode here.** Each step records its cost slot with
   its state: "no cost" until its opcode has run. A step that ran none (a
   pre-opcode hook that redirects, a bounce into compiled code) has no
   measured cost to replay, and the slot it would read holds another step's.

If any guard fails, nothing changes: the run continues exactly as if nothing
were declared. The quiescent detector keeps its own read epoch, which still
counts the declared poll's reads, so a declaration never changes what that
detector decides.

## What the replay reproduces

The cycle's steps recur with the costs they were just measured at. For each
replayed step, in order:

- the step cap and then the master deadline are checked, as the interpreted
  loop checks them before each step;
- the CPU cycles and master clocks of that step are charged;
- the DRAM refresh tax is charged;
- open bus becomes that step's value;
- the APU's pending time grows by that step's master clocks and is flushed at
  the same threshold. On a relative APU timeline the beam is synced first, as
  the interpreted step would have.

The bridge then leaves exactly where the interpreted loop would:

- **Deadline:** resume site `DEADLINE`, at the PC and registers of the step
  the deadline check stopped.
- **Step cap reached first:** through the ordinary step-cap exit, with that
  step's state.

The beam and coprocessors are synced to the final clock, the CPU state is
written back and the APU flushed.

## Counter attribution

Replayed cycles are added to `g_cpu.cycles` but no opcode runs, so they are
reported as `scpu_idle_replayed_cycles`: not interpreted, not native
([EXECUTION_COUNTERS.md](EXECUTION_COUNTERS.md)).

## Deadline and event boundaries

Under a master deadline the bridge samples one kind of event between
instructions: an asserted IRQ, which ends the run with resume site
`IRQ_PENDING`. NMI is never delivered inside a run. The frame driver sets the
deadline at the next event it owns (the vblank NMI, a scheduler tick) and
delivers it after the run returns. A replay therefore never crosses an event
boundary:

- It never runs past the deadline.
- It is refused whenever an IRQ could assert and be taken during the wait.
- An IRQ that is already pending with I clear ends the run at the loop head,
  before the detector runs.

The interpreted loop syncs the beam after every step; the replay syncs it at
APU flushes and at the end. The CPU cannot observe the difference: the
replayed cycle reads no MMIO (guard 3), no IRQ can be taken (guard 6), and
HDMA cannot write the polled memory (guard 8).

## Tests

`tests/interp816/bridge_test.c`, scenario S18, runs each case twice, spinning
and declared. It compares rc, resume site and PC, master clock, cycle count,
A/X/Y/S/P, open bus, APU flush count and a hash of low RAM and WRAM:

| Case | Expected |
|---|---|
| `LDA $01 / BNE` wait, I set | identical, under a tenth of the steps interpreted |
| same, declared through the `$80` mirror | identical, replayed |
| declaration kept across runs, then cleared | replayed, then spinning again |
| table: 8 slots, a repeat accepted, the ninth refused, clear frees it | |
| V-IRQ or H-IRQ armed, I clear | identical, every step interpreted |
| H-IRQ armed, I set | identical, replayed |
| H-IRQ armed, I changes within the cycle | identical IRQ exit, interpreted |
| IRQ pending, I clear | both leave after one step with `IRQ_PENDING` |
| the declared poll reads an APU port | identical, every step interpreted |
| a `$4211` read elsewhere in the cycle | identical, every step interpreted |
| HDMA into `$2180` / into `$2118` | interpreted / replayed, identical |
| step cap before the deadline | both leave through the step-cap exit, identical |
| a pre-opcode hook redirects past an instruction in the cycle | identical |

Removing any one of the guards for volatile reads, IRQ, HDMA, the step cap or
steps that ran no opcode makes its scenario fail.

## Table loops: fast-forward without a declaration

A declaration covers the loops a host knows about. Most wait loops are not
declared: an `LDA dp / BEQ` vblank wait, a `LDA abs / CMP dp / BNE` frame
counter wait, in functions the recompiler compiles, refuses or never reaches.
The recompiler finds these loops in the ROM bytes and emits a table of them;
a whole-program run then charges whole iterations of such a loop without
interpreting them, up to just before the next event, and runs the rest
normally. The result is the same as spinning: the same instruction boundary,
master clock, cycle count, refresh stalls, APU time and registers at every
event the loop meets.

### Detection (recompiler)

`recompiler/v2/idle_loops.py` scans every conditional branch and `BRA` in the
ROM whose target lies at most 32 bytes back in the same 32 KiB window, and
decodes the cycle from the target to the branch with each of the four M/X
widths. A cycle is a table loop when:

- every instruction is a read (`LDA LDX LDY CMP CPX CPY BIT AND ORA EOR`,
  immediate, direct page, absolute or long, plain or X/Y-indexed), a register
  transfer, `CLC SEC CLV NOP`, or a conditional branch the loop path falls
  through (an exit);
- it has at most 8 instructions and at least one memory read;
- nothing in it stores, pushes or pulls, calls, returns, jumps through
  memory, moves a block, waits, changes M/X/E/I/D, D or DB, or counts
  (`INC DEC INX ...`);
- no indexed read follows, within the iteration, an instruction that writes
  its index register, so every read address is a function of the registers at
  the head.

Each entry is keyed by ROM offset and M/X, carries an FNV-1a hash of the loop
bytes, and lists the steps: offset, opcode, length, base cycles (the closing
branch counted taken), the direct-page and page-cross penalties that apply,
read width, addressing mode and operand. `program_emit` writes the table into
`dispatch_v2.c` as `g_idle_loops`, and the program module selects it with
`interp_bridge_select_idle_loops`. There are no per-game lists: the table is a
function of the ROM bytes.

### Runtime guards

Before a skip, for the head state at hand:

1. **Same bytes.** The head maps to the entry's ROM offset with the whole loop
   contiguous, and the bytes hash to the entry's hash.
2. **Stable reads.** Every byte every step reads, from the head's D, DB, X,
   Y, is WRAM or ROM (`bridge_read_is_stable`): no MMIO, APU port,
   coprocessor window, cartridge RAM or open bus. A loop that polls a device
   is never skipped.
3. **One normal iteration just ran.** On the interpreter's side, the last
   `n_steps` interpreted steps were this loop's path from the same
   architectural state, with no write and no volatile read, and their measured
   per-step cycles and master clocks equal the table's model (a disagreement
   refuses the skip and counts in `model_mismatches`). Each step records its
   ring entry and its cost slot together: the slot says "no cost" until the
   step's opcode has run, so a step that ran none here (a skip's own step, a
   hook redirect, a bounce into compiled code) never passes with a cost left
   by an earlier step that used the slot (after a step reset, one with the
   same step number). No step on the path has
   a pre-opcode hook or is a declared idle poll (the replay above keeps those).
4. **The quiescent detector owns loops it would end.** At least one read in
   the iteration must be one the detector counts as live (low WRAM in a system
   bank). A loop that reads only memory the detector does not count would
   make the detector yield; the skip leaves that decision unchanged.
5. **No coprocessor cart.** Super FX, Cx4, SA-1, DSP-1 and S-DD1 carts are
   never skipped in this version: their clocks run beside the CPU's and a
   skip would have to model them too.
6. **No DMA in progress, no HDMA into `$2180-$2183`**, the beam synced to the
   CPU clock, and no IRQ already latched while one is armed.
7. **Not under observation.** Trace and co-simulation builds and emulation
   mode interpret every instruction.
Compiled-resume records (`aot_resume`) need no guard. A suspended compiled
frame waits in a record keyed by S and is resumed (or dropped) at the first
interpreted instruction whose S reaches it; records below that S are dropped
there too. Every instruction of a wait loop runs at the same S, so a record
at or below it is gone after the loop's first step, before an iteration can
be observed, and records above it stay pending through a skip exactly as
through spinning.

Whatever fails, the run continues as if there were no table.

### Limit

The limit is the earliest of:

- the run's master deadline (the frame driver puts NMI, scheduler ticks and
  the slice end there), or, when the host set one past it, its event deadline
  (`interp_bridge_set_event_deadline`). The exact beam driver ends a slice at
  each line's DRAM refresh point and a late-NMI watch step at the next
  instruction; neither is an event. The skip charges each refresh stall at
  the clock a step crosses it, and a wait loop makes no `$4200` write for a
  watch step to see. The run then yields at its first boundary past the
  master deadline, and the driver's next slice goes on from there. Bounded
  by the slice instead, a skip leaves `margin + 1` iterations (plus the one
  guard 3 needs) to spin in every line;
- one clock past the next H or V IRQ match, where the beam walk latches it
  (`snes_next_irq_master`, the rule the frame driver's IRQ deadline uses).
  This bound applies even with I set: the latch ends the beam's walk at that
  clock, so a skip that crossed it would sync the beam differently.

APU flush thresholds, the refresh points and HDMA are not limits: the skip
charges them step by step, at the same clocks an interpreted step would.
While any channel runs HDMA, the skip walks the beam at the first step
boundary at or past each point where the walk can stall the CPU
(`snes_next_beam_stall`: a visible line's HDMA point or the next field's
start), as the interpreter walks it after every opcode, so the stall is
charged at the same boundary. HDMA can reach memory a wait loop reads only
through the WRAM port, which is refused (guard 6). Iterations are charged
only while the clock plus `margin + 1` iterations (each with one refresh
stall) stays before the limit; `margin` is 1. When an HDMA point falls in
that room, it grows by 1024 clocks, more than one line's HDMA can stall
(466 for eight indirect four-byte channels); a loop whose room would reach a
line's length is not skipped while HDMA runs. The iterations left
before the event run normally, so the event is met at the instruction
boundary the spinning loop meets it at. If no whole iteration fits, the head
is not tried again until the clock reaches that limit.

### Where it runs

- **Interpreter.** At the head of a table loop reached by a backward branch,
  inside `interp_bridge_run_until_quiescent` under a master deadline. The step
  counter advances by the skipped steps, so the step cap is hit at the same
  instruction. The quiescent detector's live-read epochs advance as the
  iterations would have advanced them.
- **Compiled tier.** `interp_bridge_idle_loop_ff(cpu, head_pc24, max)` is the
  same skip for compiled code standing at a loop head after one iteration. It
  applies guards 1, 2, 5 and 6 and the limit; guard 3 is the caller's. The
  recompiler does not emit calls to it yet: that is a follow-up, and the call
  belongs in the instruction-boundary hook after its beam walk, so a stall
  already reached is charged before the limit is taken.

### Counters

Skipped work is neither interpreted nor compiled. The exit report prints it
on its own line:

```
{"snesrecomp_idle_ff":{"skips":...,"iterations":...,"instructions":...,
 "cycles":...,"master_clocks":...,"model_mismatches":...}}
```

The skipped cycles are counted in `scpu_idle_replayed_cycles` of the
`snesrecomp_execution` line, with the declared-poll replay, not in the native
or interpreted terms.

### Tests

`tests/interp816/bridge_test.c`, scenario S30, runs each case to a master
deadline spinning (no table) and with a table entry, and compares exit,
resume site and PC, master clock, cycles, registers, open bus, refresh
stalls, APU flushes and APU time, and memory:

| Case | Expected |
|---|---|
| `LDA dp / BEQ`, deadlines at several clocks | identical, skipped |
| H-IRQ armed, I clear, latch at several clocks | identical IRQ exit and clock |
| H-IRQ armed, I set | identical, skipped up to the latch |
| HDMA stall during the wait; one longer than the margin, then an H-IRQ at four clocks | identical |
| step cap before the deadline | identical step-cap exit |
| 16-bit read, D.l != 0, abs,X crossing a page into ROM | identical |
| margin 0 | identical |
| slices to each refresh point up to an event; with an H-IRQ; with an HDMA stall; HDMA on every line (18, 120, 466 clocks, three phases), alone, with an H-IRQ, to one deadline | identical, skipped across the slice deadlines, a few steps interpreted in all (the APU gets the same time in fewer flushes: each slice exit flushes) |
| margin -1 (a skip may end past the limit) | must differ, at four deadlines and at an IRQ latch |
| APU port read, high-WRAM-only poll, store in the body | identical, nothing skipped |
| other bytes or widths at the head, a model that disagrees | nothing skipped; mismatch counted |
| declared idle poll | the replay alone |
| compiled entry from the head; on a device poll | identical; refused |
| `aot_resume` record pending above the loop's S; at its S | identical, skipped (a refusal on any pending record fails the first) |

Removing the IRQ-latch bound, the HDMA walk or its room, the stable-read check, the
live-read check, the per-step refresh charge or the per-step APU credit makes
S30 fail.
`tests/v2/test_idle_loops.py` covers detection: accepted shapes, rejected
ones (store, read-modify-write, push/pull, width change, counter, call, I
change, `WAI`, index hazard, stack-relative and pointer reads, no memory read,
32 KiB window), and that the emitted table compiles against `cpu_state.h`.
