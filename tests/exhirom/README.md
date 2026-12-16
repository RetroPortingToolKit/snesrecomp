# Plain ExHiROM mapping contract

Run `bash tests/exhirom/run.sh` with a C compiler and the repository's Rust toolchain.
`TMPDIR` controls the temporary test directory. An optional `CARGO_TARGET_DIR` retains
the release library build between runs. The test links the actual C cartridge code and
Rust address translator. The source of expected bank offsets is a four-window table
and an independently constructed image that repeats its last populated block.

The test visits every 24-bit bus address for every 64 KiB-aligned image size from
$410000 to $800000 on the generic and LJ3M-01 boards. It checks cartridge SRAM reads
and writes across the whole bus for all nine RAM sizes (none or 2–256 KiB in powers
of two), including raw byte indices and unmapped writes. The RAM sizes describe a
decoder test space; a physical board may populate only one. Header checks cover all
pairs of mode and cartridge-type bytes, all 16-bit reset vectors for the six valid
pairs, and every image length from zero through 8 MiB + 1 for a valid header. Actual
loads additionally check copier prefixes and RAM decoding. The ROM-address tests
receive the normalized size after copier-header processing.

## Partial final bank

Let the physical image occupy offsets 0 through M = size − 1. An offset X ≤ M is
already physical. Otherwise let H be the highest bit on which X and M differ. Above
H the prefix agrees; at H, X has a one and M has a zero. Within the address block
with that prefix, all populated bytes lie in the lower half. Extending by successive
copies of the last populated block consequently mirrors the entire lower half into
the upper half, including any earlier mirrors. X and X − 2^H therefore select the
same source byte. Clearing H strictly decreases X without changing any lower bit.
After at most 23 such steps, X is within the populated image.

This is precisely the Rust and Python step using the highest bit of X XOR M. C
scans bits from high to low while X exceeds M: after it has dealt with the common
prefix, the first unmatched bit is H. Its bit clear has the same result. If the
next differing bit instead makes X smaller than M, the loop condition is already
false. The derivation holds at byte granularity for every admitted normalized
size, including all 4,128,705 sizes with a partial bank.

As a separate executable check for partial banks, the oracle constructs the
individual tail copies and walks them backwards. It probes the three positions
at the physical end (last byte, first mirror, second mirror), the window ends
and a varying interior position. It compares all accessible probes with the
actual Rust and C offsets for every partial-bank size. The cart-only test does not
evaluate the CPU's open-bus latch, instruction timing, or emulator state.
