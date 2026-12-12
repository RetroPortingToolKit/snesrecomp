
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <assert.h>
#include <time.h>
#include "snes.h"
#include "cpu.h"
#include "apu.h"
#include "dma.h"
#include "ppu.h"
#include "cart.h"
#include "joypad.h"
#include "sdd1.h"
#include "variables.h"
#include "../common_rtl.h"
#include "../debug_server.h"
#include "../audio_trace.h"
#include "../cpu_trace.h"
#include "sdd1.h"
#include "../ppu_dma_trace.h"

void (*g_snes_late_nmi_hook)(void);

/* Master clocks charged for general DMA since power-on (snes.h). */
uint64_t g_snes_dma_charged;

int snes_frame_counter;
static const double apuCyclesPerMaster = (32040 * 32) / (1364 * 262 * 60.0);

/* The short scanline (SNESRECOMP_SHORT_LINE; default: on with the master-
 * clock APU timeline, RtlApuUseMasterClock). On NTSC without interlace, line
 * 240 of every other field lasts 1360 master clocks, not 1364, and has no
 * long dots (fullsnes; MesenCE SnesPpu), so fields alternate 357,368 and
 * 357,364 clocks. The first field after reset has the long line: on MesenCE
 * from power-on the Nth V=225 starts at 225 x 1364 + N x 357,366, plus 2
 * when N is odd. */
static bool snes_short_line_rule(void) {
  static int env = -2;
  if (env == -2) { const char *e = getenv("SNESRECOMP_SHORT_LINE"); env = e ? e[0] != '0' : -1; }
  extern bool rtl_apu_master_clock(void);
  return env >= 0 ? env : rtl_apu_master_clock();
}

/* Master clocks line v lasts in a field of the given parity (snes.h). */
uint32_t snes_line_clocks(const Snes *snes, uint32_t v, bool parity) {
  return v == 240u && parity && snes_short_line_rule() &&
         !(snes->ppu && PPU_interlace(snes->ppu)) ? 1360u : 1364u;
}

/* Master clocks from the beam to the start of the line `lines` lines ahead
 * (0: back to the start of its own line, as a negative modulo 2^64). */
static uint64_t snes_clocks_to_line_ahead(const Snes *snes, uint32_t lines) {
  uint64_t d = (uint64_t)lines * 1364u - snes->hPos;
  bool parity = snes->fieldParity != (snes->vPos > 240u);
  for (uint32_t a = (240u + 262u - snes->vPos) % 262u; a < lines; a += 262u, parity = !parity)
    d -= 1364u - snes_line_clocks(snes, 240u, parity);
  return d;
}

/* DRAM refresh points (SNESRECOMP_REFRESH_AT_BEAM; default: on with the
 * master-clock APU timeline). The CPU and DMA stall 40 master clocks at a
 * fixed place on every line: H = 538 - (the line's start clock & 7), 538 or
 * 534 as lines alternate (MesenCE memoryManager.dramRefreshPosition). */
bool snes_refresh_at_beam(void) {
  static int env = -2;
  if (env == -2) { const char *e = getenv("SNESRECOMP_REFRESH_AT_BEAM"); env = e ? e[0] != '0' : -1; }
  extern bool rtl_apu_master_clock(void);
  return env >= 0 ? env : rtl_apu_master_clock();
}

static void snes_beam_at_clock(const Snes *snes, uint64_t at, int64_t *h_out, int *v_out,
                               bool *short_out);

/* The first refresh point after master clock `after` (snes.h). */
uint64_t snes_next_refresh(const Snes *snes, uint64_t after) {
  int64_t h;
  int v;
  bool short_line;
  snes_beam_at_clock(snes, after + 1u, &h, &v, &short_line);
  uint64_t line = after + 1u - (uint64_t)h;
  uint64_t point = line + 538u - (line & 7u);
  if (point > after) return point;
  line += short_line ? 1360u : 1364u;
  return line + 538u - (line & 7u);
}

/* The first HDMA run point (H=1104 on a line before V=225, where the beam
 * walk runs HDMA) after master clock `after` (snes.h). */
uint64_t snes_next_hdma_master(const Snes *snes, uint64_t after) {
  int64_t h;
  int v;
  bool short_line;
  snes_beam_at_clock(snes, after + 1u, &h, &v, &short_line);
  uint64_t line = after + 1u - (uint64_t)h;
  for (int n = 0; n < 263; n++) {
    if (v < 225 && (n > 0 || h <= 1104)) return line + 1104u;
    line += short_line ? 1360u : 1364u;
    if (++v >= 262) v = 0;
    short_line = false;   /* only one line per field is short, never a visible one */
  }
  return UINT64_MAX;
}

/* Master clocks a DRAM refresh stall adds to an access made `lead` clocks
 * after the instruction that started at `start`: the stall of a refresh point
 * from the start up to the access is not yet in the clock (it is charged when
 * the instruction ends), but the access comes after it. */
uint32_t snes_refresh_stall(const Snes *snes, uint64_t start, uint32_t lead) {
  if (!snes_refresh_at_beam()) return 0;
  return snes_next_refresh(snes, start - 1u) <= start + lead ? 40u : 0u;
}

/* The beam (H in master clocks, V, whether its line is the short one) at
 * master clock `at`, either side of its last sync. */
static int s_beam_hold;
static void snes_beam_at_clock(const Snes *snes, uint64_t at, int64_t *h_out, int *v_out,
                               bool *short_out) {
  int64_t h = (int64_t)snes->hPos + (int64_t)(at - snes->beamMasterLast);
  int v = snes->vPos;
  bool parity = snes->fieldParity;
  for (int64_t len; h >= (len = snes_line_clocks(snes, (uint32_t)v, parity));) {
    h -= len;
    if (++v >= 262) { v = 0; parity = !parity; }
  }
  while (h < 0) {
    if (v) v--; else { v = 261; parity = !parity; }
    h += snes_line_clocks(snes, (uint32_t)v, parity);
  }
  *h_out = h;
  *v_out = v;
  if (short_out) *short_out = snes_line_clocks(snes, (uint32_t)v, parity) != 1364u;
}

/* bsnes irqPoll also requires that the counters 6 clocks behind the beam are not
 * both zero ("IRQs cannot trigger on the last dot of fields"). The comparator
 * reads the position 10 clocks behind, so a match 4 clocks before the end of
 * the field's last line is dropped: that line's H match at its last dot. One
 * rule for the beam walk, snes_next_irq_master and the write re-evaluation. */
static bool snes_irq_match_blocked(uint32_t v, uint32_t h_match, uint32_t line_len) {
  return v == 261u && h_match + 4u == line_len;
}

/* The H match of the short line (1360 clocks, no long dots) at HTIME 339: (339 + 1) * 4 is the line's length, so
 * the match is the clock the next line starts at (the MiSTer core's H counter compares dots, and dot 339 is the
 * last one; bsnes reaches it through its wrapped counter), with the V comparator still on the short line. Line
 * 241, H=0, is that clock. A normal line has no such match: its last dot ends at 1364, past HTIME 339's 1360. */
static bool snes_irq_short_end_match(const Snes *snes, uint32_t v, bool parity) {
  return v == 241u && snes->hIrqEnabled && SNES_IRQ_TARGET_H(snes) == 1360u &&
         (!snes->vIrqEnabled || snes->vTimer == 240u) && snes_line_clocks(snes, 240u, parity) == 1360u;
}

bool snes_irq_line_up(const Snes *snes, uint64_t now) {
  if (!snes->inIrq) return false;
  return !snes->irqMatchMaster || now >= snes->irqMatchMaster + SNES_IRQ_LINE_DELAY;
}

bool snes_next_irq_master(const Snes *snes, uint64_t now, uint64_t *out) {
  if (!snes || !out) return false;
  if (!snes->hIrqEnabled && !snes->vIrqEnabled) return false;
  /* Mirrors the match test in snes_advance_beam(): the comparator fires when
   * the beam crosses target_h on a line the V comparator accepts. */
  const uint32_t target_h = SNES_IRQ_TARGET_H(snes);
  if (target_h >= 1364u) return false;

  uint32_t h = snes->hPos;
  uint32_t v = snes->vPos;
  bool parity = snes->fieldParity;
  uint64_t delta = 0;
  for (uint32_t scanned = 0; scanned <= 262u; scanned++) {
    const uint32_t len = snes_line_clocks(snes, v, parity);
    const bool line_matches = !snes->vIrqEnabled || v == snes->vTimer;
    if (h == 0u && snes_irq_short_end_match(snes, v, parity)) {
      *out = now + delta;
      return true;
    }
    if (line_matches && target_h >= h && target_h < len &&
        !snes_irq_match_blocked(v, target_h, len)) {
      *out = now + delta + (uint64_t)(target_h - h);
      return true;
    }
    delta += len - h;
    h = 0;
    v = (v + 1u) % 262u;
    if (v == 0u) parity = !parity;
  }
  return false;
}

uint8_t snes_readReg(Snes* snes, uint16_t adr);
void snes_writeReg(Snes* snes, uint16_t adr, uint8_t val);

bool (*g_snes_dma_edge_hook)(uint16_t adr, SnesDmaEdge *edge);
bool (*g_snes_hdma_edge_hook)(uint64_t trigger, uint64_t *start, uint32_t *preempted);

/* A general DMA on the CPU's bus (bsnes CPU::dmaEdge, read for behavior):
 * from the end of the cycle after the $420B write it waits for the next
 * 8-clock boundary of the master clock (1-8 clocks: a boundary already
 * reached still costs 8), spends 8 clocks of set-up and the channels' body,
 * then waits until a whole number of preempted-speed cycles has passed since
 * it started (1 to `preempted` clocks), so the preempted cycle begins on its
 * own grid again. DRAM refresh inside the transfer (40 clocks, a multiple of
 * 8) does not count towards that tail; HDMA inside it would. */
uint64_t snes_dma_halt_clocks(uint64_t start, uint64_t body, uint32_t preempted,
                              uint64_t *startup_out, uint64_t *tail_out) {
  const uint64_t align = 8u - (start & 7u);
  const uint64_t startup = align + 8u;
  const uint64_t t = startup + body;
  const uint64_t tail = preempted ? preempted - t % preempted : 0u;
  if (startup_out) *startup_out = startup;
  if (tail_out) *tail_out = tail;
  return t + tail;
}

#if SNESRECOMP_TRACE
static void snes_trace_direct_wram_write(uint32_t off, uint8_t old, uint8_t val) {
  extern CpuState g_cpu;
  uint8_t bank = (off >= 0x10000u) ? 0x7f : 0x7e;
  uint16_t addr = (uint16_t)(off & 0xffffu);
  cpu_trace_wram_write_check(&g_cpu, bank, addr, (int32_t)off,
                             (uint16_t)old, (uint16_t)val, 1);
}
#endif

/* SLHV ($2137 read, or WRIO bit 7 falling): the beam at the access's own
 * clock (2 clocks into its bus cycle, MesenCE's sample point), as a dot
 * count with the two long dots (MesenCE's SnesPpu::GetCycle). */
extern void (*g_ppu_latch_position_hook)(uint16_t *h_dot, uint16_t *v);
static Snes *s_latch_snes;  /* the console snes_reset installed the hooks for */
extern bool (*g_ppu_beam_hook)(uint16_t adr, uint16_t *h_clock, uint16_t *v);
/* The beam at `lead` master clocks after the current instruction's start. */
static void snes_beam_at(uint32_t lead, int64_t *h_out, int *v_out) {
  const Snes *snes = s_latch_snes;
  extern uint64_t rtl_cpu_master_now(void);
  const uint64_t start = rtl_cpu_master_now();
  const uint64_t at = start + lead + snes_refresh_stall(snes, start, lead);
  snes_beam_at_clock(snes, at, h_out, v_out, NULL);
}

