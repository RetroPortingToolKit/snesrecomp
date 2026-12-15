/* A 16-bit store to the APU ports on the master-clock APU timeline: the low
 * byte reaches the SPC at the access's clock, the high byte one bus access
 * later, for compiled code (instruction-wide lead) and for the interpreter
 * (per-byte leads). Whole-program LTO omits unrelated host entry points. */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "../runner/src/common_rtl.c"
#include "../runner/src/snes/dsp_shadow.h"
void RtlApuLock(void) {}
void RtlApuUnlock(void) {}
SpcPlayer *g_spc_player;
Snes *g_snes;
CpuState g_cpu;
int snes_frame_counter;
uint64_t g_apu_timer0_total_ticks;
DspShadow *dsp_shadow_create(void) { return NULL; }
void snes_sync_master_clock(Snes *snes, uint64_t master) { (void)snes; (void)master; }
int snes_runahead_active(void) { return 0; }
void snes_catchupApu(Snes *snes) { (void)snes; }
bool snes_refresh_at_beam(void) { return false; }
uint32_t snes_refresh_stall(const Snes *snes, uint64_t start, uint32_t lead) {
  (void)snes; (void)start; (void)lead; return 0;
}
void snes_refresh_charge(void) {}
void snes_refresh_rule_changed(void) {}
void ppu_write(Ppu *ppu, uint8_t adr, uint8_t val) {
  (void)ppu; (void)adr; (void)val;
  assert(!"APU-only fixture reached a PPU write");
}
uint64_t snes_next_refresh(const Snes *snes, uint64_t after) { (void)snes; return after; }
/* Region speed of a bank-0 $2100-$3FFF access (cpu_state.c cpu_region_speed). */
uint32_t cpu_region_speed(uint32_t adr) { (void)adr; return 6; }

/* The interpreter reports each byte's own lead while one of its accesses runs;
 * the stub plays that role when `interp_lo` is set. */
static bool interp_on;
static uint32_t interp_lo;
uint32_t interp_bridge_access_lead(uint16_t adr, uint32_t fallback) {
  if (!interp_on) return fallback;
  if (adr == 0x2140) return interp_lo;
  if (adr == 0x2141) return interp_lo + 6;
  return fallback;
}

static Snes machine;
static Apu *apu;
static const uint32_t kLead = 8;
static const uint32_t kBusAccess = 6; /* a $21xx access: 6 master clocks (bsnes memory.cpp:74-78) */

static void restart(uint64_t master) {
  apu_reset(apu);
  apu_clearPortQueue(apu);
  memset(apu->inPorts, 0, sizeof(apu->inPorts));
  s_apu_spc_offset = 0;
  g_cpu.master_cycles = master;
  RtlApuUseMasterClock(true, kLead);
}

/* Targets (SPC cycle) of the queued port 0 and port 1 writes, in queue order. */
static void queued(uint8_t port_a, uint8_t port_b, uint64_t *ta, uint64_t *tb) {
  assert(apu_portQueueDepth(apu) == 2);
  const ApuPortWrite *a = &apu->portQueue[apu->portQHead & (APU_PORT_QUEUE_LEN - 1)];
  const ApuPortWrite *b = &apu->portQueue[(apu->portQHead + 1) & (APU_PORT_QUEUE_LEN - 1)];
  assert(a->port == port_a && b->port == port_b);
  *ta = a->target_cycle; *tb = b->target_cycle;
}

/* The same two bytes as separate accesses: the low at `lead`, the high one
 * bus access later. */
static void byte_pair(uint64_t master, uint32_t lead, uint64_t *lo, uint64_t *hi) {
  restart(master);
  RtlApuUseMasterClock(true, lead);
  RtlApuWrite(0x2140, 0xBB);
  RtlApuUseMasterClock(true, lead + kBusAccess);
  RtlApuWrite(0x2141, 0xAA);
  queued(0, 1, lo, hi);
  RtlApuUseMasterClock(true, kLead);
}

static void word_targets(void) {
  unsigned apart = 0, same = 0;
  for (int pass = 0; pass < 2; ++pass) {      /* 0: compiled, 1: interpreter */
    for (uint64_t master = 1000000; master < 1000000 + 64; ++master) {
      uint64_t want_lo, want_hi, lo, hi;
      byte_pair(master, kLead, &want_lo, &want_hi);
      restart(master);
      interp_on = pass == 1; interp_lo = kLead;
      WriteRegWord(0x2140, 0xAABB);
      interp_on = false;
      queued(0, 1, &lo, &hi);
      assert(lo == want_lo && hi == want_hi);   /* low at the access, high one access later */
      assert(hi == lo || hi == lo + 1);
      if (hi == lo) ++same; else ++apart;
    }
  }
  /* 6 of ~21 master clocks per SPC cycle: both outcomes occur. */
  assert(apart > 0 && same > 0);
}

static void run_to(uint64_t cycle) {
  apu_runThroughCycle(apu, cycle, 1u << 22);
}

/* The SPC never sees the high byte before the low one: a loop that waits for
 * $F5 (high) and then reads $F4 (low) finds the new low byte at every phase.
 *   wait: mov a,$f5 ; mov x,$f4 ; cmp a,#$aa ; bne wait ; mov $11,x ; bra self */
static void low_byte_first(void) {
  static const uint8_t code[] = { 0xe4,0xf5, 0xf8,0xf4, 0x68,0xaa, 0xd0,0xf8, 0xd8,0x11, 0x2f,0xfe };
  for (uint64_t master = 1000000; master < 1000000 + 400; ++master) {
    restart(master);
    memcpy(apu->ram + 0x200, code, sizeof(code));
    apu->romReadable = false;
    apu->spc->pc = 0x200;
    apu->ram[0x11] = 0;
    WriteRegWord(0x2140, 0xAABB);
    run_to(apu->portQueue[apu->portQHead & (APU_PORT_QUEUE_LEN - 1)].target_cycle + 400);
    assert(apu->ram[0x11] == 0xBB);
  }
}

/* The classic upload handshake: wait for $F4 to change, then read $F5.
 *   wait: mov a,$f4 ; beq wait ; mov a,$f5 ; mov $0300,a ; bra self */
static void upload_handshake(void) {
  static const uint8_t code[] = { 0xe4,0xf4, 0xf0,0xfc, 0xe4,0xf5, 0xc5,0x00,0x03, 0x2f,0xfe };
  for (uint64_t master = 1000000; master < 1000000 + 64; ++master) {
    restart(master);
    memcpy(apu->ram + 0x200, code, sizeof(code));
    apu->romReadable = false;
    apu->spc->pc = 0x200;
    apu->ram[0x300] = 0;
    /* Let the loop spin on the old ports first. */
    WriteRegWord(0x2140, 0xAA01);
    run_to(apu->portQueue[apu->portQHead & (APU_PORT_QUEUE_LEN - 1)].target_cycle + 400);
    assert(apu->ram[0x300] == 0xAA);
  }
}

int main(void) {
  g_snes = &machine;
  apu = apu_init();
  machine.apu = apu;
  word_targets();
  low_byte_first();
  upload_handshake();
  puts("apu word write: ok");
  return 0;
}
