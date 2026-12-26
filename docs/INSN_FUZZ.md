# Single-instruction differential fuzzer

`fuzz/insnfuzz/` checks the v2 code generator one instruction at a time
against interp816, the interpreter tier. No ROM is needed.

```
python fuzz/insnfuzz/run.py --quick              # 400 cases + pinned regressions, a few seconds
python fuzz/insnfuzz/run.py --full               # 8,000 cases, about 20 s
python fuzz/insnfuzz/run.py --seed 7 --count 20000
python fuzz/insnfuzz/run.py --seed 7 --case 1234 # rebuild and rerun one case
```

Other options: `--jobs N` (default: half the logical CPUs), `--max-print N`
repros per mismatch group, `--cycles` to fail on and print cycle mismatches,
`--out DIR`. The compiler is `$CC`, else the retcomm clang toolchain, else
clang/gcc on `PATH`. `tests/test_insnfuzz.py` runs the quick tier in the
pytest suite.

## What a case is

A case is one instruction at a random `PB:PC`, followed by `RTS`. It is a pure
function of `(seed, index)`, so any case can be rerun alone. Each case draws:

- the opcode, round-robin over the 247 generated opcodes;
- M and X, and E (15% of cases; E forces M=X=1);
- A, X, Y (index high bytes zeroed when X=1, as the hardware keeps them;
  A's high byte is always random), with a bias toward ALU edge values;
- D (zero, page-aligned or any value), DB, PB (a bank the recompiler treats
  as LoROM code: `$00-$3F`, `$80-$FF`), S (page 1 in emulation mode);
- N V D I Z C, so ADC/SBC run in decimal mode about half the time;
- random operand bytes.

The case is recompiled with the real `emit_function`, the path a port's bank
files take, and compiled into one harness with interp816
(`fuzz/insnfuzz/harness.c`). Both sides start from the same state on a shared,
deterministic bus: a flat 16 MiB space filled from the seed, with the LoROM
mirrors (WRAM `$7E/$7F` and the low `$0000-$1FFF` mirror, the `$2000-$7FFF`
system window, ROM banks `$80-$FD` mirroring `$00-$7D`). Everything is readable
and writable except the case's own code, so `$2000-$5FFF` is plain memory on
both sides and no MMIO side effect needs modelling. Word accesses follow
production `cpu_read16`/`cpu_write16`.

After the case's final return, the harness compares A, X, Y, S, D, DB, PB,
the returned-to PC, N V M X D I Z C and E, all 128 KiB of WRAM, and every other
byte either side wrote. Cycles (`cpu->cycles` against interp816's count over
the same instructions) are compared and reported separately.

Control transfers get landing code so both sides stay inside the case:

| Instruction | Handling |
|---|---|
| Bcc, BRA, BRL | taken target holds `DEX; RTS`, so taken vs not shows in X |
| JMP abs | target `DEX; RTS` in the same bank |
| JSR abs, JSL long | callee `DEX; RTS` / `DEX; RTL`, recompiled and linked under the caller's expected name |
| RTS, RTL, RTI | the instruction under test pops a frame of random stack bytes |
| MVN, MVP | A is 0-31, so the move is bounded |

Not generated, and why (`fuzz/insnfuzz/opcodes.py`): BRK and COP (vector
through the interpreter tier, docs/BRK_RTI.md), WAI and STP (halt; the
generated code falls back to the interpreter), JMP (abs), JMP (abs,X),
JML [abs] and JSR (abs,X) (computed targets need cfg dispatch tables), and
JML long (lowered as a transfer to a cfg-named function, which a lone
`emit_function` does not have).

## Reading the output

Mismatches are grouped by mnemonic, mode and the set of fields that differ,
with up to `--max-print` repros per group:

```
MISMATCH STA absy [MEM]
    seed=1 case=142 op=99 STA absy  bytes: 99 00 80 60  at $3D:D79E
    start: m=0 x=0 e=0 A=0001 X=E5B5 Y=7FFF S=0306 D=33D7 DB=55 P(nv--dizc)=C4
    recomp/interp: MEM[550000]=00/FF MEM[560000]=FF/00
```

Three other sections follow the state mismatches:

- **E=1** groups: emulation mode at either end of the case. The recompiler
  supports emulation mode only for the boot-time XCE
  (docs/ANALYZER_GAPS_INVENTORY.md, J2): TXS and TCS keep S in page 1, but
  generated pushes and pulls do not wrap there, and M/X do not stay set when
  REP, PLP or RTI write P in emulation mode. These are reported but do not
  fail the run unless `--strict-e` is given.
- **cycles**: known approximations. The (dp),Y page-cross cycle is charged
  only when the pointer is in low WRAM (emit_function.py), and an
  emulation-mode RTI is charged the native 7 cycles.
- **not translated**: the generated code handed the site to the interpreter
  tier, so there is nothing to compare. `PEA; RTS` is one: when the pushed
  value is a plausible return address, the pair is lowered as a computed
  jump.

A run fails on a non-E state mismatch, an interpreter that does not return,
or (with `--cycles`) a cycle mismatch.

## Pinned regressions

`fuzz/insnfuzz/regressions.py` holds fully specified cases, with fixed memory
bytes where the outcome depends on them, for each bug the fuzzer found. They
run with every fuzz run and always count, emulation mode included.

Found so far (December 2026):

- a 16-bit data-bank or long access at `bank:$FFFF` wrapped to `bank:$0000`
  instead of continuing at `(bank+1):$0000` (codegen; now
  `cpu_read16_carry`/`cpu_write16_carry`);
- XCE into emulation mode left S outside page 1 (codegen);
- interp816 pulled PB and charged the native cycle on an emulation-mode RTI.