/* A general DMA run slot by slot (the $420B write): its clock lags the bus by
 * the wait before its start, which the CPU charges as the next instruction
 * runs, and by the DRAM refresh stalls it crosses, charged after it. */
static struct { bool active; uint64_t from, wait, stalls, next; } s_dma_beam;

/* The beam as a PPU register access reaches it (g_ppu_beam_hook). Only with
 * the master-clock APU timeline (RtlApuUseMasterClock), whose access clocks
 * are exact: elsewhere the PPU keeps answering with the CPU's addresses.
 * HDMA runs inside the beam's walk, at the beam. A byte of a timed general
 * DMA is at its slot's clock on the bus: the CPU's clock plus the wait the
 * CPU has not charged yet, plus 40 for each DRAM refresh taken so far.
 *
 * Why "up to 8 clocks past": a general DMA moves one byte per 8-clock slot,
 * and its slots start on multiples of 8 (the transfer starts on an 8-clock
 * boundary, and setup, channel and refresh times are multiples of 8). A
 * refresh point is 538 - (line start & 7), always 2 clocks into a slot. The
 * bus cannot stop inside a slot, so the 40-clock refresh is taken at the
 * boundary of the slot the point falls in, and a byte whose clock is at or
 * past that boundary moves 40 later: point <= clock + 8 is "the slot that
 * holds the point starts at or before the byte's clock". Slot size (8),
 * refresh length (40) and the slot grid are hardware; that the byte at the
 * boundary itself waits (the tie) was measured against MesenCE.
 * SNESRECOMP_DMA_BEAM=0: every byte at the CPU's clock, as before. */
static bool snes_ppu_beam(uint16_t adr, uint16_t *h_clock, uint16_t *v_out) {
  extern uint32_t interp_bridge_access_lead(uint16_t adr, uint32_t fallback);
  extern bool rtl_apu_master_clock(void);
  extern uint64_t rtl_cpu_master_now(void);
  if (!rtl_apu_master_clock()) return false;
  static int dma_beam = -1;
  if (dma_beam < 0) { const char *e = getenv("SNESRECOMP_DMA_BEAM"); dma_beam = !(e && e[0] == '0'); }
  int64_t h;
  int v;
  const Snes *snes = s_latch_snes;
  /* A frame host's boundary uploads use its held display position. CPU
   * status reads still project time so their wait loops can complete. */
  if (s_beam_hold) {
    *h_clock = snes->hPos;
    *v_out = snes->vPos;
    return true;
  }
  if (dma_beam && snes->cpuClockSyncing) {
    *h_clock = snes->hPos;
    *v_out = snes->vPos;
    return true;
  }
  if (dma_beam && s_dma_beam.active) {
    uint64_t at = rtl_cpu_master_now() + s_dma_beam.wait + 40u * s_dma_beam.stalls;
    if (snes_refresh_at_beam()) {
      if (!s_dma_beam.next) s_dma_beam.next = snes_next_refresh(snes, s_dma_beam.from);
      for (; s_dma_beam.next <= at + 8u; s_dma_beam.next = snes_next_refresh(snes, s_dma_beam.next)) {
        s_dma_beam.stalls++;
        at += 40u;
      }
    }
    snes_beam_at_clock(snes, at, &h, &v, NULL);
    *h_clock = (uint16_t)h;
    *v_out = (uint16_t)v;
    return true;
  }
  if (!dma_beam && (snes->cpuClockSyncing || s_dma_beam.active)) {
    /* The legacy DMA view is the CPU's already charged byte clock. An
     * instruction access lead/refresh prediction would count it again. */
    snes_beam_at_clock(snes, rtl_cpu_master_now(), &h, &v, NULL);
    *h_clock = (uint16_t)h;
    *v_out = (uint16_t)v;
    return true;
  }
  snes_beam_at(interp_bridge_access_lead(adr, 0), &h, &v);
  *h_clock = (uint16_t)h;
  *v_out = (uint16_t)v;
  return true;
}

static void snes_latch_position(uint16_t *h_dot, uint16_t *v_out) {
  extern uint32_t interp_bridge_access_lead(uint16_t adr, uint32_t fallback);
  uint32_t lead = interp_bridge_access_lead(0x2137, 0xffffffffu);
  if (lead == 0xffffffffu) lead = interp_bridge_access_lead(0x4201, 0);
  extern uint64_t rtl_cpu_master_now(void);
  const uint64_t start = rtl_cpu_master_now();
  const uint64_t at = start + lead + snes_refresh_stall(s_latch_snes, start, lead);
  int64_t h;
  int v;
  bool short_line;
  snes_beam_at_clock(s_latch_snes, at, &h, &v, &short_line);
  *h_dot = (uint16_t)(short_line || h <= 1292 ? h >> 2 : h <= 1310 ? (h - 2) >> 2 : (h - 4) >> 2);
  *v_out = (uint16_t)v;
  static int hv_log = -1;
  /* SNESRECOMP_HV_LOG (set): log each H/V counter latch ([hv] h clock, v, h dot, master clock). */
  if (hv_log < 0) hv_log = getenv("SNESRECOMP_HV_LOG") != NULL;
  if (hv_log) fprintf(stderr, "[hv] h=%lld v=%d dot=%u at=%llu\n", (long long)h, v, *h_dot, (unsigned long long)at);
}

void snes_set_hdma_beam_enabled(Snes *snes, bool enabled) {
  snes->hdmaBeamOff = !enabled;
  snes_timing_horizon_invalidate();
}

void snes_set_ppu_beam_enabled(Snes *snes, bool enabled) {
  snes->ppuBeamState = enabled;
  snes_timing_horizon_invalidate();
}

static bool s_raster_irq_beam_off;
static bool s_rdnmi_beam_off;
void snes_set_rdnmi_beam_enabled(bool enabled) {
  s_rdnmi_beam_off = !enabled;
  snes_timing_horizon_invalidate();
}
void snes_set_raster_irq_beam_enabled(bool enabled) {
  s_raster_irq_beam_off = !enabled;
  snes_timing_horizon_invalidate();
}

static SnesMasterClockChargeHook s_master_clock_charge_hook;
static SnesWramWriteLogHook s_wram_write_log_hook;

void snes_set_master_clock_charge_hook(SnesMasterClockChargeHook hook) {
  s_master_clock_charge_hook = hook;
}

void snes_set_wram_write_log_hook(SnesWramWriteLogHook hook) {
  s_wram_write_log_hook = hook;
}

static void snes_note_direct_wram_write(uint32_t ram_off, uint8_t value,
                                        const char *via) {
  if (s_wram_write_log_hook)
    s_wram_write_log_hook(ram_off, value, via);
}

Snes* snes_init(uint8_t *ram) {
  Snes* snes = calloc(1, sizeof(Snes));  /* zero padding: saveload/co-sim hash determinism */
    snes->ram = ram;

  snes->cpu = cpu_init();
  snes->apu = apu_init();
  snes->dma = dma_init(snes);
  snes->ppu = ppu_init();
  snes->cart = cart_init(snes);
  snes->input1_currentState = 0;
  snes->input2_currentState = 0;
  return snes;
}

void snes_free(Snes* snes) {
  cpu_free(snes->cpu);
  apu_free(snes->apu);
  dma_free(snes->dma);
  ppu_free(snes->ppu);
  cart_free(snes->cart);
  free(snes);
}

/* RTLS v5 and earlier serialized beamMasterLast between vPos and
 * apuCatchupCycles (+8 bytes). v6+ keeps it host-only (before hPos). */
static uint32_t s_saveload_version = 16;

void snes_saveload_set_version(uint32_t version) {
  s_saveload_version = version ? version : 16;
}

uint32_t snes_saveload_get_version(void) { return s_saveload_version; }

void snes_saveload(Snes *snes, SaveLoadInfo *sli) {
  snes_timing_horizon_invalidate();
  cpu_saveload(snes->cpu, sli);
  apu_saveload(snes->apu, sli);
  dma_saveload(snes->dma, sli);
  ppu_saveload(snes->ppu, sli);
  cart_saveload(snes->cart, sli);
  _Static_assert(sizeof(Snes) - offsetof(Snes, hPos) == 96,
                 "Snes savestate tail changed size -- bump RTL_SAV_VERSION");
  sli->func(sli, &snes->hPos, sizeof(*snes) - offsetof(Snes, hPos));
  sli->func(sli, snes->ram, 0x20000);
  sli->func(sli, &snes->ramAdr, sizeof(snes->ramAdr));
  sli->func(sli, &snes->joypadStrobe, sizeof(snes->joypadStrobe));
  sli->func(sli, &snes->joypad1Index, sizeof(snes->joypad1Index));
  sli->func(sli, &snes->joypad2Index, sizeof(snes->joypad2Index));
  sli->func(sli, &snes->joypad1Latched, sizeof(snes->joypad1Latched));
  sli->func(sli, &snes->joypad2Latched, sizeof(snes->joypad2Latched));
  joypad_saveload(sli);
  sli->func(sli, &snes->rdnmiPending, sizeof(snes->rdnmiPending));
  sli->func(sli, &snes->fieldParity, sizeof(snes->fieldParity));
  sli->func(sli, &snes->aluKind, sizeof(snes->aluKind));
  sli->func(sli, &snes->aluCtr, sizeof(snes->aluCtr));
  sli->func(sli, &snes->aluShift, sizeof(snes->aluShift));
  sli->func(sli, &snes->aluEpoch, sizeof(snes->aluEpoch));
  if (snes->aluKind > 2) snes->aluKind = 0;
  if (snes->aluCtr > 16) snes->aluCtr = 16;
  if (!snes->aluKind) snes->aluCtr = 0;
  /* These timestamps share the restored CPU master clock. They are live
   * hardware state, including during the few clocks before an event. */
  sli->func(sli, &snes->irqMatchMaster, sizeof(snes->irqMatchMaster));
  sli->func(sli, &snes->autoJoyEnableClock, sizeof(snes->autoJoyEnableClock));
  sli->func(sli, &snes->hdmaSetupWork, sizeof(snes->hdmaSetupWork));
  sli->func(sli, &snes->hdmaSetupH, sizeof(snes->hdmaSetupH));
  PpuRollbackResidue ports;
  ppu_rb_residue_get(snes->ppu, &ports);
  sli->func(sli, &ports, sizeof ports);
  ppu_rb_residue_set(snes->ppu, &ports);
  snes->cpu->e = 0;
}

