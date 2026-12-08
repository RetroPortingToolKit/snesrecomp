/* Multiply/divide latency ($4202-$4206 -> $4214-$4217) at the access's own
 * clock. A step runs per 6 clocks; a read sees the steps that finished before
 * its cycle (elapsed/6 - 1), a write one more. Accesses with no known clock
 * settle the operation at once. */
#define rtl_cpu_master_now harness_rtl_cpu_master_now
#define interp_bridge_access_lead harness_interp_bridge_access_lead
#define main hdma_harness_main
#include "hdma_timing_test.c"
#undef main
#undef rtl_cpu_master_now
#undef interp_bridge_access_lead
#ifdef NDEBUG
#undef NDEBUG
#endif
#include <assert.h>

static uint64_t s_now;
static int s_exact = 1;
uint64_t rtl_cpu_master_now(void) { return s_now; }
uint32_t interp_bridge_access_lead(uint16_t adr, uint32_t fallback) {
  (void)adr;
  return s_exact ? 2u : fallback;
}

static uint16_t rdmpy(Snes *s, uint64_t at) {
  s_now = at;
  uint8_t lo = snes_readReg(s, 0x4216);
  return (uint16_t)(lo | snes_readReg(s, 0x4217) << 8);
}
static uint16_t rddiv(Snes *s, uint64_t at) {
  s_now = at;
  uint8_t lo = snes_readReg(s, 0x4214);
  return (uint16_t)(lo | snes_readReg(s, 0x4215) << 8);
}
static void wr(Snes *s, uint64_t at, uint16_t adr, uint8_t v) {
  s_now = at;
  snes_writeReg(s, adr, v);
}
/* A read `k` steps after the write at clock 1000 sees k steps once k >= 1:
 * the cycle right after the write sees none. */
#define AT(k) (1000u + 6u * ((k) + 1u))

