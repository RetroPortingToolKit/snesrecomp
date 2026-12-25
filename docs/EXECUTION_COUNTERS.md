# Execution counters

The exit line, `interp_stats` (debug server) and the post-mortem
`execution_share` section report the same counters
(`InterpExecutionShareGet`, `runner/src/snes/interp_bridge.c`).
How much of the game's *code* is native, and why the rest is not, is the
gap bracket ([GAP_BRACKET.md](GAP_BRACKET.md)).

```
{"snesrecomp_execution":{"event":"exit","frame":N,"native_dispatches":..,
 "dispatch_misses":..,"native_bus_cycles":..,"interpreted_bus_cycles":..,
 "interpreted_instructions":..,"tier_downs":..,"native_service_fallbacks":..,
 "scpu_interpreted_cycles":..,"scpu_interpreted_instructions":..,
 "scpu_native_cycles":..,"scpu_idle_replayed_cycles":..,
 "sa1_interpreted_cycles":..,"sa1_interpreted_instructions":..,
 "native_resumes":..,"interp_longest_run_steps":..,"interp_step_cap":..,
 "interp_step_cap_bails":..}}
```

## S-CPU, in `g_cpu.cycles` units

Every observed physical cycle charged to the S-CPU clock is one of three kinds:

| Counter | Kind |
|---|---|
| `scpu_interpreted_cycles` / `scpu_interpreted_instructions` | Charged per opcode by the bridge's interpreter loop. |
| `scpu_idle_replayed_cycles` | Charged without running an opcode: a declared idle poll replayed to the master deadline ([IDLE_POLL.md](IDLE_POLL.md)), and the synthesized wait loop in the bridge. Not interpreted and not compiled. |
| `scpu_native_cycles` | The rest: accumulated physical S-CPU cycles minus interpreted and replayed work. This is a labeled modeled-cycle remainder, not an instruction or time count. |

`native_resumes` counts compiled resumes taken from a resume record (the
bridge continues a frame a deadline suspended in generated code).

`interp_longest_run_steps` is the longest uninterrupted interpreter run of
the process (opcodes between entries/resumes), against `interp_step_cap`
(`SNESRECOMP_INTERP_STEP_CAP`, default 2,000,000); `interp_step_cap_bails`
counts runs that hit the cap. Measured evidence for the cap's headroom:
without it, a cap is a guess (the exit line only, not the post-mortem).

Aliases kept from before the split: `interpreted_bus_cycles` =
`scpu_interpreted_cycles`, `interpreted_instructions` =
`scpu_interpreted_instructions`, `native_bus_cycles` = `scpu_native_cycles`.

## Coprocessor

`sa1_interpreted_cycles` / `sa1_interpreted_instructions` count the SA-1
core's interpreted opcodes. The SA-1 runs on its own clock, so these are in
SA-1 cycles (including bus wait states) and are never compared with
`g_cpu.cycles`. Only the SA-1 runs the interpreter among coprocessors; a new
interpreter-driven core reports through `interp816_account()` under its own
`Interp816Domain`.

## Compatibility note

Before the split, `interpreted_bus_cycles` and `interpreted_instructions` came
from a total over every interpreter instance, so on SA-1 titles they included
the SA-1's own program, `native_bus_cycles` clamped to 0 and the interpreted
share to 100%. They now cover the S-CPU only. On titles without an SA-1,
interpreted counters retain their meaning. Idle replay is reported separately
and restored guest clocks no longer supply the work denominator.

## Physical work and restored clocks

The normal exit also prints one `snesrecomp_processor` record per processor.
S-CPU interpreted and idle-replayed work uses physical process counters. The
shared reset and snapshot restore boundaries accumulate the outgoing S-CPU
clock and rebase its origin after replacing guest state, so run-ahead, rollback
and manual loading cannot turn a restored clock position into a work denominator.
Native modeled cycles remain an explicitly identified remainder after the S-CPU
interpreter and idle work; percentages use their accounted sum. Idle work has
its own percentage. Raw guest clock position, physical modeled clock, rounding
excess and any untracked rebases are reported separately. These are modeled
guest units, not host-time measurements.

SA-1 has its own modeled-cycle domain. SPC700, Super FX and Cx4 count actual
interpreted opcodes at their execution point; absent execution is labeled
`observed:false`, not 100% coverage. SPC700 dry port probes are disclosed
separately. Super FX native hook jobs are separate from guest instruction
percentages. Physical totals include speculative and presentation work and
are excluded from machine snapshots. Debug-ring collection follows the named
build flag independently of the instruction counter.

DSP-1 refusals are counted by opcode in `snesrecomp_dsp1` at normal exit, including
unknown and invalid commands. Their existing fail-loud protocol behavior is
preserved; no unavailable firmware fallback is claimed. The existing
`dsp1_hle_host_test unknown-report` fixture runs only that requested case.

The legacy `native_service_fallbacks` field counts reported provider fallback
events, not instructions or a time share. Primary span-PPU refusals now reach
it once per unsupported mode/profile; detached pictures do not consume that
reporting slot. The span PPU and its reference path are both software renderers.