void snes_reset(Snes* snes, bool hard) {
  snes_timing_horizon_invalidate();
  cart_reset(snes->cart); // reset cart first, because resetting cpu will read from it (reset vector)
  cpu_reset(snes->cpu);
  apu_reset(snes->apu);
  dma_reset(snes->dma);
  ppu_reset(snes->ppu);
  ppu_rasterReset();   /* the previous machine's fields are not this one's */
  if (hard)
    memset(snes->ram, 0, 0x20000);
  snes->ramAdr = 0;
  snes->hPos = 0;
  snes->vPos = 0;
  snes->apuCatchupCycles = 0.0;
  snes->hIrqEnabled = false;
  snes->vIrqEnabled = false;
  snes->nmiEnabled = false;
  snes->hTimer = 0x1ff;
  snes->vTimer = 0x1ff;
  snes->inNmi = false;
  snes->rdnmiPending = false;
  snes->fieldParity = false;
  snes->cpuReadClocked = false;
  snes->inIrq = false;
  snes->inVblank = false;
  snes->autoJoyRead = false;
  snes->autoJoyTimer = 0;
  snes->autoJoyEnableClock = 0;
  snes->hdmaSetupWork = snes->hdmaSetupH = 0;
  snes->joypadStrobe = false;
  snes->joypad1Index = snes->joypad2Index = 0;
  snes->joypad1Latched = snes->joypad2Latched = 0;
  joypad_reset_state();
  snes->ppuLatch = true;  /* WRIO reads $FF after power-on and reset */
  s_latch_snes = snes;
  g_ppu_latch_position_hook = snes_latch_position;
  g_ppu_beam_hook = snes_ppu_beam;
  snes->aluKind = snes->aluCtr = 0;
  snes->multiplyA = 0xff;
  snes->multiplyResult = 0xfe01;
  snes->divideA = 0xffff;
  snes->divideResult = 0x101;
}

static uint64_t s_catchup_calls = 0;
static uint64_t s_catchup_cycles_total = 0;
uint64_t g_apu_timer0_total_ticks = 0;
#ifdef SNESRECOMP_INTERP_PROFILE
uint64_t apucyc_prof_calls = 0;
double apucyc_prof_ms = 0.0;
#endif

void snes_catchupApu(Snes* snes) {
  { extern bool rtl_apu_master_clock(void);
    /* The master-clock timeline runs the SPC only at CPU port accesses and
     * frame ends, to exact clocks; relative catch-up would run it ahead. */
    if (rtl_apu_master_clock()) { snes->apuCatchupCycles = 0; return; } }
  /* Upper cap is a guard against accumulator runaway after a long
   * stall; SPC runs at ~1 MHz so 10000 cycles is about 10 ms of real
   * SPC time per catchup, plenty to absorb any spike. */
  if (snes->apuCatchupCycles > 10000)
    snes->apuCatchupCycles = 10000;

  /* No artificial minimum. Earlier code floored to 1024 SPC cycles
   * per call, which was needed to brute-force progress while the
   * g_apu_autoack stub short-circuited polls. With autoack ripped,
   * the real SPC IPL handshake must run at hardware-realistic
   * timing: ~3.5 SNES-CPU cycles per SPC cycle, which works out to
   * ~73 SPC cycles per HW-reg touch (cpu_pace_cycles bumps 256 main
   * cycles per touch -> 256 * 2/7 is about 73). Flooring to 1024 made each
   * SMW upload byte take ~3000 SPC cycles instead of ~219, blowing
   * past the 5-second per-frame watchdog before the ~10 KB SPC
   * engine could finish uploading. The audio thread separately
   * cycles the SPC in bulk via RtlRenderAudio (534 samples is about 17 k
   * cycles per audio callback), so the SPC always gets enough
   * time even when the CPU is busy elsewhere. */
  int catchupCycles = (int) snes->apuCatchupCycles;
  if (catchupCycles < 0) catchupCycles = 0;

  audio_trace_set_producer(AUDIO_TRACE_PRODUCER_CPU);
#ifdef SNESRECOMP_INTERP_PROFILE
  apucyc_prof_calls++;
  clock_t _t1 = clock();
#endif
  apu_runCycles(snes->apu, (uint32_t)catchupCycles);
#ifdef SNESRECOMP_INTERP_PROFILE
  apucyc_prof_ms += 1000.0 * ((double)(clock() - _t1)) / CLOCKS_PER_SEC;
#endif
  audio_trace_set_producer(AUDIO_TRACE_PRODUCER_UNKNOWN);
  snes->apuCatchupCycles -= (double) catchupCycles;
  if (snes->apuCatchupCycles < 0.0) snes->apuCatchupCycles = 0.0;
  s_catchup_calls++;
  s_catchup_cycles_total += (uint64_t)catchupCycles;
}

void snes_catchup_stats(uint64_t *calls, uint64_t *cycles) {
  if (calls) *calls = s_catchup_calls;
  if (cycles) *cycles = s_catchup_cycles_total;
}

uint8_t snes_readBBus(Snes* snes, uint8_t adr) {
  if(adr < 0x40) {
    extern uint8_t rtl_cpu_open_bus(void);
    const uint8_t v = ppu_read(g_ppu, adr);
    return ppu_reg_drives_bus(adr) ? v : rtl_cpu_open_bus();
  }
  if(adr < 0x80) {
    // APU port read ($2140-$217F). Synchronize the SPC to this exact guest
    // timestamp before observing its output-port state.
    RtlApuLock();
    { void rtl_sync_apu_for_access_locked(uint16_t a); rtl_sync_apu_for_access_locked((uint16_t)(0x2100 + adr)); }
    uint8_t v = snes->apu->outPorts[adr & 0x3];
    v = rtl_apu_port_observers_read(0x2100 + adr, v);
    { void rtl_port_log_cpu(uint16_t adr, char rw, uint8_t v);
      rtl_port_log_cpu(0x2100 + adr, 'R', v); }
    audio_trace_on_cpu_port_read((uint8_t)(adr & 0x3), v);
    RtlApuUnlock();
    return v;
  }
  if(adr == 0x80) {
    uint8_t ret = snes->ram[snes->ramAdr++];
    snes->ramAdr &= 0x1ffff;
    return ret;
  }

  /* Out-of-range B-bus read. v2 boot path occasionally fires DMA
   * with a misconfigured channel (consequence of an upstream bad
   * ROM read returning garbage that configures the DMA setup). On
   * release builds we silently return 0 instead of crashing so the
   * boot path can keep progressing — the upstream issue is what
   * actually needs fixing. */
  return 0;
}

void snes_writeBBus(Snes* snes, uint8_t adr, uint8_t val) {
  if(adr < 0x40) {
    ppu_write(g_ppu, adr, val);
    return;
  }
  if(adr < 0x80) {
    RtlApuWrite(0x2100 + adr, val);
    return;
  }
  switch(adr) {
    case 0x80: {
      uint32_t wa = snes->ramAdr & 0x1ffffu;
      uint8_t old = snes->ram[wa];
      snes->ram[wa] = val;
      snes_note_direct_wram_write(wa, val, "wmdata");
#if SNESRECOMP_TRACE
      snes_trace_direct_wram_write(wa, old, val);
#endif
#if SNESRECOMP_REVERSE_DEBUG
      { extern void debug_on_wram_write_byte(uint32_t, uint8_t, uint8_t);
        debug_on_wram_write_byte(wa, old, val); }
#endif
      snes->ramAdr = (wa + 1u) & 0x1ffffu;
      break;
    }
    case 0x81: {
      snes->ramAdr = (snes->ramAdr & 0x1ff00) | val;
      break;
    }
    case 0x82: {
      snes->ramAdr = (snes->ramAdr & 0x100ff) | (val << 8);
      break;
    }
    case 0x83: {
      snes->ramAdr = (snes->ramAdr & 0x0ffff) | ((val & 1) << 16);
      break;
    }
  }
}

uint16_t SwapInputBits(uint16_t x) {
  return joypad_auto_read_word(x);
}

/* SNESRECOMP_HVBJOY_EXACT (default: on with the master-clock APU timeline,
 * whose access clocks are exact): $4212 bits 7 and 0 at the read's own clock,
 * and the automatic joypad read decided and latched at its own clock. 0: the
 * beam's last sync, with the read latched as line 225 begins. */
static bool snes_hvbjoy_exact(void) {
  static int env = -2;
  if (env == -2) { const char *e = getenv("SNESRECOMP_HVBJOY_EXACT"); env = e ? e[0] != '0' : -1; }
  extern bool rtl_apu_master_clock(void);
  return env >= 0 ? env : rtl_apu_master_clock();
}

/* Clocks from the start of line 225 (master clock `line`) to the point where
 * that field's automatic joypad read is decided. The read starts at the first
 * clock that is 128 past a multiple of 256 and at least 3 after the line
 * began, and lasts 4352 clocks (17 x 256); whether it runs at all is fixed 128
 * clocks after its start: $4200 bit 0 must be on by then. The result lies in
 * 131..386, inside line 225's active part. */
static uint32_t snes_auto_joy_decision_h(uint64_t line) {
  const uint64_t from = line + 3u;
  const uint64_t start = from + (128u - from % 256u + 256u) % 256u;
  return (uint32_t)(start + 128u - line);
}

/* Returns the master clocks actually consumed. Normally == clocks; less when
 * the walk LATCHES an IRQ, where it stops one clock past the comparator match
 * and leaves the remainder pending. An IRQ pre-empts: beam time between the
 * latch and the handler belongs to code the real CPU would only execute after
 * the handler returned, so walking it before the handler runs makes any split
 * the handler schedules close ahead land in the past (Gundam Wing schedules
 * VTIME=+2 lines from its line-21 handler; that split was lost ~85% of frames
 * and the gameplay demo rendered black at brightness 0). Once an IRQ is
 * already pending the beam must still progress: the CPU may have interrupts
 * masked while polling a later beam position. Hosts which need to hold the
 * beam during an interrupt handler use snes_beam_hold explicitly. */
static void snes_picture_field_boundary(Snes *snes) {
  if (snes->ppuBeamState && snes->ppu) {
    ppu_checkOverscan(snes->ppu);
    ppu_handleVblank(snes->ppu);
  }
  ppu_rasterFieldBoundary();
}

/* The field's HDMA set-up where the host places the CPU's bus cycles
 * (g_snes_hdma_edge_hook): its tables load at the start of line 0, as before,
 * but the CPU takes the request at H = 12 + (the line's start clock & 7)
 * (bsnes CPU::scanline, hdmaSetupPosition), so its halt is charged there. The
 * pending clocks and trigger are saved per machine. */

/* The CPU halt for HDMA work requested at `trigger`: placed by the host, or a
 * fixed 18 clocks of synchronization where it cannot place it. */
static uint32_t snes_hdma_halt(const Snes *snes, uint64_t trigger, uint32_t work) {
  uint64_t start;
  uint32_t preempted;
  if (work && g_snes_hdma_edge_hook && !snes->dma->dmaBusy &&
      g_snes_hdma_edge_hook(trigger, &start, &preempted))
    return (uint32_t)snes_dma_halt_clocks(start, work, preempted, NULL, NULL);
  return work ? work + 18u : 0u;
}

