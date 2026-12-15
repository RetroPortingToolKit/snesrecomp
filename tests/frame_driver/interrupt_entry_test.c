/* Hardware interrupt entry in the beam frame driver's exact rules
 * (SNESRECOMP_BEAM_EXACT=1), against the real beam (snes.c) with a scripted
 * CPU, as in exact_rules_test.c. DRAM refresh and the short line are off.
 *
 *  - cpu_interrupt_entry_clocks prices each cycle of the sequence by the
 *    region it accesses (bsnes wdc65816/instruction.cpp:1-14, CPU::read and
 *    CPU::write in cpu-memory.cpp): a read at the resume PC, one internal
 *    cycle (6), PB (native mode only), PCH, PCL and P pushed, the two vector
 *    bytes. 8 cycles native, 7 in emulation mode, whose vectors are
 *    $FFFA/$FFFE (cpu.cpp:54,60).
 *  - The driver charges those clocks for an IRQ it takes.
 *  - The driver asks the bridge which I the last instruction's interrupt poll
 *    saw (interp_bridge_irq_poll_i): right after CLI a pending IRQ waits for
 *    one more instruction; right after SEI a pending one is still taken. */
#define main hdma_harness_main
#include "../dma/hdma_timing_test.c"
#undef main
#include "../../runner/src/beam_frame_driver.c"
#include "driver_link_stubs.h"
/* The compiled-code oracle (snes/aot_oracle.c) is not linked here: off. */
bool aot_oracle_frame(const AotOracleFrameOps *ops) { (void)ops; return false; }
/* The bridge's event deadline (interp_bridge.c): this scripted CPU has none. */
void interp_bridge_set_event_deadline(uint64_t master_clock) { (void)master_clock; }
#include <assert.h>
#include <stdlib.h>
#include "snes_cycles.h"

Snes *g_snes;
uint8 g_memsel;
void (*g_interp_bridge_pc_hook)(uint32_t pc24, int m_flag, int x_flag);

void cart_sync_coprocessors(Cart *cart, uint64_t master_clock) { (void)cart; (void)master_clock; }
int cx4_irq_pending(const Cx4 *cx4) { (void)cx4; return 0; }
bool sa1_cpu_irq_pending(const Sa1 *sa1) { (void)sa1; return false; }
void cpu_write8(CpuState *cpu, uint8 bank, uint16 addr, uint8 v) { (void)cpu; (void)bank; (void)addr; (void)v; }
void ppu_runLine(Ppu *ppu, int line) { (void)ppu; (void)line; }
void ppu_rasterBegin(Ppu *ppu) { (void)ppu; }
void ppu_rasterBeginPicture(Ppu *ppu) { (void)ppu; }
bool ppu_rasterReplayReady(void) { return true; }
void ppu_renderRasterLine(Ppu *ppu, int line) { (void)ppu; (void)line; }
void ppu_rasterRenderBegin(Ppu *ppu) { (void)ppu; }
void ppu_rasterRenderEnd(Ppu *ppu) { (void)ppu; }
int ppu_rasterTakeHdmaen(uint8_t *out) { (void)out; return 0; }
void ppu_rasterApplyLine(Ppu *ppu, int line) { (void)ppu; (void)line; }
void snes_refresh_charge(void) {}
void snes_refresh_exempt(void) {}
unsigned snes_last_cycle_clocks(uint32_t pc24, uint32_t next_pc24) { (void)pc24; (void)next_pc24; return 8; }
/* Set by a test: the instruction just run ends in an internal cycle that an interrupt turns into an opcode read. */
static bool s_last_is_implied;
bool snes_idle_cycle_reads_for_interrupt(uint32_t pc24) { (void)pc24; return s_last_is_implied; }
uint32_t cpu_region_speed(uint32_t adr) { return (uint32_t)snes_region_speed(adr, g_memsel); }

/* The bridge's poll record (interp_bridge.c): the I the last instruction's
 * poll saw, valid while the cycle count has not moved on. */
static uint64_t s_poll_cycles = UINT64_MAX;
static uint8 s_poll_i;
uint8 interp_bridge_irq_poll_i(const CpuState *cpu) {
  return cpu->cycles == s_poll_cycles ? s_poll_i : cpu->_flag_I;
}
void interp_bridge_irq_poll_reset(void) { s_poll_cycles = UINT64_MAX; }

/* The scripted CPU: 8-clock, 2-cycle instructions from the entry PC. Like the
 * bridge it stops at the first boundary (after at least one instruction) at
 * which the IRQ line is up and the poll saw I clear, or at the deadline. */
