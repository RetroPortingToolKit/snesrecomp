# Seeding the compile list from a ROM

A project's `recomp/symbols.toml` lists the routines to compile (`[[func]]` entries with `emit = true` and the M/X widths
they are entered with; `interrupt = true` marks an NMI/IRQ handler reached through a RAM trampoline, which is rooted at
all four widths because an interrupt keeps the interrupted code's M/X). Everything else runs in the interpreter. The
tools in `tools/compile_list/` fill the list from the ROM, from a coverage capture, or both, without a hand-written
analysis config. `tools/build_rom/build_rom.sh` ([BUILD_ROM.md](BUILD_ROM.md)) runs them in order; each also works alone
on an existing project.

All of them run as `python3 -I tools/compile_list/NAME.py ...` (the `-I` is deliberate: nothing from the working
directory is imported).

## rommap.py: which bytes an address reaches

`RomMap(rom)` follows the recompiler's mapping (`recompiler/snes65816.py`), so the tools and the generator agree:

- LoROM (`$20`/`$30`), with the `$80-$FF` mirror;
- HiROM (`$x1`) and ExHiROM (`$x5`, header in the second 4 MB half);
- S-DD1: LoROM windows in `$00-$3F`/`$80-$BF`, `$C0-$FF` through the chip's mapper at its reset state;
- SA-1 (`$23`, cartridge type `$34/$35`): the Super MMC at its reset state.

ExLoROM raises `ValueError`; the other tools then seed nothing and say so. `offset(pc24)` is the file offset an address
reaches (or `None` for I/O, RAM or past the end), `canon(pc24)` the address the tools file code under, `is_ram(pc24)`
work RAM (and, on SA-1, I-RAM and BW-RAM).

## static_seed.py: from the ROM alone

```
static_seed.py PROJECT ROM [--dry-run] [--no-reset-sim] [--entries FILE]
                           [--dispatch-ptr ADDR] [--dispatch-ptr-long ADDR]
static_seed.py --write-entries ROM OUT [--dispatch-ptr ADDR] [--dispatch-ptr-long ADDR]
```

A recursive descent from the reset, NMI and IRQ vectors that tracks M/X through REP/SEP/PHP/PLP, follows branches,
jumps and calls, and reads `JMP/JSR (abs,X)` tables. Each call target becomes `stat_XXXXXX` with the widths it was
called with (8-bit when seen that way). Addresses already listed are left alone, so a hand fix (`emit = false`)
survives re-seeding.

Games often copy a table of `JML` trampolines from ROM to work RAM at reset and point the interrupt vectors at it.
`reset_sim.py` runs the reset code concretely (ROM from the image, work RAM tracked byte by byte, hardware registers
unknown) until it needs a value it does not have, and the descent then follows the vectors through the RAM it left;
what that code calls becomes a seed (the RAM code itself is never compiled). `--no-reset-sim` skips this.

A Super FX board is seeded like any LoROM cartridge: the GSU does not delay S-CPU accesses (neither bsnes/ares nor the
FPGA core does), so these boards need no special case.

A wrong guess costs nothing in correctness: a compiled variant only runs when the CPU arrives with the widths it was
built for (anything else goes to the interpreter), and a "routine" that is really data is never entered.

Optional inputs, for ROMs whose code is reached through a dispatcher the descent cannot see through:

- `--dispatch-ptr ADDR` / `--dispatch-ptr-long ADDR`: the address of a helper called with `JSL` that jumps through one
  of the 2-byte (3-byte) pointers stored inline after the `JSL`; the pointers are followed;
- `--entries FILE`: extra descent starts, one `ADDR MxXx` per line (hex address; `M0X0`, `M0X1`, `M1X0` or `M1X1`),
  `#` comments allowed. `--write-entries ROM OUT` writes such a file from the descent of any ROM. This is how a patched
  ROM that bypasses the base ROM's dispatchers still gets the base ROM's entry points compiled: make the file from the
  base ROM once and pass it. The file holds addresses and widths only; keep it with your project, not in the framework.

## dyn_seed.py and seed_coverage.py: from a run

```
dyn_seed.py PROJECT ROM CAPTURE.json [CAPTURE.json ...] [--dry-run]
seed_coverage.py PROJECT COVERAGE_FILE...
```

Both add what a static descent cannot see (pointers built in RAM, handlers a game installs itself) from the coverage
feedback of an interpreter run ([COVERAGE_FEEDBACK.md](COVERAGE_FEEDBACK.md)). `dyn_seed.py` reads the checkpoint a run
writes with `SNESRECOMP_TIER2_CAPTURE=1` and takes its `call_gap` discoveries; `seed_coverage.py` reads the
`.json`/`.jsonl` files of `SNESRECOMP_COVERAGE_DIR` through `tools/tier2_ingest.py` (`cov_XXXXXX` entries, with the
widths seen most often). Seeds from a run are only as good as the run: a capture from a short session adds the calls
that session made. Check a build seeded this way against the interpreter before relying on it.

After seeding: regenerate, then run the safety pass ([STACK_IDIOM_PASS.md](STACK_IDIOM_PASS.md)).

## Banks

On HiROM a routine is listed at the bank the game runs it from (usually `$C0-$FD`). A project seeded by an older version
lists it under `$40-$7D`: that works too, since the runtime lookup tries both, but the routine is generated twice when
other compiled code calls it. Neither seeder adds a second entry for a routine listed under its mirror. On LoROM
everything is listed under `$00-$7D`.

## Tests

`tests/test_compile_list_seed.py` covers the mapping detection per cartridge type, the descent (calls, tables, a RAM
trampoline built by the reset code, dispatch helpers, entry files, Super FX) and the capture reader on synthetic ROMs.