static uint32_t snes_advance_beam(Snes *snes, uint32_t clocks, bool check_irq,
                                uint64_t *hdma_clocks) {
  /* One NTSC scanline is 1364 clocks (alternate field line 240: 1360). Keep

   * the live beam counters moving while LLE code executes so SLHV/OPHCT/OPVCT
   * polling observes hardware time rather than a frame-frozen PPU.
   *
   * The CPU IRQ comparators run for the entire scanline/frame, including
   * vblank.  Keeping this here (instead of in the visible-line renderer) is
   * important for games such as Star Fox, which deliberately schedules an
   * H+V IRQ on scanline 228 and blocks until that IRQ completes an NMI task. */
  uint32_t h = snes->hPos;
  uint32_t v = snes->vPos;
  bool parity = snes->fieldParity;
  uint32_t len = snes_line_clocks(snes, v, parity);
  uint32_t consumed = 0;
  const bool joy_exact = snes_hvbjoy_exact();
  while (clocks) {
    /* The short line's end-of-line match: the clock this line starts at. The walk stops one clock past it, as
     * for any match. */
    if (check_irq && !s_raster_irq_beam_off && h == 0u && snes_irq_short_end_match(snes, v, parity)) {
      snes->irqMatchMaster = snes->beamMasterLast + consumed;
      snes->inIrq = true;
      snes->dbgIrqLatches++;
      snes->dbgLatchedThisField = 1;
      h = 1u;
      consumed += 1u;
      snes->hPos = (uint16_t)h;
      snes->vPos = (uint16_t)v;
      snes->fieldParity = parity;
      snes->inVblank = v >= 225u;
      if (snes->dma && snes->dma->dmaBusy) {
        clocks -= 1u;
        continue;
      }
      return consumed;
    }
    uint32_t span = len - h;
    if (span > clocks) span = clocks;
    /* Only beam-owned HDMA needs an HBlank boundary. Frame-model hosts walk
     * those tables themselves, so their beam can cross HBlank in one span.
     * Keep the original split with an active automatic-read timer: an IRQ
     * below can consume only part of a span after that timer was charged. */
    if (check_irq && v < 225u && h < 1024u && span > 1024u - h &&
        snes->autoJoyTimer)
      span = 1024u - h;
    /* The DMA request is at master H=1104, independently of the legacy
     * HVBJOY compatibility boundary. See ares/sfc/cpu/timing.cpp::scanline. */
    if (check_irq && !snes->hdmaBeamOff && v < 225u &&
        h < 1104u && span > 1104u - h)
      span = 1104u - h;
    if (check_irq && snes->hdmaSetupWork && v == 0u && h < snes->hdmaSetupH &&
        span > snes->hdmaSetupH - h)
      span = snes->hdmaSetupH - h;

    /* Automatic joypad polling begins at vblank and keeps HVBJOY.0 asserted
     * for roughly 4224 master clocks.  The input registers are already backed
     * by the current controller snapshot; this timer supplies the missing
     * architectural start/busy/complete handshake. */
    if (snes->autoJoyRead && v == 225u && h == 0u) {
      snes->autoJoyTimer = 4224;
      /* The automatic read latches the pads and clocks them 16 times. With a
       * multitap that is load-bearing: it leaves the selected bank's shift
       * counter on the 17th (connection) bit, which is where the documented
       * five-player sequence reads it from. */
      if (!joy_exact) joypad_auto_read(snes);
    }
    /* SNESRECOMP_HVBJOY_EXACT: the read is decided at its own clock on line
     * 225 (snes_auto_joy_decision_h), and runs only if $4200 bit 0 was on by
     * then. One decision for both halves: the read (latch, serial shift
     * counters, the words a multitap answers $4218-$421F from) happens here,
     * and $4212 bit 0 shows it busy only in a field whose read ran; a read
     * turned on later gets neither. Two plain pads keep answering $4218-$421F
     * from the live pad state (joypad.c). */
    if (joy_exact && v == 225u) {
      const uint64_t line = snes->beamMasterLast + consumed - h;
      const uint32_t decide = snes_auto_joy_decision_h(line);
      if (h == decide) {
        if (snes->autoJoyRead && snes->autoJoyEnableClock < line + decide)
          joypad_auto_read(snes);
      } else if (h < decide && span > decide - h) {
        span = decide - h;
      }
    }
    uint16_t joy_timer_before = snes->autoJoyTimer;
    if (snes->autoJoyTimer)
      snes->autoJoyTimer = span >= snes->autoJoyTimer
          ? 0 : (uint16_t)(snes->autoJoyTimer - span);
    if (check_irq && !s_raster_irq_beam_off &&
        (snes->hIrqEnabled || snes->vIrqEnabled)) {
      bool line_matches = !snes->vIrqEnabled || v == snes->vTimer;
      uint32_t target = SNES_IRQ_TARGET_H(snes);
      /* Overshoot detection, exact. We are ON the target line but the beam is
       * already PAST the target column, so the window test below cannot fire
       * and the walk will leave this line without an interrupt. That is a lost
       * match, and it is invisible to any external probe: the comparator stays
       * armed and the beam keeps moving, which looks identical to a scene that
       * simply has no split there.
       *
       * Deduplicated per (field, target): the span loop can visit one line in
       * several iterations, and a repeat is the same miss, not a new one. */
      if (line_matches && target < len && target < h &&
          !snes->dbgLatchedThisField &&
          snes->dbgMissDedupe != (uint32_t)((v << 16) | target)) {
        snes->dbgMissDedupe = (uint32_t)((v << 16) | target);
        snes->dbgIrqOvershot++;
        snes->dbgLastOvershotLine = (uint16_t)v;
        snes->dbgLastOvershotBy = (uint16_t)(h - target);
      }
      if (line_matches && target < len && target >= h && target < h + span &&
          !snes_irq_match_blocked(v, target, len)) {
        uint32_t upto = target - h + 1u;   /* stop one clock past the match */
        snes->irqMatchMaster = snes->beamMasterLast + consumed + (target - h);
        snes->inIrq = true;
        snes->dbgIrqLatches++;
        snes->dbgLatchedThisField = 1;
        h += upto;
        consumed += upto;
        if (h >= len) {
          h = 0; v++; if (v >= 262u) { v = 0; parity = !parity; }
          len = snes_line_clocks(snes, v, parity);
          if (v == 225u) {
            if (!s_rdnmi_beam_off) snes->rdnmiPending = true;
            snes_picture_field_boundary(snes);
          }
          if (v == 0u) snes->rdnmiPending = false;
        }
        snes->hPos = (uint16_t)h;
        snes->vPos = (uint16_t)v;
        snes->fieldParity = parity;
        snes->inVblank = v >= 225u;
        /* General DMA halts the CPU. Latch the IRQ, but finish the physical
         * transfer before the CPU can dispatch its handler. Outside DMA the
         * existing instruction preemption/debt contract is unchanged. */
        if (snes->dma && snes->dma->dmaBusy) {
          /* This walk continues immediately; charge just the consumed part,
           * rather than charging the rest of this span again on continuation.
           * Non-DMA hosts retain their existing partial-span timer policy. */
          snes->autoJoyTimer = upto >= joy_timer_before
              ? 0 : (uint16_t)(joy_timer_before - upto);
          clocks -= upto;
          continue;
        }
        return consumed;
      }
    }

    h += span;
    clocks -= span;
    consumed += span;
    /* Beam-timeline HDMA (upstream #16), gated: a frame-model host whose
     * render loop walks the real HDMA tables per line clears
     * hdmaBeamEnabled, or every table is consumed twice per frame.
     *
     * The gate landed beside the ungated call it was meant to replace
     * (2026-08-28), so it gated nothing: with the beam owning HDMA every
     * table was consumed TWICE per HBlank, and a host that walks the tables
     * itself got the beam's pass on top of its own. Measured in Super
     * Metroid's Ceres shaft, that second pass re-ran channel 3's BG-mode
     * split from the frame's first entry while the host's raster loop had
     * already advanced to the second: about one frame in eighty rendered the
     * mode-7 shaft in mode 1, a full screen of garbage under an intact HUD.
     * It fired from inside guest register writes, because those sync the
     * master clock and the beam advance runs HDMA. One call, gated. */
    if (check_irq && !snes->hdmaBeamOff && v < 225u && h == 1104u) {
      /* Transfers observe this edge, not the previous sync's beam position.
       * Their PPU journal entries and port observers need the actual line. */
      snes->hPos = (uint16_t)h;
      snes->vPos = (uint16_t)v;
      /* The CPU's synchronization around the transfer, as for a general DMA
       * (snes_dma_halt_clocks), where the host knows the CPU's bus cycles. */
      const uint32_t work = snes_hdma_halt(snes, snes->beamMasterLast + consumed,
                                           dma_doHdmaWork(snes->dma));
      if (hdma_clocks) *hdma_clocks += work;
    }
    if (check_irq && snes->hdmaSetupWork && v == 0u && h == snes->hdmaSetupH) {
      const uint32_t work = snes_hdma_halt(snes, snes->beamMasterLast + consumed, snes->hdmaSetupWork);
      snes->hdmaSetupWork = 0;
      if (hdma_clocks) *hdma_clocks += work;
    }
    if (h >= len) {

      h = 0;
      v++;
      if (v == 225u) {
        if (!s_rdnmi_beam_off) snes->rdnmiPending = true;
        snes_picture_field_boundary(snes);
      }
      if (v >= 262u) {
        v = 0;
        parity = !parity;
        snes->rdnmiPending = false;
        if (check_irq && !snes->hdmaBeamOff) {
          snes->hPos = (uint16_t)h;
          snes->vPos = (uint16_t)v;
          if (g_snes_hdma_edge_hook) {
            const uint64_t line0 = snes->beamMasterLast + consumed;
            snes->hdmaSetupWork = dma_initHdmaWork(snes->dma);
            snes->hdmaSetupH = 12u + (uint32_t)(line0 & 7u);
          } else {
            uint32_t work = dma_initHdmaWithClocks(snes->dma);
            if (hdma_clocks) *hdma_clocks += work;
          }
        }
        /* End of field. Armed the whole way round and nothing latched means
         * the beam swept past the target without firing — a LOST interrupt,
         * not a pending one. */
        if (check_irq && (snes->hIrqEnabled || snes->vIrqEnabled) &&
            !snes->dbgLatchedThisField) {
          snes->dbgIrqMissed++;
          snes->dbgLastMissedLine = snes->vTimer;
        }
        snes->dbgLatchedThisField = 0;
      }
      if (check_irq && snes->ppuBeamState && snes->ppu && v < 225u) {
        snes->hPos = (uint16_t)h;
        snes->vPos = (uint16_t)v;
        ppu_runLineState(snes->ppu, (int)v);
      }
      len = snes_line_clocks(snes, v, parity);
      if (v) snes->hdmaSetupWork = 0;  /* a set-up the walk could not stop at */

    }
  }
  snes->hPos = (uint16_t)h;
  snes->vPos = (uint16_t)v;
  snes->fieldParity = parity;
  snes->inVblank = v >= 225u;
  return consumed;
}

void snes_rebase_master_clock(Snes *snes, uint64_t master_clock) {
  snes->beamMasterLast = master_clock;
}

void snes_advance_master_cycles(Snes *snes, uint32_t clocks) {
  bool syncing = snes->cpuClockSyncing;
  snes->cpuClockSyncing = true;
  uint32_t consumed = snes_advance_beam(snes, clocks, true, NULL);
  snes->beamMasterLast += consumed;
  snes->cpuClockSyncing = syncing;
}

/* Master clocks from the beam's current position to the start of scanline
 * `line` in the CURRENT or next field. Zero when already exactly there.
 *
 * A frame-model host needs this to put its frame boundary on the PPU's field
 * boundary. Without it the host's "one frame" is a fixed 357368-clock budget
 * measured from wherever the previous frame happened to stop, so the phase
 * between the host frame and the PPU field is arbitrary and drifts. NMI then
 * arrives at a random scanline instead of at vblank, and any split the NMI
 * schedules for an early line can already be behind the beam — which is a
 * silently lost interrupt, because the comparator is a window test. Measured
 * on Gundam Wing: NMI arrived at line 18 on the first attract loop and lines
 * 30/34 on later ones, and from the moment it passed line 21 the raster chain
 * lost its first link on every single frame. */
