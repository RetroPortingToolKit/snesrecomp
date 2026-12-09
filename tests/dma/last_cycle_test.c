/* The last bus cycle of an instruction (snes/last_cycle.c), from code in WRAM:
 * an internal operation 6 clocks, an access by its region's speed. */
#define main hdma_harness_main
#include "hdma_timing_test.c"
#undef main
#include <assert.h>
#include "snes/last_cycle.h"

Snes *g_snes;
uint8_t g_memsel;

static uint8_t s_ram[0x20000];

static unsigned at(const uint8_t *code, unsigned n, uint32_t next) {
  for (unsigned i = 0; i < n; i++) s_ram[0x1000 + i] = code[i];
  return snes_last_cycle_clocks(0x7E1000, next);
}

int main(void) {
  static Snes s;
  s.ram = s_ram;
  g_snes = &s;
  g_cpu.DB = 0;
  assert(at((const uint8_t[]){0xEA}, 1, 0x7E1001) == 6);                    /* NOP */
  assert(at((const uint8_t[]){0xAD, 0x12, 0x42}, 3, 0x7E1003) == 6);       /* LDA $4212 */
  assert(at((const uint8_t[]){0xAD, 0x16, 0x40}, 3, 0x7E1003) == 12);      /* LDA $4016 */
  assert(at((const uint8_t[]){0xAD, 0x00, 0x10}, 3, 0x7E1003) == 8);       /* LDA $1000 */
  g_cpu._flag_Z = 1;
  assert(at((const uint8_t[]){0xD0, 0x10}, 2, 0x7E1002) == 8);             /* BNE, not taken: the operand fetch */
  g_cpu._flag_Z = 0;
  assert(at((const uint8_t[]){0xD0, 0x10}, 2, 0x7E1012) == 6);             /* BNE, taken: internal */
  assert(at((const uint8_t[]){0xD0, 0x00}, 2, 0x7E1002) == 6);             /* taken with offset 0 */
  g_cpu.S = 0x1FF0;
  assert(at((const uint8_t[]){0x48}, 1, 0x7E1001) == 8);                    /* PHA */
  puts("last cycle: internal, I/O, joypad, WRAM, branches, stack PASS");

  /* The opcodes whose internal cycle turns into an opcode read when an interrupt follows (bsnes idleIRQ): exactly
   * the 2-cycle implied and accumulator ones. */
  static const uint8_t yes[] = {0x18, 0xD8, 0x58, 0xB8, 0x38, 0xF8, 0x78, 0xAA, 0xA8, 0x8A, 0x9B, 0x98, 0xBB, 0x5B,
                                0x1B, 0x7B, 0x3B, 0xBA, 0x9A, 0x1A, 0xE8, 0xC8, 0x3A, 0xCA, 0x88, 0x0A, 0x4A, 0x2A,
                                0x6A, 0xEA, 0xFB};
  unsigned n = 0;
  for (unsigned op = 0; op < 256; op++) {
    s_ram[0x1000] = (uint8_t)op;
    const bool is = snes_idle_cycle_reads_for_interrupt(0x7E1000);
    bool want = false;
    for (unsigned i = 0; i < sizeof yes; i++) want |= yes[i] == op;
    assert(is == want);   /* XBA, PHA, WAI, STP, REP, SEP, branches, ... keep their cycles */
    n += is;
  }
  assert(n == 31);
  puts("idle cycle reads for an interrupt: the 31 implied/accumulator opcodes PASS");
  /* Width and address forms (bsnes: a 16-bit access ends on EA+1, a 16-bit RMW on EA, pushes at S+1, pulls at S). */
  g_cpu.emulation = 0;
  g_cpu.m_flag = 0; g_cpu.x_flag = 0;
  g_cpu.DB = 0;
  assert(at((const uint8_t[]){0xAD, 0xFF, 0x1F}, 3, 0) == 6);               /* high byte in $2000 */
  g_cpu.m_flag = 1;
  assert(at((const uint8_t[]){0xAD, 0xFF, 0x1F}, 3, 0) == 8);               /* LDA.b $1FFF */
  g_cpu.m_flag = 0;
  assert(at((const uint8_t[]){0xEE, 0xFF, 0x1F}, 3, 0) == 8);               /* INC.w: low byte last */
  assert(at((const uint8_t[]){0xA9, 0xFF, 0xFF}, 3, 0x7E1003) == 8);        /* LDA #.w */
  g_cpu.x_flag = 1;
  assert(at((const uint8_t[]){0xAE, 0xFF, 0x1F}, 3, 0) == 8);               /* LDX.b $1FFF */
  g_cpu.x_flag = 0;
  assert(at((const uint8_t[]){0xAE, 0xFF, 0x1F}, 3, 0) == 6);               /* LDX.w ends in $2000 */
  g_cpu.S = 0x1FFF;                                                          /* S after the push */
  assert(at((const uint8_t[]){0x48}, 1, 0) == 6);                            /* PHA.w: last write at S+1 = $2000 */
  g_cpu.S = 0x1FFF;
  assert(at((const uint8_t[]){0x68}, 1, 0) == 8);                            /* PLA: last read at S */
  assert(at((const uint8_t[]){0x4C, 0x00, 0x20}, 3, 0) == 8);                /* JMP abs: operand fetch in WRAM */
  assert(at((const uint8_t[]){0x5C, 0, 0, 0x80}, 4, 0) == 8);                /* JML long: 3rd operand byte */
  g_cpu.emulation = 0;
  puts("last cycle: M/X widths, straddles, RMW, pushes, jumps PASS");
  return 0;
}
