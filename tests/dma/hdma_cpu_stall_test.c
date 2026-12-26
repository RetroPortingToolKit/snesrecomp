/* Real dma.c + snes.c CPU synchronization. Only unrelated peripherals are
 * stubbed by the established HDMA fixture. No field-start pricing snapshot. */
#define main hdma_peripheral_fixture_main
#include "hdma_timing_test.c"
#undef main

#ifdef SNES_TEST_OLD_BASELINE
#define snes_sync_master_clock_parked snes_sync_master_clock
#define snes_sync_master_clock_boundary snes_sync_master_clock
#endif

static unsigned failures;
static uint64_t charged;
#define CHECK(test, message) do { failures += check((test), (message)); } while (0)

/* Same clock ownership as SnesInit's real hook, including its eager sync.
 * The outer observer must suppress recursion and retain pending IRQ debt. */
static void charge_cpu(Snes *snes, uint64_t clocks) {
  charged += clocks;
  g_cpu.master_cycles += clocks;
  snes_sync_master_clock(snes, g_cpu.master_cycles);
}

static void setup(Snes *s, Dma *d) {
  memset(s, 0, sizeof(*s)); memset(d, 0, sizeof(*d));
  memset(ram, 0, sizeof(ram)); memset(ppu_regs, 0, sizeof(ppu_regs));
  memset(&g_cpu, 0, sizeof(g_cpu));
  d->snes = s; s->dma = d; s->ram = ram;
  s->vPos = 20; s->beamMasterLast = g_cpu.master_cycles = 10000;
  charged = 0; ppu_observed_machine = s; ppu_observed_writes = 0;
  snes_set_master_clock_charge_hook(charge_cpu);
}

static void channel(Dma *d, int c, uint8_t mode, uint16_t table, uint8_t target) {
  uint16_t reg = (uint16_t)(0x4300 + c * 16);
  dma_write(d, reg, mode); dma_write(d, reg + 1, target);
  dma_write(d, reg + 2, table & 255); dma_write(d, reg + 3, table >> 8);
  dma_write(d, reg + 4, 0x7e); dma_write(d, reg + 7, 0x7e);
}

static uint64_t execute(Snes *s, uint32_t clocks) {
  g_cpu.master_cycles += clocks;
  uint64_t before = g_cpu.master_cycles;
  snes_sync_master_clock(s, g_cpu.master_cycles);
  return g_cpu.master_cycles - before;
}

static uint64_t edge(Snes *s) {
  uint32_t distance = s->hPos < 1104 ? 1104u - s->hPos
                                    : 1364u - s->hPos + 1104u;
  return execute(s, distance);
}

/* Clocks from the beam to the start of line 0 (no short line here). */
static uint64_t field_start(const Snes *s) {
  return (uint64_t)(262u - s->vPos) * 1364u - s->hPos;
}

/* Walk to one clock short of snes_next_beam_stall, then one more: the CPU
 * clocks charged by the second step, or 0 if the first charged anything. */
static uint64_t stall_walk(Snes *s) {
  const uint64_t n = snes_next_beam_stall(s) - s->beamMasterLast;
  if (execute(s, (uint32_t)(n - 1)) != 0) return 0;
  return execute(s, 1);
}

/* A host edge hook that cannot place the request: the walk still defers the
 * field's set-up to its point on line 0 (a fixed 18-clock halt). */
static bool setup_hook(uint64_t trigger, uint64_t *start, uint32_t *preempted) {
  (void)trigger; (void)start; (void)preempted;
  return false;
}