uint32_t snes_master_clocks_until_line(const Snes *snes, uint32_t line) {
  uint32_t h, v, lines;
  if (!snes || line >= 262u) return 0;
  h = snes->hPos;
  v = snes->vPos;
  if (v == line && h == 0u) return 0;
  lines = (line > v) ? (line - v) : (262u - v + line);
  return (uint32_t)snes_clocks_to_line_ahead(snes, lines);
}

uint32_t snes_master_clocks_until_irq(const Snes *snes) {
  if (!snes) return 0;
  if (snes->inIrq) return 0;                       /* already pending */
  if (!snes->hIrqEnabled && !snes->vIrqEnabled) return 0;

  uint32_t h = snes->hPos;
  uint32_t v = snes->vPos;
  uint32_t target_h = SNES_IRQ_TARGET_H(snes);
  if (target_h >= 1364u) return 0;                 /* unreachable H target */

  if (!snes->vIrqEnabled) {
    /* H-only: fires every line — later this line, or on the next. The match at the last dot of the field's
     * last line is dropped (snes_irq_match_blocked): the one after it. */
    if (target_h > h && !snes_irq_match_blocked(v, target_h, snes_line_clocks(snes, v, snes->fieldParity)))
      return target_h - h;
    uint64_t d = snes_clocks_to_line_ahead(snes, 1) + target_h;
    if (snes_irq_match_blocked((v + 1u) % 262u, target_h, 1364u)) d += 1364u;
    return (uint32_t)d;
  }

  {
    /* V (with or without H): one match per field, at (vTimer, target_h). */
    uint32_t target_v = snes->vTimer;
    uint32_t lines;
    uint64_t d;
    if (target_v >= 262u) return 0;
    if (snes_irq_match_blocked(target_v, target_h, 1364u)) return 0;   /* dropped every field */
    if (target_v > v)      lines = target_v - v;
    else if (target_v < v) lines = 262u - v + target_v;
    else                   lines = (target_h > h) ? 0u : 262u;
    /* lines==0 implies target_h>h, so this stays positive; every other branch
       adds at least a whole line, so the subtraction cannot underflow. */
    d = snes_clocks_to_line_ahead(snes, lines) + (uint64_t)target_h;
    return d > 0xFFFFFFFFull ? 0xFFFFFFFFu : (uint32_t)d;
  }
}

/* The H/V comparator matches at the beam's own position: the walk has not
 * latched it yet (it latches on its next clock), and
 * snes_master_clocks_until_irq reports the match after it instead. */
bool snes_irq_match_at_beam(const Snes *snes) {
  if (!snes || snes->inIrq || (!snes->hIrqEnabled && !snes->vIrqEnabled)) return false;
  if (snes->hPos == 0u && snes_irq_short_end_match(snes, snes->vPos, snes->fieldParity)) return true;
  const uint32_t target_h = SNES_IRQ_TARGET_H(snes);
  if (snes_irq_match_blocked(snes->vPos, target_h,
                            snes_line_clocks(snes, snes->vPos, snes->fieldParity))) return false;
  if (snes->hPos != target_h) return false;
  return !snes->vIrqEnabled || snes->vPos == snes->vTimer;
}

/* ── beam hold ─────────────────────────────────────────────────────────────
 * While set, snes_sync_master_clock is a no-op: the beam stays where it is and
 * the CPU-time delta simply accumulates, to be walked on the first sync after
 * release.
 *
 * Why this exists: a raster-IRQ handler on silicon runs within ~tens of master
 * clocks of the latch — the beam barely moves before the handler's register
 * writes land. This runtime cannot pre-empt AOT-compiled code mid-function, so
 * by the time a handler is dispatched, master_cycles already carries scanlines
 * of mainline execution the real CPU would have performed AFTER the handler.
 * Letting the beam walk through that inflated delta DURING the handler makes
 * the handler appear scanlines long, and any split it schedules close ahead
 * (Gundam Wing: VTIME=+2 lines from the line-21 handler) lands in the past and
 * never fires. Holding the beam for the handler's duration models the truth —
 * handlers are short — rather than the artefact.
 *
 * While held, beam-position reads ($2137/$4212) return the latch-point line;
 * that is exactly what a real handler racing its own splits would observe. */

void snes_beam_hold(int hold) { s_beam_hold = hold; snes_timing_horizon_invalidate(); }

static void snes_sync_clock(Snes *snes, uint64_t master_clock, bool executing,
                            bool follow_stalls) {
  if (s_beam_hold || snes->cpuClockSyncing) return;
  if (master_clock < snes->beamMasterLast) {
    /* The beam stays where it is, under an earlier clock: a horizon cache
     * keyed on that clock would describe a different beam. */
    snes->beamMasterLast = master_clock;
    snes_timing_horizon_invalidate();
    return;
  }
  uint64_t delta=master_clock-snes->beamMasterLast;
  snes->cpuClockSyncing = true;
  while(delta) {
    uint32_t chunk=delta>UINT32_MAX?UINT32_MAX:(uint32_t)delta;
    uint64_t before=snes->beamMasterLast;
    uint64_t work = 0;
    uint32_t consumed = snes_advance_beam(snes, chunk, true, &work);
    snes->beamMasterLast += consumed;
    if (executing && work) {
      /* Charge actual live events once, through the same host CPU owner as
       * general DMA. Its eager sync is suppressed by cpuClockSyncing; the
       * outer walk owns the new elapsed time and any IRQ preemption/debt. */
      if (s_master_clock_charge_hook) s_master_clock_charge_hook(snes, work);
      if (follow_stalls) master_clock += work;
    }
    /* A short walk means an IRQ latched (or is still pending): the beam
     * pre-empts there. The remaining delta stays owed and is walked on the
     * first sync after the handler has been taken. */
    if (snes->beamMasterLast - before < chunk)
      break;
    delta=master_clock-snes->beamMasterLast;
  }
  snes->cpuClockSyncing = false;
}

SnesTimingHorizon g_snes_hz = { .beam_point_base = UINT64_MAX, .irq_latch_base = UINT64_MAX };

/* snes.h. Mirrors snes_advance_beam for a walk that stays on the current
 * line: below the returned clock it passes no line end (line end work, field
 * boundary, line state), no HDMA point (H=1104 of a visible line) and no IRQ
 * match, so it only moves hPos and beamMasterLast. Everything that would make
 * even one clock eventful returns 0: a held or syncing beam, a line start
 * (auto-joypad start, the short line's end match), a running auto-joypad
 * timer, a target the beam has passed whose overshoot is not yet recorded.
 * The IRQ bound ignores snes_irq_match_blocked, which only removes a match:
 * early, never late. */
uint64_t snes_beam_quiet_until(const Snes *snes) {
  if (s_beam_hold || snes->cpuClockSyncing || snes->autoJoyTimer) return 0;
  const uint32_t h = snes->hPos, v = snes->vPos;
  if (h == 0u) return 0;
  const uint32_t len = snes_line_clocks(snes, v, snes->fieldParity);
  if (h >= len) return 0;
  const uint64_t at = snes->beamMasterLast;
  uint32_t quiet = len - h;
  if (!snes->hdmaBeamOff && v < 225u && h < 1104u && 1104u - h < quiet) quiet = 1104u - h;
  /* Line 0's deferred HDMA set-up, run when the walk reaches hdmaSetupH. */
  if (snes->hdmaSetupWork && v == 0u && h < snes->hdmaSetupH && snes->hdmaSetupH - h < quiet)
    quiet = snes->hdmaSetupH - h;
  /* SNESRECOMP_HVBJOY_EXACT: line 225's automatic joypad read decision, made
   * by the walk that starts at that H. */
  if (v == 225u && snes_hvbjoy_exact()) {
    const uint32_t decide = snes_auto_joy_decision_h(at - h);
    if (h == decide) return 0;
    if (h < decide && decide - h < quiet) quiet = decide - h;
  }
  if (!s_raster_irq_beam_off && (snes->hIrqEnabled || snes->vIrqEnabled)) {
    const bool line_matches = !snes->vIrqEnabled || v == snes->vTimer;
    const uint32_t target = SNES_IRQ_TARGET_H(snes);
    if (line_matches && target < len) {
      if (target < h) {
        if (!snes->dbgLatchedThisField && snes->dbgMissDedupe != (uint32_t)((v << 16) | target))
          return 0;
      } else if (target - h + 1u < quiet) {
        quiet = target - h + 1u;
      }
    }
  }
  return at + quiet;
}

/* The next point where the beam walk can run HDMA at all: this line's H=1104
 * point on a visible line, else the next line start. Never later than
 * snes_next_beam_stall and O(1) without looking at the channels, for a caller
 * that checks every instruction and can afford a walk that charges nothing. */
uint64_t snes_next_beam_point(const Snes *snes) {
  if (snes->hdmaBeamOff) return UINT64_MAX;
  const uint32_t h = snes->hPos;
  if (snes->vPos < 225u && h < 1104u) return snes->beamMasterLast + (1104u - h);
  const uint32_t len = snes_line_clocks(snes, snes->vPos, snes->fieldParity);
  return snes->beamMasterLast + (h < len ? len - h : 0u);
}

/* The beam walk stalls the CPU only where snes_advance_beam runs HDMA work
 * that costs clocks: the H=1104 point of a visible line when a channel will
 * transfer or load there (enabled, and pending its first load or not
 * terminated), and the start of line 0 when a channel is enabled (the field's
 * set-up). Channel state changes between those points only through register
 * writes, which sync the beam themselves, so the answer holds until the next
 * walk or write. */
uint64_t snes_next_beam_stall(const Snes *snes) {
  const Dma *dma = snes->dma;
  if (snes->hdmaBeamOff || !dma) return UINT64_MAX;
  if (snes->hdmaSetupWork && snes->vPos == 0u && snes->hPos < snes->hdmaSetupH)
    return snes->beamMasterLast + snes->hdmaSetupH - snes->hPos;
  bool enabled = false, live = false;
  for (int i = 0; i < 8; i++) {
    const DmaChannel *ch = &dma->channel[i];
    if (!ch->hdmaActive) continue;
    enabled = true;
    if (!ch->terminated || (dma->hdmaPendingInit & (1u << i))) { live = true; break; }
  }
  if (!enabled) return UINT64_MAX;
  const uint32_t v = snes->vPos, h = snes->hPos;
  if (live && v < 225u && h < 1104u) return snes->beamMasterLast + (1104u - h);
  if (live && v + 1u < 225u)
    return snes->beamMasterLast + snes_clocks_to_line_ahead(snes, 1) + 1104u;
  return snes->beamMasterLast + snes_clocks_to_line_ahead(snes, 262u - v);
}

void snes_sync_master_clock(Snes *snes, uint64_t master_clock) {
  snes_sync_clock(snes, master_clock, true, true);
}

void snes_sync_master_clock_parked(Snes *snes, uint64_t master_clock) {
  snes_sync_clock(snes, master_clock, false, false);
}

void snes_sync_master_clock_boundary(Snes *snes, uint64_t master_clock) {
  snes_sync_clock(snes, master_clock, true, false);
}

static void snes_charge_dma_slot(Snes *snes, uint32_t clocks) {
  if (!clocks) return;
  g_snes_dma_charged += clocks;
  if (s_master_clock_charge_hook) s_master_clock_charge_hook(snes, clocks);
  else snes_sync_master_clock(snes, snes->beamMasterLast + clocks);
}

