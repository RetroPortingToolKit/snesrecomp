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
 "native_resumes":..}}
```

## S-CPU, in `g_cpu.cycles` units

Every cycle charged to `g_cpu.cycles` is exactly one of three kinds:

| Counter | Kind |
|---|---|
| `scpu_interpreted_cycles` / `scpu_interpreted_instructions` | Charged per opcode by the bridge's interpreter loop. |
| `scpu_idle_replayed_cycles` | Charged without running an opcode: a declared idle poll replayed to the master deadline ([IDLE_POLL.md](IDLE_POLL.md)), and the synthesized wait loop in the bridge. Not interpreted and not compiled. |
| `scpu_native_cycles` | The rest: `g_cpu.cycles - interpreted - replayed`. Charged by generated code. |

`native_resumes` counts compiled resumes taken from a resume record (the
bridge continues a frame a deadline suspended in generated code).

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
share to 100%. They now cover the S-CPU only. On titles without an SA-1 the
values are unchanged except that cycles charged without running an opcode
(idle replay) are no longer counted as native.