int main(void) {
  Snes s; Dma d;
  setup(&s, &d);
  ram[0x100] = 0x82; ram[0x101] = 0x11; ram[0x102] = 0x22;
  channel(&d, 0, 0, 0x100, 0x26);
  dma_startDma(&d, 1, true); dma_initHdma(&d);
  CHECK(execute(&s, 1103) == 0 && !ppu_observed_writes,
        "no transfer or CPU charge before the H=1104 DMA request");
  CHECK(execute(&s, 1) == 34, "CPU observer pays one-byte live transfer work");
  CHECK(ppu_regs[0x26] == 0x11 && d.channel[0].tableAdr == 0x102,
        "live channel transferred once, with no recursive second consume");
  CHECK(ppu_observed_line == 20 && ppu_observed_h == 1104,
        "PPU transfer observes its actual beam line and edge");
  CHECK(s.hPos == 1138 && s.beamMasterLast == g_cpu.master_cycles,
        "CPU and beam both include the stall before the next instruction");
  CHECK(!s.cpuClockSyncing, "CPU observer recursion guard unwound");

  /* A CPU rewrites both channel shape and its still-live source table. The
   * next event must see four bytes and price four, not yesterday's one. */
  dma_write(&d, 0x4300, 4); dma_write(&d, 0x430a, 0x81);
  ram[0x102] = 0x55; ram[0x103] = 0x66;
  ram[0x104] = 0x77; ram[0x105] = 0x88; ram[0x106] = 0;
  CHECK(edge(&s) == 58, "mid-field channel mode changes actual stall work");
  CHECK(ppu_regs[0x26] == 0x55 && ppu_regs[0x27] == 0x66 &&
        ppu_regs[0x28] == 0x77 && ppu_regs[0x29] == 0x88 &&
        d.channel[0].tableAdr == 0x107 && d.channel[0].terminated,
        "mid-field table writes and terminal descriptor are consumed live");
  CHECK(edge(&s) == 0, "terminated channels do not continue taxing the CPU");

  /* Late enable: the first slot fetches an indirect descriptor only. Then a
   * mid-field pointer rewrite changes the next reload and following payload. */
  channel(&d, 1, 0x40, 0x200, 0x2a);
  ram[0x200] = 0x81; ram[0x201] = 0; ram[0x202] = 4;
  ram[0x203] = 0x81; ram[0x204] = 0; ram[0x205] = 5; ram[0x206] = 0;
  ram[0x400] = 0xa1; ram[0x600] = 0xb2;
  dma_startDma(&d, 3, true);
  unsigned writes = ppu_observed_writes;
  CHECK(edge(&s) == 42 && ppu_observed_writes == writes,
        "late indirect enable prices descriptor/address reads without payload");
  ram[0x205] = 6;
  CHECK(edge(&s) == 50 && ppu_regs[0x2a] == 0xa1 && d.channel[1].size == 0x600,
        "indirect reload prices and reads the changed live pointer");
  /* The line also reloads a terminating counter: an indirect channel still reads the first address byte
   * (8) when it is the last live channel (bsnes hdmaReload, MiSTer HDS_INIT_IND). */
  CHECK(edge(&s) == 34 + 8 && ppu_regs[0x2a] == 0xb2 && d.channel[1].terminated,
        "next line transfers from the changed indirect source");

  setup(&s, &d);
  ram[0x100] = 2; ram[0x101] = 0x33; ram[0x102] = 0;
  channel(&d, 0, 0, 0x100, 0x26);
  dma_startDma(&d, 1, true); dma_initHdma(&d);
  CHECK(edge(&s) == 34, "non-repeat table transfers its first line");
  writes = ppu_observed_writes;
  CHECK(edge(&s) == 26 && ppu_observed_writes == writes,
        "non-repeat hold line pays channel slot but transfers no bytes");

  setup(&s, &d);
  ram[0x100] = 0x81; ram[0x101] = 0x44; ram[0x102] = 0;
  channel(&d, 0, 0, 0x100, 0x26);
  dma_startDma(&d, 1, true); dma_initHdma(&d);
  s.hPos = 1090;
  g_cpu.master_cycles += 14;
  uint64_t parked = g_cpu.master_cycles;
  snes_sync_master_clock_parked(&s, parked);
  CHECK(ppu_regs[0x26] == 0x44 && charged == 0 && g_cpu.master_cycles == parked && s.hPos == 1104,
        "WAI/idle physical time executes HDMA without charging waiting twice");

  setup(&s, &d);
  ram[0x100] = 0x81; ram[0x101] = 0x44; ram[0x102] = 0;
  channel(&d, 0, 0, 0x100, 0x26);
  dma_startDma(&d, 1, true); dma_initHdma(&d);
  s.hPos = 1090; s.hIrqEnabled = true; s.hTimer = 277; /* H=(277+1)*4=1112 */
  CHECK(execute(&s, 14) == 34 && s.inIrq && s.hPos == 1113,
        "IRQ during HDMA stall latches without dropping CPU clocks or debt");
  CHECK(g_cpu.master_cycles - s.beamMasterLast == 25 && charged == 34,
        "IRQ preemption retains the remaining physical-time debt");
  s.hIrqEnabled = false; s.inIrq = false;
  snes_sync_master_clock(&s, g_cpu.master_cycles);
  CHECK(s.hPos == 1138 && s.beamMasterLast == g_cpu.master_cycles && charged == 34 &&
        ppu_observed_writes == 1, "resume pays debt without another transfer or CPU charge");

  setup(&s, &d);
  ram[0x100] = 0x81; ram[0x101] = 0x44; ram[0x102] = 0;
  channel(&d, 0, 0, 0x100, 0x26);
  dma_startDma(&d, 1, true); dma_initHdma(&d);
  s.hPos = 1090; g_cpu.master_cycles += 14;
  uint64_t boundary = g_cpu.master_cycles;
  snes_sync_master_clock_boundary(&s, boundary);
  CHECK(charged == 34 && s.hPos == 1104 && g_cpu.master_cycles == boundary + 34,
        "field-boundary settlement charges work without walking past the boundary");
  snes_sync_master_clock(&s, g_cpu.master_cycles);
  CHECK(s.hPos == 1138 && charged == 34 && ppu_observed_writes == 1,
        "next CPU observer consumes carried field debt exactly once");

  setup(&s, &d);
  s.vPos = 261; s.hPos = 1360;
  ram[0x100] = 0x81; ram[0x101] = 0x44; ram[0x102] = 0;
  channel(&d, 0, 0, 0x100, 0x26); dma_startDma(&d, 1, true);
  CHECK(execute(&s, 4) == 26 && s.vPos == 0 && s.hPos == 26 && d.channel[0].tableAdr == 0x101,
        "field initialization charges the actual descriptor read");
  /* snes_next_beam_stall against the real walk: a walk to one clock short of
   * it charges nothing, the clock after it charges the CPU. Compiled code
   * walks the beam at a boundary only once its clock reaches that point, and
   * idle fast-forward skips up to it. */
  setup(&s, &d);
  ram[0x100] = 0x82; ram[0x101] = 0x11; ram[0x102] = 0x22; ram[0x103] = 0;
  channel(&d, 0, 0, 0x100, 0x26);
  dma_startDma(&d, 1, true); dma_initHdma(&d);
  s.hPos = 1000;
  CHECK(snes_next_beam_stall(&s) == s.beamMasterLast + 104, "next stall: this line's HDMA point");
  CHECK(snes_next_beam_point(&s) == snes_next_beam_stall(&s), "the bound is the point itself");
  CHECK(stall_walk(&s) == 34, "nothing before it, the transfer at it");
  CHECK(snes_next_beam_stall(&s) == s.beamMasterLast + 1364 - 1138 + 1104,
        "a channel still transferring: the next line's HDMA point");
  CHECK(stall_walk(&s) > 0, "the walk charges it there");
  CHECK(d.channel[0].terminated, "the table has ended");
  CHECK(snes_next_beam_stall(&s) == s.beamMasterLast + field_start(&s),
        "terminated channel: nothing until the field's set-up");
  CHECK(stall_walk(&s) > 0 && s.vPos == 0, "the set-up at the start of line 0 charges it");
  s.vPos = 230; s.hPos = 500;
  CHECK(snes_next_beam_stall(&s) == s.beamMasterLast + field_start(&s),
        "vblank: the field's set-up, not the next line");
  CHECK(snes_next_beam_point(&s) == s.beamMasterLast + 1364 - 500,
        "the per-instruction bound stops at the next line, before it");
  CHECK(stall_walk(&s) > 0 && s.vPos == 0, "vblank walk charges only at the field start");
  s.vPos = 224; s.hPos = 1200;
  CHECK(snes_next_beam_stall(&s) == s.beamMasterLast + field_start(&s),
        "after the last visible line's point: the field's set-up");
  d.channel[0].hdmaActive = false;
  CHECK(snes_next_beam_stall(&s) == UINT64_MAX, "no channel enabled: no stall ahead");
  CHECK(execute(&s, 2 * 357368) == 0, "and a field-long walk charges nothing");
  d.channel[0].hdmaActive = true;
  s.vPos = 261; s.hPos = 1360;
  CHECK(snes_next_beam_stall(&s) == s.beamMasterLast + 4, "the field's HDMA set-up at its start");
  /* A host that places the CPU's bus cycles (the edge hook) takes the field's
   * HDMA set-up at H = 12 + (line 0's start clock & 7), not at the line start:
   * with the beam already on line 0, before that point, the stall is still
   * ahead. A bound that looked at the next line's point instead would let an
   * idle skip run across it, and the CPU would pay it at the end of the skip
   * rather than at the instruction boundary the spinning loop pays it. */
  g_snes_hdma_edge_hook = setup_hook;
  setup(&s, &d);
  s.vPos = 261; s.hPos = 1360;
  ram[0x100] = 0x81; ram[0x101] = 0x44; ram[0x102] = 0;
  channel(&d, 0, 0, 0x100, 0x26); dma_startDma(&d, 1, true);
  CHECK(execute(&s, 10) == 0 && s.vPos == 0 && s.hPos == 6,
        "the set-up is not charged before its point on line 0");
  {
    const uint64_t line0 = s.beamMasterLast - 6u;
    const uint64_t point = line0 + 12u + (line0 & 7u);
    CHECK(snes_next_beam_stall(&s) == point, "next stall: the pending set-up on line 0");
    CHECK(snes_next_beam_point(&s) == point, "the per-instruction bound stops there too");
    CHECK(stall_walk(&s) > 0, "the walk charges it at that clock and not before");
    CHECK(snes_next_beam_stall(&s) > s.beamMasterLast, "once charged, the next stall is later");
  }
  g_snes_hdma_edge_hook = NULL;
  s.hdmaBeamOff = true;
  CHECK(snes_next_beam_stall(&s) == UINT64_MAX && snes_next_beam_point(&s) == UINT64_MAX,
        "no beam-owned HDMA: no stall ahead");
  snes_set_master_clock_charge_hook(NULL);
  if (failures) return 1;
  puts("HDMA CPU observer: PASS live modes/tables/indirect reload, termination, WAI, IRQ debt and init");
  return 0;
}