/* Hardware multiply/divide ($4202-$4206, results $4214-$4217). One step runs
 * per S-CPU bus cycle, eight for a multiply and sixteen for a divide
 * (bsnes cpu-io.cpp:163-192 starts them, timing.cpp:143-168 steps them). The
 * live RDMPY/RDDIV are multiplyResult/divideResult; a read sees the steps
 * that finished before its own cycle, a write those plus its own cycle's.
 *
 * Bus cycles last 6, 8 or 12 clocks and the access clock does not say which.
 * A step is counted per 6 clocks, the shortest cycle: code that waits the
 * documented number of cycles always reads a finished result, and a read in a
 * slower stretch can see a result up to a third of the span early. DRAM
 * refresh (five more steps each line in bsnes) is not counted.
 *
 * Latency applies only to an access whose own clock is known (the interpreter's
 * per-access lead). Compiled code stamps accesses at the end of its block, so
 * an operation it starts, or any access it makes, settles the operation. */
#define SNES_ALU_STEP_CLOCKS 6u
#define SNES_ALU_NO_LEAD 0xffffffffu

static void snes_alu_step(Snes *snes) {
  snes->aluCtr--;
  if (snes->aluKind == 1) {
    if (snes->divideResult & 1) snes->multiplyResult = (uint16_t)(snes->multiplyResult + snes->aluShift);
    snes->divideResult >>= 1;
    snes->aluShift <<= 1;
  } else {
    snes->divideResult = (uint16_t)(snes->divideResult << 1);
    snes->aluShift >>= 1;
    if (snes->multiplyResult >= snes->aluShift) {
      snes->multiplyResult = (uint16_t)(snes->multiplyResult - snes->aluShift);
      snes->divideResult |= 1;
    }
  }
  if (!snes->aluCtr) snes->aluKind = 0;
}

static void snes_alu_settle(Snes *snes) {
  while (snes->aluCtr) snes_alu_step(snes);
}

/* The access clock of the register access at `adr`, or false if unknown. */
static bool snes_alu_access_clock(uint16_t adr, uint64_t *at) {
  extern uint64_t rtl_cpu_master_now(void);
  extern uint32_t interp_bridge_access_lead(uint16_t adr, uint32_t fallback);
  const uint32_t lead = interp_bridge_access_lead(adr, SNES_ALU_NO_LEAD);
  if (lead == SNES_ALU_NO_LEAD) return false;
  *at = rtl_cpu_master_now() + lead;
  return true;
}

/* Run the steps that have happened before this access. */
static void snes_alu_sync(Snes *snes, uint16_t adr, bool is_write) {
  if (!snes->aluCtr) return;
  uint64_t at;
  if (!snes_alu_access_clock(adr, &at) || at < snes->aluEpoch) {
    snes_alu_settle(snes);
    return;
  }
  uint64_t n = (at - snes->aluEpoch) / SNES_ALU_STEP_CLOCKS;
  if (!is_write) n = n ? n - 1 : 0;
  if (n > snes->aluCtr) n = snes->aluCtr;
  snes->aluEpoch += n * SNES_ALU_STEP_CLOCKS;
  while (n--) snes_alu_step(snes);
}

static void snes_alu_start(Snes *snes, uint16_t adr, uint8_t kind, uint8_t steps) {
  snes->aluKind = kind;
  snes->aluCtr = steps;
  if (!snes_alu_access_clock(adr, &snes->aluEpoch)) snes_alu_settle(snes);
}

/* The bits a CPU read of an internal register drives. The others are not
 * connected and read as the CPU's data bus (open bus): $4200-$420F are
 * write-only, $4016 drives the two data lines of port 1, $4017 those of port
 * 2 and its tied-high bits 2-4, $4210 the NMI flag and CPU version, $4211 the
 * IRQ flag, $4212 the VBlank, HBlank and auto-joypad bits. */
uint8_t snes_reg_driven_bits(uint16_t adr) {
  switch(adr) {
    case 0x4016: return 0x03;
    case 0x4017: return 0x1f;
    case 0x4210: return 0x8f;
    case 0x4211: return 0x80;
    case 0x4212: return 0xc1;
    default: return adr >= 0x4213 && adr < 0x4220 ? 0xff : 0x00;
  }
}

/* A CPU read of $4016/$4017 or $4200-$421F: the register's driven bits, the
 * data bus in the rest. */
uint8_t snes_readRegOpenBus(Snes* snes, uint16_t adr, uint8_t open_bus) {
  return snes_regOpenBus(adr, snes_readReg(snes, adr), open_bus);
}

uint8_t snes_regOpenBus(uint16_t adr, uint8_t driven_value, uint8_t open_bus) {
  const uint8_t driven = snes_reg_driven_bits(adr);
  return (uint8_t)((driven_value & driven) | (open_bus & ~driven));
}

uint8_t snes_readReg(Snes* snes, uint16_t adr) {
  snes_timing_horizon_invalidate();   /* reads clear latches and tick $4212 */
  switch(adr) {
    case 0x4210: {
      uint8_t val = 0x2; // CPU version (4 bit)
      // Beam-driven hosts latch independently of NMITIMEN. Keep accepting
      // inNmi for existing frame hosts which explicitly deliver each NMI.
      val |= ((!s_rdnmi_beam_off && snes->rdnmiPending) || snes->inNmi) << 7;
      // Real hardware clears the NMI-pending latch on read. Without this
      // a stale `inNmi=true` would persist across NMI handler exit and
      // produce a spurious second-read=true if anything re-reads $4210
      // before the next NMI fires. (SMW happens to discard the loaded
      // value, but a hardware-correct read-clear costs one store and
      // is the right contract for game #2.)
      snes->inNmi = false;
      snes->rdnmiPending = false;
      return val;
    }
    case 0x4211: {
      /* TIMEUP is the IRQ line: up SNES_IRQ_LINE_DELAY clocks after the match. */
      extern uint64_t rtl_cpu_master_now(void);
      if (!snes_irq_line_up(snes, rtl_cpu_master_now())) return 0;
      uint8_t val = snes->inIrq << 7;
      snes->inIrq = false;
      return val;
    }
    case 0x4212: {
      // Static-recomp h/v-counter model: real hardware updates hPos every
      // dot-clock; recomp has no dot-clock, so each $4212 read advances
      // hPos by a fixed step. Calibrated so a typical busy-wait crosses
      // both edges in ~10-20 reads. Bit 6 = hblank (dots ~1024..1364 of
      // a 1364-dot scanline). See docs/VIRTUAL_HW_CONTRACT.md.
      /* Whole-program interpreter runs already advance the beam from every
       * opcode's measured master clocks. Applying the legacy static-recomp
       * polling tick as well doubles time in $4212 wait loops (SMRPG's boot
       * fades completed in half the reference frame count). Independently
       * clocked native reads have the same contract, without changing APU
       * ownership through g_interp_apu_driving. */
      extern int g_interp_apu_driving;
      if (!g_interp_apu_driving && !snes->cpuReadClocked)
        snes_advance_beam(snes, 64, false, NULL);
      // Bit 7 = vblank. The real frame loop drives vblank via inNmi, not
      // inVblank (inVblank is never set true), so on the static-recomp
      // path bit 7 must be SYNTHESIZED the same way bit 6 is — otherwise a
      // boot vblank-wait loop that polls $4212 bit 7 BEFORE the first NMI
      // (while the single host fiber is blocked in SwitchToFiber and real
      // frame timing is frozen) never sees the edge and spins forever
      // (Super Metroid I_RESET $00:843C: `LDA $4212 / BPL` x4 settle).
      // The synthetic advance shares the live beam helper, so IRQ and
      // auto-joypad edges remain coherent with the reported counters.
      uint8_t val = (snes->autoJoyTimer > 0);
      /* SNESRECOMP_HBLANK_EXACT (default: on with the master-clock APU
       * timeline, RtlApuUseMasterClock): bit 6 is H-blank at the read's
       * own clock (2 clocks into its bus cycle), H >= 1096 or H < 4. 1096 is
       * dot 274, where bsnes sets the flag; MesenCE's 1097 made a wait loop
       * polling $4212 exit one iteration late against bsnes-recorded movies.
       * 0: hPos >= 1024 at the beam's last sync. */
      static int hb_env = -2;
      if (hb_env == -2) { const char *e = getenv("SNESRECOMP_HBLANK_EXACT"); hb_env = e ? e[0] != '0' : -1; }
      extern bool rtl_apu_master_clock(void);
      const bool hb_exact = hb_env >= 0 ? hb_env : rtl_apu_master_clock();
      /* SNESRECOMP_HVBJOY_EXACT (default: on with the master-clock APU
       * timeline): bits 7 and 0 at the read's own clock as well, so no host
       * has to walk the beam ahead of the CPU to show an edge early. Bit 7:
       * the beam is on lines 225-261. Bit 0: the automatic joypad read runs
       * from the first master clock that is 128 past a multiple of 256 and
       * at least 3 after line 225 began, for 4352 clocks (17 x 256; MesenCE
       * InternalRegisters::autoReadClockStart). */
      const bool vj_exact = snes_hvbjoy_exact();
      if (hb_exact || vj_exact) {
        extern uint64_t rtl_cpu_master_now(void);
        extern uint32_t interp_bridge_access_lead(uint16_t adr, uint32_t fallback);
        const uint64_t start = rtl_cpu_master_now();
        const uint32_t lead = interp_bridge_access_lead(0x4212, 20);
        const uint64_t at = start + lead + snes_refresh_stall(snes, start, lead);
        int64_t h;
        int v;
        snes_beam_at_clock(snes, at, &h, &v, NULL);
        if (hb_exact) val |= (h >= 1096 || h < 4) << 6;
        else val |= (snes->hPos >= 1024) << 6;
        if (vj_exact) {
          bool busy = false;
          if (snes->autoJoyRead && v >= 225 && v <= 230) {
            const uint64_t line = at - (uint64_t)h - (uint64_t)(v - 225) * 1364u;
            const uint64_t decided = line + snes_auto_joy_decision_h(line);
            /* Busy from its start, 128 clocks before the decision point, and
             * only in a field whose read the decision let run (the same rule
             * the beam walk latches $4218-$421F by). */
            busy = at + 128u >= decided && at + 128u < decided + 4352u &&
                   snes->autoJoyEnableClock < decided;
          }
          val = (uint8_t)((val & ~1u) | busy | (v >= 225) << 7);
          return val;
        }
      } else {
        val |= (snes->hPos >= 1024) << 6;
      }
      val |= (snes->inVblank || snes->vPos >= 225) << 7;
      return val;
    }
    case 0x4213:
      /* RDIO: readback of the $4201 output latch. Bit 6 is port 1's IOBit
       * and bit 7 is port 2's (which doubles as the PPU counter latch). */
      return joypad_read_iobit();
    case 0x4214:
      snes_alu_sync(snes, adr, false);
      return snes->divideResult & 0xff;
    case 0x4215:
      snes_alu_sync(snes, adr, false);
      return snes->divideResult >> 8;
    case 0x4216:
      snes_alu_sync(snes, adr, false);
      return snes->multiplyResult & 0xff;
    case 0x4217:
      snes_alu_sync(snes, adr, false);
      return snes->multiplyResult >> 8;
    case 0x4016:  /* JOYSER0 — manual joypad read, port 1. */
    case 0x4017:  /* JOYSER1 — manual joypad read, port 2. */
      /* $4016 bit 0 latches both ports; reads shift B through R, then 1s.
       * Bit 0 is Data1 and bit 1 is Data2 — a standard controller drives
       * Data1 only, a multitap drives both. */
      /* $4017 bits 2-4 are tied high. */
      return (uint8_t)(joypad_read_port(snes, adr - 0x4016) | (adr == 0x4017 ? 0x1c : 0));
    /* $4218/9 = port1 Data1, $421A/B = port2 Data1,
     * $421C/D = port1 Data2, $421E/F = port2 Data2. The Data2 pair is only
     * ever driven by a multitap; with none present they read 0 as before. */
    case 0x4218:
    case 0x4219:
    case 0x421a:
    case 0x421b:
    case 0x421c:
    case 0x421d:
    case 0x421e:
    case 0x421f:
      return joypad_auto_read_reg_addr(snes, adr);

    default: {
      return 0;
    }
  }
}