int main(void) {
  Snes s = {0};
  Dma dma = {0};
  s.dma = &dma;
  s.hdmaBeamOff = true;

  /* Multiply $12 * $34 (= $03A8). RDDIV starts as B:A = $3412; each step
   * adds the shifted B to RDMPY when RDDIV's low bit is set, then shifts
   * RDDIV right. After eight steps RDDIV holds B. */
  wr(&s, 900, 0x4202, 0x12);
  wr(&s, 1000, 0x4203, 0x34);
  const Snes started = s;
  static const uint16_t mpy[9] = {0x0000, 0x0000, 0x0068, 0x0068, 0x0068,
                                  0x03a8, 0x03a8, 0x03a8, 0x03a8};
  static const uint16_t mdiv[9] = {0x3412, 0x1a09, 0x0d04, 0x0682, 0x0341,
                                   0x01a0, 0x00d0, 0x0068, 0x0034};
  for (unsigned k = 0; k <= 8; ++k) {
    Snes t = started;
    assert(rdmpy(&t, AT(k)) == mpy[k]);
    assert(rddiv(&t, AT(k)) == mdiv[k]);
  }
  /* The cycle right after the write sees no step. */
  {
    Snes t = started;
    assert(rdmpy(&t, 1006) == 0 && rddiv(&t, 1006) == 0x3412);
  }
  assert(rdmpy(&s, 100000) == 0x03a8 && rddiv(&s, 100000) == 0x34);

  /* A $4203 write while it runs only clears RDMPY and does not restart. A
   * write at step 3 adds its own cycle's step; the remaining steps then
   * build RDMPY from zero. */
  {
    Snes t = started;
    wr(&t, 1002 + 6 * 3, 0x4203, 0x77);
    assert(rddiv(&t, 100000) == 0x34);
    assert(rdmpy(&t, 100000) == 0x0340);   /* the five steps after the clear */
    wr(&t, 100100, 0x4203, 0x02);          /* idle again: starts */
    assert(rdmpy(&t, 100100 + 6 * 9) == 0x24 && rddiv(&t, 100100 + 6 * 9) == 0x02);
  }

  /* Divide $0064 / 7 = 14 r 2. RDMPY takes the dividend at the write; RDDIV
   * (holding $34 from the multiply) shifts left a bit per step with the
   * quotient bit shifted in, so its old bits leave over the 16 steps. */
  wr(&s, 5000, 0x4204, 0x64);
  wr(&s, 5000, 0x4205, 0x00);
  wr(&s, 5000, 0x4206, 0x07);
  const Snes divstarted = s;
  static const uint16_t dmpy[17] = {0x64, 0x64, 0x64, 0x64, 0x64, 0x64, 0x64, 0x64, 0x64,
                                    0x64, 0x64, 0x64, 0x64, 0x2c, 0x10, 0x02, 0x02};
  static const uint16_t ddiv[17] = {0x0034, 0x0068, 0x00d0, 0x01a0, 0x0340, 0x0680,
                                    0x0d00, 0x1a00, 0x3400, 0x6800, 0xd000, 0xa000,
                                    0x4000, 0x8001, 0x0003, 0x0007, 0x000e};
  for (unsigned k = 0; k <= 16; ++k) {
    Snes t = divstarted;
    uint64_t at = 5000 + 6 * (k + 1);
    assert(rdmpy(&t, at) == dmpy[k]);
    assert(rddiv(&t, at) == ddiv[k]);
  }
  assert(rddiv(&s, 6000) == 14 && rdmpy(&s, 6000) == 2);

  /* Divide by zero: every step sets a quotient bit and subtracts nothing. */
  wr(&s, 7000, 0x4204, 0xcd);
  wr(&s, 7000, 0x4205, 0xab);
  wr(&s, 7000, 0x4206, 0x00);
  {
    Snes t = s;
    assert(rdmpy(&t, 7006) == 0xabcd && rddiv(&t, 7006) == 0x000e);
    t = s;
    assert(rddiv(&t, 7000 + 6 * 5) == 0x00ef && rdmpy(&t, 7000 + 6 * 5) == 0xabcd);
  }
  assert(rddiv(&s, 7000 + 6 * 17) == 0xffff && rdmpy(&s, 7000 + 6 * 17) == 0xabcd);

  /* A $4206 write while a divide runs reloads RDMPY with the dividend as it
   * stands and does not restart: the first divide finishes with the reloaded dividend ($1099). */
  wr(&s, 8000, 0x4204, 0x00);
  wr(&s, 8000, 0x4205, 0x10);
  wr(&s, 8000, 0x4206, 0x02);
  wr(&s, 8002 + 6 * 2, 0x4204, 0x99);
  wr(&s, 8002 + 6 * 2, 0x4206, 0x03);
  assert(rdmpy(&s, 8002 + 6 * 2 + 6) == 0x1099);
  assert(rddiv(&s, 90000) == 0x084c && rdmpy(&s, 90000) == 0x0001);

  /* No access clock (compiled code): the operation completes at the write. */
  s_exact = 0;
  wr(&s, 20000, 0x4202, 0x56);
  wr(&s, 20000, 0x4203, 0x78);
  assert(rdmpy(&s, 20000) == 0x2850 && rddiv(&s, 20000) == 0x78);
  wr(&s, 20000, 0x4204, 0x00);
  wr(&s, 20000, 0x4205, 0x01);
  wr(&s, 20000, 0x4206, 0x10);
  assert(rddiv(&s, 20000) == 16 && rdmpy(&s, 20000) == 0);
  /* A clockless access settles an operation an exact one started. */
  s_exact = 1;
  wr(&s, 30000, 0x4202, 0x03);
  wr(&s, 30000, 0x4203, 0x05);
  s_exact = 0;
  assert(rdmpy(&s, 30000) == 15 && rddiv(&s, 30000) == 5);

  puts("muldiv latency: partial multiply/divide values, busy writes, settle PASS");
  return 0;
}