static uint64_t s_bridge_deadline;
static uint32_t s_pc;
static int s_insns;
void interp_bridge_set_master_deadline(uint64_t master_clock) { s_bridge_deadline = master_clock; }
void interp_bridge_set_irq_deadline(uint64_t (*hook)(void)) { (void)hook; }
int interp_bridge_run_until_quiescent(CpuState *cpu, uint32_t entry_pc24) {
  if (entry_pc24 == 0) return 0;
  s_pc = entry_pc24;
  do {
    if (g_interp_bridge_pc_hook) g_interp_bridge_pc_hook(s_pc, 1, 1);
    cpu->master_cycles += 8;
    cpu->cycles += 2;
    s_pc++;
    s_insns++;
    if (g_snes->inIrq && !interp_bridge_irq_poll_i(cpu)) break;
  } while (s_bridge_deadline && cpu->master_cycles < s_bridge_deadline);
  return 0;
}

/* The IRQ handler: records where and when it was entered, acknowledges. */
static uint64_t s_irq_master, s_irq_cycles;
static uint32_t s_irq_resume;
static uint16_t s_irq_s;
static int s_irqs, s_irq_insns;
int interp_bridge_run_interrupt(CpuState *cpu, uint32_t entry_pc24) {
  (void)entry_pc24;
  s_irqs++;
  s_irq_master = cpu->master_cycles;
  s_irq_cycles = cpu->cycles;
  s_irq_resume = s_resume_pc;   /* the driver's: the frame it pushed */
  s_irq_s = cpu->S;
  s_irq_insns = s_insns;
  g_snes->inIrq = false;
  cpu->_flag_I = 0;   /* its RTI */
  return 0;
}
uint32_t interp_bridge_lle_resume_pc(void) { return s_pc; }
int interp_bridge_lle_took_wai(void) { return 0; }

static uint64_t s_entry_master, s_entry_cycles;
static uint16_t s_entry_s;
static void on_entry(bool nmi) {
  (void)nmi;
  s_entry_master = g_cpu.master_cycles;
  s_entry_cycles = g_cpu.cycles;
  s_entry_s = g_cpu.S;
}
static const SnesBeamFrameHooks s_test_hooks = { .interrupt_entry = on_entry };

static uint32_t entry(int emulation, uint16_t s, uint32_t pc24, int nmi) {
  CpuState cpu;
  memset(&cpu, 0, sizeof cpu);
  cpu.emulation = (uint8)emulation;
  cpu.S = s;
  return cpu_interrupt_entry_clocks(&cpu, pc24, cpu_interrupt_vector_address(&cpu, nmi));
}

/* One field from V=0 H=0 with the IRQ line up from the start. `poll` is the
 * I the last instruction's poll saw (-1: no record, the live I). */
static void run_irq_field(int emulation, uint32_t pc, uint8 live_i, int poll) {
  static uint64_t clock = 1000000;
  clock += 2 * 357368;
  g_snes->vPos = 0; g_snes->hPos = 0; g_snes->beamMasterLast = clock;
  g_cpu.master_cycles = clock;
  g_cpu.cycles = 5000;
  g_cpu.emulation = (uint8)emulation;
  g_cpu.S = emulation ? 0x01FF : 0x1FFF;
  g_cpu._flag_I = live_i;
  if (poll >= 0) { s_poll_cycles = g_cpu.cycles; s_poll_i = (uint8)poll; }
  else s_poll_cycles = UINT64_MAX;
  g_snes->nmiEnabled = false;
  g_snes->inIrq = true;
  s_irqs = 0; s_insns = 0;
  snes_beam_frame_driver_set_position(pc, false);
  snes_beam_frame_driver_run_frame();
}