/* SNESRECOMP_REG_TRACE=1 turns on the ad-hoc register breadcrumbs below.
 * They are capped per run, so they are a boot-time aid, not a ring -- read
 * them as "the first N", never as "all of them". */
static int snes_reg_trace_enabled(void) {
  static int v = -1;
  if (v < 0) {
    const char *e = getenv("SNESRECOMP_REG_TRACE");
    v = (e && e[0] && e[0] != '0') ? 1 : 0;
  }
  return v;
}

/* The H/V IRQ condition (bsnes CPU::irqPoll's `irqValid`) for the given
 * settings, as bsnes evaluates it at master clock `at`: either enable bit set,
 * V (if enabled) equal to VTIME and H (if enabled) equal to the H match point,
 * both counters read SNES_IRQ_LINE_DELAY clocks behind `at`. With H disabled the
 * condition holds for the whole of line VTIME. */
static bool snes_irq_condition(const Snes *snes, bool h_en, bool v_en, uint16_t h_timer,
                               uint16_t v_timer, uint64_t at) {
  if (!h_en && !v_en) return false;
  int64_t h;
  int v;
  snes_beam_at_clock(snes, at - SNES_IRQ_LINE_DELAY, &h, &v, NULL);
  if (h == 0 && h_en && v == 241 && h_timer == 339u && (!v_en || v_timer == 240u) &&
      snes_line_clocks(snes, 240u, snes->fieldParity) == 1360u)
    return true;   /* the short line's end-of-line match (snes_irq_short_end_match) */
  if (v_en && v != (int)v_timer) return false;
  if (h_en && h != ((int64_t)h_timer + 1) * 4) return false;
  if (snes_irq_match_blocked((uint32_t)v, (uint32_t)h,
                            snes_line_clocks(snes, (uint32_t)v, snes->fieldParity)))
    return false;
  return true;
}

/* A write that changes the H/V IRQ settings ($4200, $4207-$420A) re-evaluates
 * the condition, and raises the IRQ when it has just become true (a rising edge
 * of the condition, as bsnes' `irqValid.raise`; a condition that was already
 * true and stays true raises nothing). The beam walk only matches a comparator
 * the beam has yet to cross, so this covers what it cannot: V-only enabled, or
 * VTIME moved, while the beam already is on the matching line.
 *
 * bsnes polls directly from the HTIME/VTIME writes, so the evaluation is at the
 * write's own clock; a $4200 write is only seen by the next regular poll
 * (H = 2 mod 4, at most 4 clocks later). The line then rises at that evaluation,
 * which is SNES_IRQ_LINE_DELAY clocks after the match the walk would have set.
 * The write has synced the beam, so beamMasterLast is the write's clock. */
static void snes_irq_reevaluate(Snes *snes, bool old_h_en, bool old_v_en, uint16_t old_h_timer,
                                uint16_t old_v_timer, bool wait_for_poll) {
  if (snes->inIrq || s_raster_irq_beam_off) return;
  uint64_t at = snes->beamMasterLast;
  if (wait_for_poll) {
    int64_t h;
    int v;
    snes_beam_at_clock(snes, at, &h, &v, NULL);
    at += (uint64_t)(((2 - (h & 3)) & 3) ? ((2 - (h & 3)) & 3) : 4);
  }
  if (snes_irq_condition(snes, old_h_en, old_v_en, old_h_timer, old_v_timer, at) ||
      !snes_irq_condition(snes, snes->hIrqEnabled, snes->vIrqEnabled, snes->hTimer,
                          snes->vTimer, at))
    return;
  snes->irqMatchMaster = at - SNES_IRQ_LINE_DELAY;
  snes->inIrq = true;
  snes->dbgIrqLatches++;
  snes->dbgLatchedThisField = 1;
}

static void snes_write_reg_apply(Snes *snes, uint16_t adr, uint8_t val);

void snes_writeReg(Snes* snes, uint16_t adr, uint8_t val) {
  /* IRQ timers and enables, auto-joypad, DMA: drops what the timing horizon
   * knows for every caller, not only the RTL register paths. */
  snes_timing_horizon_invalidate();
  const bool irq_reg = adr == 0x4200 || (adr >= 0x4207 && adr <= 0x420a);
  const bool old_h_en = snes->hIrqEnabled, old_v_en = snes->vIrqEnabled;
  const uint16_t old_h_timer = snes->hTimer, old_v_timer = snes->vTimer;
  snes_write_reg_apply(snes, adr, val);
  if (irq_reg)
    snes_irq_reevaluate(snes, old_h_en, old_v_en, old_h_timer, old_v_timer, adr == 0x4200);
}

