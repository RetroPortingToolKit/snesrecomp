# The stack-idiom pass: routines that stay interpreted

Compiled code keeps the 65816 stack in work RAM, but a routine whose control flow is decided by *what is on the stack*
or by *code built in RAM* can depend on something the generator does not model. `tools/compile_list/stack_idioms.py`
reads the generated C of a project (`src/gen/*.c`) to learn exactly which routines and blocks were compiled, decodes
them from the ROM, and sets those that match a rule to `emit = false` in `recomp/symbols.toml`. They then run in the
interpreter, which is always correct. It is the second half of the compile-list tooling ([COMPILE_LIST_SEEDING.md](COMPILE_LIST_SEEDING.md)).

```
python3 -I tools/compile_list/stack_idioms.py PROJECT ROM [--apply]
```

Without `--apply` it only reports. With it, the demoted routines are written to `symbols.toml` (an entry is added for a
routine the generator created on its own). Regenerate afterwards and run again until `0 routine(s) set to interpreted`;
a build script can loop it (three passes are enough in practice).

## Rules

| rule | what it finds |
|---|---|
| B | a return-address rewrite: `STA d,S` / `STA (d,S),Y` reaching above what the block itself pushed |
| C | a caller-frame pull used for control flow: at least 2 bytes pulled at the entry before any push, then an indirect jump, or a push and a return |
| D | a direct `JMP/JML/JSR/JSL` into work RAM (code the game builds at run time) |
| E | a stack switch: `TCS`/`TXS` followed in the same block by a pull or a return (the frame pulled belongs to another routine) |

Return addresses a routine pushes itself (`PHK; PEA ret-1; JML target`, `PEA`/`PEI` + `RTS` computed jumps) run
compiled and are not flagged.

## These rules mark gaps in the recompiler

Each rule is a workaround for something the recompiler does not yet do, kept here so a build works today. They should
go away as the gaps are closed in the recompiler; when one is fixed, drop its rule. For rule E the gap is in the
decoder's width tracking (`recompiler/v2/decoder.py`, `post_state`): a `PLP` with no matching `PHP` in the routine
keeps the current M/X ("conservative"), so after a stack switch the generated `PLY`/`PLX`/`PLA` pull the wrong width.
Rules B, C and D are cases where the compiled routine has no way to follow the stack contents or the RAM code.

The pass costs compiled share (each demoted routine runs interpreted) but never correctness; the rules are
conservative and are screened on the generated C, so they apply to the blocks and widths that were actually compiled.

## Tests

`tests/test_stack_idioms.py` builds a synthetic ROM and generated C with one routine per rule and checks the report,
`--apply` (idempotent), and the handling of an unsupported mapping.