int main(void) {
  setenv("SNESRECOMP_BEAM_EXACT", "1", 1);
  setenv("SNESRECOMP_REFRESH_AT_BEAM", "0", 1);
  setenv("SNESRECOMP_SHORT_LINE", "0", 1);
  setenv("SNESRECOMP_RESET_CLOCK", "0", 1);
  static Snes snes;
  static Dma dma;
  static Ppu ppu;
  snes.dma = &dma;
  snes.ppu = &ppu;
  g_snes = &snes;
  g_ppu = &ppu;
  g_interp_apu_driving = 1;

  /* The sequence's price. Stack in WRAM, vectors in bank $00 ROM (8). */
  g_memsel = 0;
  assert(entry(0, 0x1FFF, 0x808000, 0) == 8 + 6 + 4 * 8 + 2 * 8);   /* slow ROM: 62 */
  assert(entry(0, 0x1FFF, 0x7E2000, 0) == 62);                      /* WRAM */
  assert(entry(0, 0x1FFF, 0x002100, 0) == 6 + 6 + 4 * 8 + 2 * 8);   /* I/O: 60 */
  g_memsel = 1;
  assert(entry(0, 0x1FFF, 0x808000, 1) == 6 + 6 + 4 * 8 + 2 * 8);   /* FastROM: 60 */
  assert(entry(0, 0x1FFF, 0x008000, 1) == 62);                      /* bank $00 is never fast */
  assert(entry(1, 0x01FF, 0x808000, 0) == 6 + 6 + 3 * 8 + 2 * 8);   /* emulation: 52 */
  g_memsel = 0;
  assert(entry(1, 0x01FF, 0x008000, 0) == 8 + 6 + 3 * 8 + 2 * 8);   /* emulation: 54 */
  /* Emulation mode keeps S in page 1: $0101 -> $0100 -> $01FF, all WRAM. */
  assert(entry(1, 0x0101, 0x008000, 0) == 54);
  /* A native stack at $0001 runs down into bank $00 ROM: still 8 each. */
  assert(entry(0, 0x0001, 0x008000, 0) == 62);
  { CpuState c; memset(&c, 0, sizeof c);
    assert(cpu_interrupt_entry_cycles(&c) == 8);
    assert(cpu_interrupt_vector_address(&c, 1) == 0xFFEA && cpu_interrupt_vector_address(&c, 0) == 0xFFEE);
    c.emulation = 1;
    assert(cpu_interrupt_entry_cycles(&c) == 7);
    assert(cpu_interrupt_vector_address(&c, 1) == 0xFFFA && cpu_interrupt_vector_address(&c, 0) == 0xFFFE); }
  puts("entry clocks: native 62 slow / 60 fast, emulation 54 / 52, 8 / 7 cycles PASS");

  snes_beam_frame_driver_set_hooks(&s_test_hooks);

  /* I clear, no record: the IRQ is taken before any instruction runs, and the
   * driver charges the priced sequence (slow ROM PC, WRAM stack: 62). */
  run_irq_field(0, 0x808000, 0, -1);
  assert(s_irqs == 1 && s_irq_insns == 0 && s_irq_resume == 0x808000);
  assert(s_irq_master - s_entry_master == 62 && s_irq_cycles - s_entry_cycles == 8);
  assert(s_entry_s - s_irq_s == 4);
  /* FastROM PC: 60. */
  g_memsel = 1;
  run_irq_field(0, 0x808000, 0, -1);
  assert(s_irqs == 1 && s_irq_master - s_entry_master == 60);
  g_memsel = 0;
  /* Emulation mode: 7 cycles, 54 clocks, PB not pushed. */
  run_irq_field(1, 0x008000, 0, -1);
  assert(s_irqs == 1 && s_irq_master - s_entry_master == 54 &&
         s_irq_cycles - s_entry_cycles == 7 && s_entry_s - s_irq_s == 3);
  puts("IRQ entry charged per region, native and emulation PASS");

  /* The last instruction was CLI: its poll saw I set. One more instruction
   * runs, then the IRQ is taken after it. */
  run_irq_field(0, 0x808000, 0, 1);
  assert(s_irqs == 1 && s_irq_insns == 1 && s_irq_resume == 0x808001);
  /* The last instruction was SEI: its poll saw I clear, so the IRQ pending
   * there is taken although I is now set. */
  run_irq_field(0, 0x808000, 1, 0);
  assert(s_irqs == 1 && s_irq_insns == 0 && s_irq_resume == 0x808000);
  /* I set, no record: masked for the whole field. */
  run_irq_field(0, 0x808000, 1, -1);
  assert(s_irqs == 0);
  g_snes->inIrq = false;
  puts("IRQ after CLI one instruction later, after SEI still taken PASS");

  /* The last instruction was implied (here CLI's successor): its internal cycle read the next opcode, so the
   * entry is later by the region's speed - 6: 2 from SlowROM, none from FastROM or I/O. */
  s_last_is_implied = true;
  run_irq_field(0, 0x808000, 0, 1);
  assert(s_irqs == 1 && s_irq_insns == 1 && s_irq_resume == 0x808001);
  assert(s_irq_master - s_entry_master == 62 + 2);
  g_memsel = 1;
  run_irq_field(0, 0x808000, 0, 1);
  assert(s_irqs == 1 && s_irq_master - s_entry_master == 60);   /* FastROM resume: 6 either way */
  g_memsel = 0;
  s_last_is_implied = false;
  run_irq_field(0, 0x808000, 0, 1);
  assert(s_irqs == 1 && s_irq_master - s_entry_master == 62);   /* any other instruction: unchanged */
  puts("an interrupt after an implied instruction reads the next opcode PASS");

  return 0;
}