static void snes_write_reg_apply(Snes *snes, uint16_t adr, uint8_t val) {
  switch(adr) {
    case 0x4016:
      joypad_write_strobe(snes, val);
      break;
    case 0x4200: {
      if ((val & 0x1) && !snes->autoJoyRead) {
        /* When the automatic read was turned on: a field's read decided
         * before it does not run (snes_auto_joy_decision_h). The write's
         * clock is its bus cycle's, as the CPU core reports it
         * (interp_bridge_access_lead); a host that reports none uses the
         * same 20-clock fallback as the $4212 read. */
        extern uint64_t rtl_cpu_master_now(void);
        extern uint32_t interp_bridge_access_lead(uint16_t adr, uint32_t fallback);
        snes->autoJoyEnableClock = rtl_cpu_master_now() + interp_bridge_access_lead(0x4200, 20);
      }
      snes->autoJoyRead = val & 0x1;
      if(!snes->autoJoyRead) snes->autoJoyTimer = 0;
      snes->hIrqEnabled = val & 0x10;
      snes->vIrqEnabled = val & 0x20;
      /* Env-gated (SNESRECOMP_REG_TRACE). This printed unconditionally for
       * the first 20 writes of every run, in every build, which is both the
       * fprintf(stderr) the project's own rules forbid outright and an
       * actively misleading instrument: the counter runs out mid-session and
       * the line simply STOPS, which reads exactly like the guest having
       * stopped writing the register. It cost a real debugging session. */
      if (snes_reg_trace_enabled()) {
        static int nmi_log = 0;
        if (nmi_log < 20) {
          fprintf(stderr, "[CPU_W] $4200=$%02X (NMI=%d IRQ_h=%d IRQ_v=%d AJR=%d)\n",
                  val, (val >> 7) & 1, (val >> 4) & 1, (val >> 5) & 1, val & 1);
          nmi_log++;
        }
      }
      const bool nmi_was_enabled = snes->nmiEnabled;
      snes->nmiEnabled = val & 0x80;
      if (!nmi_was_enabled && snes->nmiEnabled && snes->rdnmiPending &&
          g_snes_late_nmi_hook)
        g_snes_late_nmi_hook();
      if(!snes->hIrqEnabled && !snes->vIrqEnabled) {
        snes->inIrq = false;
      }
      /* A rising NMITIMEN.7 while RDNMI is still set (vblank, $4210 unread)
       * raises the NMI (bsnes nmitimenUpdate): hosts take it from
       * nmiEnabled && rdnmiPending, so nothing is latched here. A V-IRQ
       * enabled on its line is re-evaluated by snes_writeReg. */
      break;
    }
    case 0x4201: {
      if(!(val & 0x80) && snes->ppuLatch) {
        // latch the ppu
        ppu_read(g_ppu, 0x37);
      }
      snes->ppuLatch = val & 0x80;
      /* Bit 6 -> port 1 IOBit, bit 7 -> port 2 IOBit. A multitap uses its
       * port's line to select which pad pair it reports. */
      joypad_write_iobit(snes, val);
      break;
    }
    case 0x4202: {
      snes->multiplyA = val;
      break;  
    }
    case 0x4203: {
      /* A write while an operation runs only clears RDMPY; it does not
       * restart (bsnes cpu-io.cpp:163-164). Otherwise B:A is loaded into
       * RDDIV and shifted out, leaving B there once the steps are done. */
      snes_alu_sync(snes, adr, true);
      snes->multiplyResult = 0;
      if (snes->aluCtr) break;
      snes->divideResult = (uint16_t)(val << 8 | snes->multiplyA);
      snes->aluShift = val;
      snes_alu_start(snes, adr, 1, 8);
      break;
    }
    case 0x4204: {
      snes->divideA = (snes->divideA & 0xff00) | val;
      break;
    }
    case 0x4205: {
      snes->divideA = (snes->divideA & 0x00ff) | (val << 8);
      break;
    }
    case 0x4206: {
      /* RDMPY takes the dividend at once; the quotient is built a bit per
       * step in RDDIV, shifting out its old contents (bsnes
       * cpu-io.cpp:184-192). Ignored for starting while an operation runs. */
      snes_alu_sync(snes, adr, true);
      snes->multiplyResult = snes->divideA;
      if (snes->aluCtr) break;
      snes->aluShift = (uint32_t)val << 16;
      snes_alu_start(snes, adr, 2, 16);
      break;
    }
    case 0x4207: {
      snes->hTimer = (snes->hTimer & 0x100) | val;
      break;
    }
    case 0x4208: {
      snes->hTimer = (snes->hTimer & 0x0ff) | ((val & 1) << 8);
      break;
    }
    case 0x4209: {
      snes->vTimer = (snes->vTimer & 0x100) | val;
      /* Was this target programmed into the PAST? A raster chain schedules its
       * next split from inside the current one, so the new target is normally
       * a few lines ahead of the beam. If it is already behind, the comparator
       * cannot match until the counter wraps — and by then the NMI has reset
       * the chain, so the split is lost for good.
       *
       * This is the one failure an external probe cannot see: the comparator
       * stays armed, the beam keeps sweeping, nothing is "missed" on the target
       * line because the beam is never on it. It looks exactly like a scene
       * that simply has no split there. */
      /* Only while the beam is in the VISIBLE field. A target programmed
       * during vblank is for the next field and is legitimately "behind" the
       * current beam position — counting it would flag correct scheduling as a
       * fault, which is how an instrument invents a regression. */
      if (snes->vIrqEnabled && snes->vPos < 225u &&
          snes->vTimer < snes->vPos) {
        snes->dbgTargetInPast++;
        snes->dbgLastPastTarget = snes->vTimer;
        snes->dbgLastPastBeam = snes->vPos;
      }
      break;
    }
    case 0x420a: {
      snes->vTimer = (snes->vTimer & 0x0ff) | ((val & 1) << 8);
      break;
    }
    case 0x420b: {
      /* Log DMA triggers */
      { static int dma420b_log = 0;
        if (snes_reg_trace_enabled() && val != 0 && dma420b_log < 30) {
          for (int ch = 0; ch < 8; ch++) {
            if (val & (1 << ch)) {
              DmaChannel *c = &snes->dma->channel[ch];
              fprintf(stderr, "[DMA_TRIG] ch%d bAdr=$%02X src=%02X:%04X size=$%04X\n",
                      ch, c->bAdr, c->aBank, c->aAdr, c->size);
            }
          }
          dma420b_log++;
        }
      }
      for (int ch = 0; ch < 8; ch++) {
        if (val & (1 << ch)) {
          DmaChannel *c = &snes->dma->channel[ch];
          ppudma_record_dma(ch, c->fromB, c->aBank, c->aAdr, c->bAdr, c->size);
        }
      }
      /* Account for the transfer's guest time. On hardware a
       * general-purpose DMA halts the CPU for ~8 master clocks per byte plus
       * small per-channel setup; this loop used to complete the whole
       * transfer in ZERO guest time. That is not a rounding error: a scene
       * load moves enough data that the free time let the loader finish its
       * lag blocks measurably earlier than hardware (33/46/32 frames vs
       * Mesen's 36/47/35 for the identical flow), which shifted the parity
       * of the pass that spawns the mechs — and the sprite hover (gated on
       * the pass counter) then paired with the wrong animation phase,
       * publishing Y±1 sprite tables hardware never shows. See
       * gundamwing-parity-root-cause. Legacy render-owned hosts retain that
       * bulk charge; beam-owned hosts advance the same real unit's slots so
       * concurrent HDMA and field cuts observe the payload in bus order. */
      {
        /* SNESRECOMP_DMA_ALIGN (default 1): hardware alignment
         * (snes_dma_halt_clocks), placed by where the write falls in the
         * CPU's bus cycles (g_snes_dma_edge_hook). 0 keeps the old flat
         * 12 + sum(8 + 8 n). SNESRECOMP_DMA_LEAD (master clocks from the
         * instruction's start to the end of the bus cycle after the write)
         * and SNESRECOMP_DMA_END_SPEED (the preempted cycle's speed) override
         * the derived values, for experiments. */
        static int dma_align = -1, dma_lead_env = -1, dma_end_speed_env = -1;
        if (dma_align < 0) {
          const char *e = getenv("SNESRECOMP_DMA_ALIGN");
          dma_align = !(e && e[0] == '0');
          /* SNESRECOMP_DMA_LEAD=N: override the master clocks from instruction start to the end of the bus cycle after the $420B write. */
          if ((e = getenv("SNESRECOMP_DMA_LEAD"))) dma_lead_env = atoi(e);
          /* SNESRECOMP_DMA_END_SPEED=N: override the speed (master clocks) of the bus cycle the DMA preempts. */
          if ((e = getenv("SNESRECOMP_DMA_END_SPEED"))) dma_end_speed_env = atoi(e);
        }
        uint64_t body = 0;
        for (int ch = 0; ch < 8; ch++) {
          if (val & (1 << ch)) {
            uint32_t n = snes->dma->channel[ch].size;
            if (n == 0) n = 0x10000;
            body += 8 + (uint64_t)n * 8;
          }
        }
        uint64_t dma_startup = 12, dma_tail = 0, dma_wait = 0;
        uint64_t dma_master = dma_startup + body;
        if (dma_align && !val) {
          dma_master = 0;  /* no channel: no transfer, no time */
        } else if (dma_align) {
          extern uint64_t rtl_cpu_master_now(void);
          const uint64_t now = rtl_cpu_master_now();
          /* Unknown placement: a FastROM STA abs followed by a FastROM
           * instruction with an operand (measured on MesenCE). */
          SnesDmaEdge edge = {24u, 6u, 6u};
          if (g_snes_dma_edge_hook && !g_snes_dma_edge_hook(0x420b, &edge))
            edge = (SnesDmaEdge){24u, 6u, 6u};
          uint64_t lead = (uint64_t)edge.write_end + edge.next;
          uint32_t preempted = edge.preempted;
          if (dma_lead_env >= 0) lead = (uint64_t)dma_lead_env;
          if (dma_end_speed_env > 0) preempted = (uint32_t)dma_end_speed_env;
          uint64_t start = now + lead;
          /* MesenCE's HDMA init event (line 0, H = 12 + (line start & 7))
           * takes a CPU cycle start of its own, then another for the HDMA
           * init itself, even with no HDMA channel on; a pending DMA waits
           * for both. Measured with the write's cycle and the next one 6
           * clocks each (the next an opcode fetch). */
          {
            const uint64_t line = snes->beamMasterLast - snes->hPos;
            const uint64_t line0 = snes->vPos == 0 ? line : snes->vPos == 261 ? line + 1364u : 0;
            if (line0) {
              const uint64_t ev = line0 + 12u + (line0 & 7u);
              const uint64_t next_fetch = start - edge.next, write_cycle = next_fetch - 6u;
              if (ev > write_cycle - 6u && ev <= next_fetch) start += 6u;
              else if (ev > next_fetch && ev <= start) start += 12u;
            }
          }
          /* The cycles up to `start` are the instruction's and the next
           * cycle's own, charged as they run; only the halt is charged here. */
          dma_master = snes_dma_halt_clocks(start, body, preempted, &dma_startup, &dma_tail);
          dma_wait = start - now;
        }
        { static int dma_log = -1;
          if (dma_log < 0) dma_log = getenv("SNESRECOMP_DMA_LOG") != NULL;
          extern uint64_t rtl_cpu_master_now(void);
          if (dma_log) fprintf(stderr, "[dma] now=%llu ch=%02X body=%llu charge=%llu\n",
                               (unsigned long long)rtl_cpu_master_now(), val,
                               (unsigned long long)body, (unsigned long long)dma_master); }
        /* SnesInit installs the CpuState-clock charge; a host that drives
         * the beam itself installs its own (see snes.h). With no hook the
         * device layer advances its own beam, so snes.c needs no CpuState. */
        if (!snes->hdmaBeamOff && val) {
          /* Beam-owned HDMA can observe this upload while the CPU is halted.
           * Start once, then charge the actual unit's slots in payload order;
           * a bulk precharge puts every byte after all intervening HDMA/field
           * edges. Retain the established startup/alignment/tail convention. */
          extern uint64_t rtl_cpu_master_now(void);
          dma_startDma(snes->dma, val, false);
          s_dma_beam.from = rtl_cpu_master_now();
          s_dma_beam.wait = dma_wait;
          s_dma_beam.stalls = s_dma_beam.next = 0;
          s_dma_beam.active = true;
          snes_charge_dma_slot(snes, (uint32_t)dma_startup);
          dma_runDmaTimed(snes->dma, snes_charge_dma_slot);
          s_dma_beam.active = false;
          snes_charge_dma_slot(snes, (uint32_t)dma_tail);
          break;
        }
        g_snes_dma_charged += dma_master;
        if (s_master_clock_charge_hook) {
          s_master_clock_charge_hook(snes, dma_master);
        } else {
          while (dma_master) {
            uint32_t chunk = dma_master > 0xffffffffull
                ? 0xffffffffu : (uint32_t)dma_master;
            snes_advance_master_cycles(snes, chunk);
            dma_master -= chunk;
          }
        }
      }
      dma_startDma(snes->dma, val, false);
      while (dma_cycle(snes->dma)) {}
      break;
    }
    case 0x420c: {
      /* LLE (and AOT via recomp_write_internal_reg) both land here. Presentation
       * draws (SimpleHdma) re-arm from this latch — without it, LLE games keep
       * last_hdmaen at 0 and wipe channel hdmaActive before every present. */
      g_snesrecomp_last_hdmaen = val;
      ppu_wlog_note_reg(0x420C, val);
      /* A per-line fact as much as any PPU register: a raster handler can
       * switch channels on mid-field, and a frame-model host that samples the
       * mask once at render time never sees them. */
      ppu_rasterRecord(0x420C, snes->vPos, val);
      dma_startDma(snes->dma, val, true);
      break;
    }
    default: {
      break;
    }
  }
}

uint8_t snes_read(Snes* snes, uint32_t adr) {
  uint8_t bank = adr >> 16;
  adr &= 0xffff;
  if(bank == 0x7e || bank == 0x7f) {
    return snes->ram[((bank & 1) << 16) | adr]; // ram
  }
  if(bank < 0x40 || (bank >= 0x80 && bank < 0xc0)) {
    if(adr < 0x2000) {
      return snes->ram[adr]; // ram mirror
    }
    if(adr >= 0x2100 && adr < 0x2200) {
      return snes_readBBus(snes, adr & 0xff); // B-bus
    }
    if (adr == 0x4016 || adr == 0x4017)
      return snes_readReg(snes, adr);
    if(adr >= 0x4200 && adr < 0x4220 || adr >= 0x4218 && adr < 0x4220) {
      return snes_readReg(snes, adr); // internal registers
    }
    if(adr >= 0x4300 && adr < 0x4380) {
      return dma_read(snes->dma, adr); // dma registers
    }
  }
  // read from cart
  return cart_read(snes->cart, bank, adr);
}

void snes_write(Snes* snes, uint32_t adr, uint8_t val) {
  uint8_t bank = adr >> 16;
  adr &= 0xffff;
  if(bank == 0x7e || bank == 0x7f) {
    uint32_t addr = ((bank & 1) << 16) | adr;
    uint8_t old = snes->ram[addr];
    snes->ram[addr] = val; // ram
    snes_note_direct_wram_write(addr, val, "snes_write");
#if SNESRECOMP_TRACE
    snes_trace_direct_wram_write(addr, old, val);
#endif
#if SNESRECOMP_REVERSE_DEBUG
    { extern void debug_on_wram_write_byte(uint32_t, uint8_t, uint8_t);
      debug_on_wram_write_byte(addr, old, val); }
#endif
  }
  if(bank < 0x40 || (bank >= 0x80 && bank < 0xc0)) {
    if(adr < 0x2000) {
      uint8_t old = snes->ram[adr];
      snes->ram[adr] = val; // ram mirror
      snes_note_direct_wram_write((uint32_t)adr, val, "snes_write_mirror");
#if SNESRECOMP_TRACE
      snes_trace_direct_wram_write((uint32_t)adr, old, val);
#endif
#if SNESRECOMP_REVERSE_DEBUG
      { extern void debug_on_wram_write_byte(uint32_t, uint8_t, uint8_t);
        debug_on_wram_write_byte((uint32_t)adr, old, val); }
#endif
    }
    if(adr >= 0x2100 && adr < 0x2200) {
      snes_writeBBus(snes, adr & 0xff, val); // B-bus
    }
    if(adr >= 0x4200 && adr < 0x4220) {
      snes_writeReg(snes, adr, val); // internal registers
    }
    if(adr == 0x4016) {
      snes_writeReg(snes, adr, val); // manual joypad strobe
    }
    if(adr >= 0x4300 && adr < 0x4380) {
      dma_write(snes->dma, adr, val); // dma registers
      /* S-DD1 spies on DMA channel register writes */
      if (snes->cart && snes->cart->type == CART_SDD1 && snes->cart->sdd1)
        sdd1_dma_channel_write(snes->cart->sdd1, adr, val);
      if (cart_has_sdd1(snes->cart))
        sdd1_dma_channel_write(snes->cart->sdd1, adr, val);
    }
    if(adr >= 0x2100 && adr < 0x4400) {
      debug_server_on_reg_write(adr, val);
    }
  }
  // write to cart
  cart_write(snes->cart, bank, adr, val);
}
