
#ifndef SNES_H
#define SNES_H

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdbool.h>

typedef struct Snes Snes;
typedef void (*SnesMasterClockChargeHook)(Snes *snes, uint64_t clocks);
typedef void (*SnesWramWriteLogHook)(uint32_t ram_off, uint8_t value,
                                     const char *via);

#include "cpu.h"
#include "apu.h"
#include "dma.h"
#include "ppu.h"
#include "cart.h"
#include "saveload.h"

struct Snes {
  Cpu* cpu;
  Apu* apu;
  Ppu* ppu;
  Dma* dma;
  Cart* cart;
  uint16 input1_currentState;
  uint16 input2_currentState;
  bool joypadStrobe;
  uint8_t joypad1Index;
  uint8_t joypad2Index;
  uint16_t joypad1Latched;
  uint16_t joypad2Latched;
  bool disableRender;

  // ram data port ($2180-$2183)
  uint32_t ramAdr;
  uint8_t *ram;

  // Guest-visible RDNMI latch. Serialized explicitly in RTLS v10, outside
  // the frozen hPos..divideResult blob so older snapshots keep their layout.
  bool rdnmiPending;

  // Host read scope, not guest state. The caller has charged this access to
  // its master clock; HVBJOY must not add the legacy polling advance too.
  bool cpuReadClocked;
  /* Transient recursion guard while a live event charges the host CPU.
   * Never survives a synchronization call or belongs in a snapshot. */
  bool cpuClockSyncing;
  /* Host ownership: beam evaluates live PPU line/status state for BFD;
   * its later picture replay must not become another hardware scanline. */
  bool ppuBeamState;

  // Field parity: toggles each time the beam wraps to V=0, false after reset.
  // Line 240 of a field with it set is the short line (snes.c). Serialized
  // explicitly in RTLS v12, outside the frozen hPos..divideResult blob.
  bool fieldParity;

  /* Multiply/divide in flight ($4203/$4206), outside the frozen
   * hPos..divideResult blob; serialized explicitly in RTLS v13. aluKind: 0
   * none, 1 multiply, 2 divide. aluCtr: steps left. aluShift: the addend or
   * divisor register. aluEpoch: access clock the next step is counted from. */
  uint8_t aluKind;
  uint8_t aluCtr;
  uint32_t aluShift;
  uint64_t aluEpoch;

  // Host timing anchor; excluded from savestates and reconciled after load.
  uint64_t beamMasterLast;
  /* Master clock of the H/V comparator match that set inIrq (0: unknown).
   * Serialized with the CPU clock. The
   * IRQ line rises SNES_IRQ_LINE_DELAY clocks after the match ($4211 reads it
   * from then) and the CPU sees it SNES_IRQ_SEEN_DELAY clocks after it
   * (bsnes CPU::irqPoll: counters compared 10 clocks late, polled every 4). */
  uint64_t irqMatchMaster;

  // Master clock of the $4200 write that last turned the automatic joypad
  // read on (0: on since before any field). A field's read runs only if it
  // was on at the read's decision point (snes.c). Serialized with the CPU clock.
  uint64_t autoJoyEnableClock;
  uint32_t hdmaSetupWork, hdmaSetupH;

  // --- saveload blob starts here (hPos .. divideResult) ---
  uint16_t hPos;
  uint16_t vPos;
  double apuCatchupCycles;
  // nmi / irq
  bool hIrqEnabled;
  bool vIrqEnabled;
  bool nmiEnabled;
  uint16_t hTimer;
  uint16_t vTimer;
  bool inNmi;
  bool inIrq;

  /* IRQ comparator instrumentation. A frame-model host cannot measure these
   * from outside: polling the debug server tops out around 20 samples/second
   * against a 60 Hz field, so a match that is swept over is invisible to any
   * external probe. Counted here, they are exact.
   *   dbgIrqLatches   comparator matches that asserted the IRQ line
   *   dbgIrqMissed    FIELDS that ended with the comparator armed and nothing
   *                   latched — i.e. the beam stepped OVER the target, which
   *                   the window test (target inside [h, h+span)) turns into
   *                   no interrupt at all rather than a late one
   *   dbgLastMissedLine  the vTimer value in force when that last happened */
  uint32_t dbgIrqLatches;
  uint32_t dbgIrqMissed;
  uint16_t dbgLastMissedLine;
  uint8_t  dbgLatchedThisField;
  /* Overshoot: arrived on the target line already past the target column, so
   * the match cannot fire this field. The one number that separates "the beam
   * stepped over the interrupt" from "the game never asked for one". */
  uint32_t dbgIrqOvershot;
  uint32_t dbgMissDedupe;
  uint16_t dbgLastOvershotLine;
  uint16_t dbgLastOvershotBy;
  /* Targets programmed behind the beam — see the comment at the $4209 write. */
  uint32_t dbgTargetInPast;
  uint16_t dbgLastPastTarget;
  uint16_t dbgLastPastBeam;
  /* Where the beam actually was when the host delivered NMI, and how far
   * behind the CPU the beam had fallen at that moment. On hardware NMI is a
   * vblank event, so the beam is at ~line 225-262; a value inside the visible
   * field means the host's frame boundary and the PPU's field boundary have
   * drifted apart, and every split the NMI schedules for an early line is
   * already in the past. */
  uint16_t dbgNmiBeamLine;
  uint32_t dbgNmiLateCount;
  uint64_t dbgBeamLagAtNmi;
  bool inVblank;
  /* Beam-timeline HDMA (upstream default): snes_advance_beam runs
   * dma_doHdma at h=1024 of each visible line and dma_initHdma at the field
   * wrap. A frame-model host whose render loop walks the REAL HDMA tables
   * per line (dma_initHdma + dma_doHdma in its draw_ppu_frame) must turn
   * this off via snes_set_hdma_beam_enabled(snes, false), or the tables are
   * consumed twice per frame. Inverted storage so a zeroed struct (tests
   * build Snes on the stack) gets the upstream default: 0 = enabled. */
  bool hdmaBeamOff;
  // joypad
  bool autoJoyRead;
  uint16_t autoJoyTimer;
  bool ppuLatch;
  // multiplication/division
  uint8_t multiplyA;
  uint16_t multiplyResult;
  uint16_t divideA;
  uint16_t divideResult;
};

Snes* snes_init(uint8_t *ram);
void snes_free(Snes* snes);
void snes_reset(Snes* snes, bool hard);
// used by dma, cpu
uint8_t snes_readBBus(Snes* snes, uint8_t adr);
void snes_writeBBus(Snes* snes, uint8_t adr, uint8_t val);
uint8_t snes_read(Snes* snes, uint32_t adr);
void snes_write(Snes* snes, uint32_t adr, uint8_t val);
uint8_t snes_readReg(Snes* snes, uint16_t adr);
uint8_t snes_reg_driven_bits(uint16_t adr);
uint8_t snes_readRegOpenBus(Snes* snes, uint16_t adr, uint8_t open_bus);
/* Combine the driven register bits with the CPU's open bus. */
uint8_t snes_regOpenBus(uint16_t adr, uint8_t driven, uint8_t open_bus);
void snes_writeReg(Snes* snes, uint16_t adr, uint8_t val);
/* Called by a $4200 write that raises NMITIMEN.7 while RDNMI is still set
 * (the NMI follows the next instruction). NULL: nobody watches. The exact
 * beam driver sets it for its late-NMI event stop (beam_frame_driver.h). */
extern void (*g_snes_late_nmi_hook)(void);
uint16_t SwapInputBits(uint16_t x);


// snes_other.c functions:

bool snes_loadRom(Snes* snes, const uint8_t* data, int length);
/* Savestate format version for snes_saveload layout (RTLS header). */
void snes_saveload_set_version(uint32_t version);
uint32_t snes_saveload_get_version(void);
void snes_saveload(Snes *snes, SaveLoadInfo *sli);
void snes_catchupApu(Snes *snes);
/* Reconcile the host beam anchor while retaining restored device timestamps. */
void snes_rebase_master_clock(Snes *snes, uint64_t master_clock);
void snes_advance_master_cycles(Snes *snes, uint32_t clocks);
/* CPU execution observer: live beam-owned HDMA charges the installed host
 * clock hook and walks its additional elapsed time. The raw advance above
 * instead walks an already-accounted physical interval. */
void snes_sync_master_clock(Snes *snes, uint64_t master_clock);
/* Walk physical waiting time without charging stalls again: WAI/idle parks
 * already include the interval during which HDMA holds the CPU bus. */
void snes_sync_master_clock_parked(Snes *snes, uint64_t master_clock);
/* Settle executed CPU time up to a physical field boundary. New HDMA stalls
 * are charged to the CPU but remain beam debt beyond that boundary. */
void snes_sync_master_clock_boundary(Snes *snes, uint64_t master_clock);
/* Scope an independently clocked CPU read. Restore the returned value after
 * dispatch. The caller must synchronize the beam to the charged read clock;
 * ReadRegOpenBus does this for HVBJOY when this scope is active. */
static inline bool snes_set_cpu_read_clocked(Snes *snes, bool clocked) {
  bool previous = snes->cpuReadClocked;
  snes->cpuReadClocked = clocked;
  return previous;
}
/* A host that drives the beam itself (its own per-opcode hPos/vPos walk)
 * must install this: a $420B DMA's guest time is charged through it, and the
 * default (SnesInit installs one) advances g_cpu.master_cycles and syncs the
 * beam, which on such a host moves hPos/vPos behind its back -- the lines
 * crossed never get their HDMA step, the frame-end crossing is never counted
 * and the APU never gets the time. Such a host must also set
 * g_interp_apu_driving, or every $4212 read adds a synthetic 64-clock beam
 * step that can jump over h=1024 and drop that line's HDMA transfer (SimCity
 * scenario view: every 4th scanline one line late, issue #63). */
void snes_set_master_clock_charge_hook(SnesMasterClockChargeHook hook);

/* Where a general DMA ($420B write) sits in the CPU's bus cycles. The DMA
 * becomes pending at the end of the write's bus cycle, the CPU's next bus
 * cycle still runs whole, and the DMA takes the bus before the one after it
 * (the preempted cycle); it ends on a whole cycle of that cycle's speed. */
typedef struct SnesDmaEdge {
  uint32_t write_end;  /* master clocks from the instruction's start to the end of the write's bus cycle */
  uint32_t next;       /* the bus cycle after it: master clocks */
  uint32_t preempted;  /* the cycle the DMA takes the bus before: its speed (6, 8 or 12) */
} SnesDmaEdge;
/* Fills `edge` for the $420B write being made, or returns false when the
 * caller does not know where in its instruction the write falls (then snes.c
 * assumes a FastROM STA abs: 24, 6, 6). Installed by the interpreter bridge. */
extern bool (*g_snes_dma_edge_hook)(uint16_t adr, SnesDmaEdge *edge);
/* Master clocks a general DMA of `body` clocks (per enabled channel 8, plus 8
 * per byte) halts the CPU for, counted from `start`, the end of the bus cycle
 * after the $420B write: up to the next 8-clock boundary (1-8 clocks), 8 of
 * set-up, the body, then up to the end of a whole `preempted`-speed cycle
 * (1-`preempted` clocks, counted from the DMA's own start). `startup` and
 * `tail` (optional) receive the parts before and after the body. */
uint64_t snes_dma_halt_clocks(uint64_t start, uint64_t body, uint32_t preempted,
                              uint64_t *startup, uint64_t *tail);
/* The same placement for a line's HDMA: requested at the first CPU step
 * boundary at or after `trigger` (H=1104), it takes the bus at `*start`, the
 * end of the bus cycle after the one that saw the request, before a cycle of
 * speed `*preempted`. False when the caller does not know its cycles there
 * (then a fixed 18 clocks of synchronization are charged). Installed by the
 * interpreter bridge; consulted only outside a general DMA. */
extern bool (*g_snes_hdma_edge_hook)(uint64_t trigger, uint64_t *start, uint32_t *preempted);
/* Notified on every direct WRAM store that bypasses cpu_write8/16 (WMDATA
 * $2180, snes_write's WRAM and mirror stores, i.e. DMA A-bus writes). */
void snes_set_wram_write_log_hook(SnesWramWriteLogHook hook);
/* Next comparator edge for hosts that deliver each raster IRQ separately. */
void snes_set_hdma_beam_enabled(Snes *snes, bool enabled);
void snes_set_ppu_beam_enabled(Snes *snes, bool enabled);
/* Raster-IRQ ownership. A frame-model host that runs the CPU half of a frame
 * first and then delivers every H/V IRQ from its own raster walk, at the line
 * the comparator names, owns the comparator: the CPU-half beam must not ALSO
 * latch it. Latched there, the IRQ has no deliverer inside the CPU half, and
 * the bridge -- which yields to its scheduler whenever an IRQ is pending with
 * I clear -- returns on every instruction from that line to the end of the
 * frame, freezing the guest. Default: enabled (the beam latches). Host policy,
 * not guest state: kept out of the Snes struct and so out of savestates. */
void snes_set_raster_irq_beam_enabled(bool enabled);
/* RDNMI ownership is independent of IRQ/HDMA and field observers. Frame
 * hosts supplying inNmi pulses select false at setup to avoid a second beam
 * edge. Default true; host policy, outside serialized guest state. */
void snes_set_rdnmi_beam_enabled(bool enabled);
/* H/V IRQ timing (bsnes CPU::irqPoll): the comparator matches at H = (HTIME + 1) * 4
 * (any H with V only: the line's start), compares counters 10 clocks behind the
 * beam and is polled every 4 clocks (H = 2 mod 4): the line rises 10 clocks after
 * the match and the CPU's interrupt logic sees it at the next poll, 14 after. The
 * CPU takes it after an instruction whose last bus cycle starts at or after that
 * point (CPU::lastCycle), the rule the NMI already follows. */
#define SNES_IRQ_LINE_DELAY 10u
#define SNES_IRQ_SEEN_DELAY 14u
/* The comparator's H match point in master clocks: (HTIME + 1) * 4, 0 with V only. */
#define SNES_IRQ_TARGET_H(s) ((s)->hIrqEnabled ? ((uint32_t)(s)->hTimer + 1u) * 4u : 0u)
/* True when the H/V IRQ line (not a coprocessor's) is up at master clock `now`. */
bool snes_irq_line_up(const Snes *snes, uint64_t now);
bool snes_next_irq_master(const Snes *snes, uint64_t now, uint64_t *out);

/* Master clocks from the current beam position to the next programmed H/V IRQ
 * match, or 0 when none is scheduled (or one is already pending).
 *
 * For a frame-model host this is a SCHEDULER bound, not a step size: run the
 * CPU only up to the next event, so it cannot execute past a raster split and
 * make the IRQ arrive late. snes_advance_beam's comparator is a window test
 * (target inside [h, h+span)), so an overshoot yields no IRQ at all rather
 * than a late one — and a split scheduled two scanlines after the one that
 * scheduled it, as Gundam Wing does at $00:888E, is lost outright. */
uint32_t snes_master_clocks_until_irq(const Snes *snes);
/* True when the H/V comparator matches at the beam's own position, not yet
 * latched: the walk latches it on its next clock. */
bool snes_irq_match_at_beam(const Snes *snes);

/* Clocks to the start of scanline `line`, for a host that needs to place its
 * frame boundary on the PPU's field boundary. See the implementation. */
uint32_t snes_master_clocks_until_line(const Snes *snes, uint32_t line);

/* Master clocks line v lasts in a field whose fieldParity is `parity`: 1364,
 * or 1360 for the short line 240 (SNESRECOMP_SHORT_LINE). A field's parity
 * is snes->fieldParity from its V=225 until the beam wraps to V=0. */
uint32_t snes_line_clocks(const Snes *snes, uint32_t v, bool parity);

/* The next point where the beam walk can run HDMA (a visible line's H=1104
 * point, else the next line start), UINT64_MAX without beam HDMA. O(1) and
 * never later than snes_next_beam_stall. */
uint64_t snes_next_beam_point(const Snes *snes);
/* The next master clock at which the beam walk charges the CPU (an HDMA
 * transfer point of a visible line that transfers, or the field's HDMA set-up
 * at the start of line 0), UINT64_MAX when none can (no HDMA channel enabled,
 * or the beam runs no HDMA). A walk to an earlier clock charges nothing. */
uint64_t snes_next_beam_stall(const Snes *snes);

/* Timing horizon (runner/src/timing_horizon.h). Host accounting only, never
 * saved. CMake SNESRECOMP_TIMING_HORIZON defaults to ON for every
 * runner.cmake build (=OFF compiles it out). A build outside runner.cmake
 * (unit tests compiling a few sources directly, cosim) has it out unless it
 * defines it: those source lists need not carry its state. */
#ifndef SNESRECOMP_TIMING_HORIZON
#define SNESRECOMP_TIMING_HORIZON 0
#endif
#if defined(SNES_COSIM) && SNESRECOMP_TIMING_HORIZON
#undef SNESRECOMP_TIMING_HORIZON
#define SNESRECOMP_TIMING_HORIZON 0
#endif
typedef struct SnesTimingHorizon {
  /* The interpreter's post-opcode timing work (refresh, beam, coprocessor
   * clock, APU batch) is pure counter arithmetic for an opcode that ends
   * below `interp`, provided the clock before it is still `base` and the
   * beam is still anchored at `beam_base`. 0 = always run it in full. */
  uint64_t interp;
  uint64_t base;
  uint64_t beam_base;
  /* A DRAM refresh charge from the watermark up to a clock below `refresh`
   * only moves the watermark (common_cpu_infra.c); 0 = unknown. Kept by the
   * refresh code, unchanged by such moves. */
  uint64_t refresh;
  /* snes_next_beam_point and the host's next H/V IRQ latch, each computed
   * with the beam anchored at its _base clock; UINT64_MAX = not cached. */
  uint64_t beam_point, beam_point_base;
  uint64_t irq_latch, irq_latch_base;
  bool refresh_at_beam;   /* the refresh rule `refresh` is for */
  bool apu_accum;         /* the opcode's clocks join the APU batch */
  /* The batch rule for both tiers: 0 = not known, 1 = clocks join the batch,
   * 2 = they do not. It follows the APU frame timeline and the cart. */
  uint8_t apu_rule;
  bool cart_sync;         /* a coprocessor follows every instruction */
  /* Verify mode only: interpreted opcodes the fast path would have taken
   * (each checked against the full path) and those it would not; compiled
   * boundaries whose refresh charge, beam point or IRQ latch came from the
   * horizon (each checked too). */
  uint64_t verify_fast, verify_slow;
  uint64_t verify_refresh, verify_beam_point, verify_irq_latch;
} SnesTimingHorizon;
extern SnesTimingHorizon g_snes_hz;
/* Something the horizon was computed from changed: recompute before the next
 * fast path. */
static inline void snes_timing_horizon_invalidate(void) {
#if SNESRECOMP_TIMING_HORIZON
  g_snes_hz.interp = 0;
  g_snes_hz.beam_point_base = UINT64_MAX;
  g_snes_hz.irq_latch_base = UINT64_MAX;
  g_snes_hz.apu_rule = 0;
#endif
}
/* The first master clock at which syncing the beam could do more than move
 * hPos and beamMasterLast along the current line: its end, its HDMA point,
 * its IRQ match. 0 when even the next clock might (beam held, at a line
 * start, auto-joypad timer running, an overshoot not yet recorded). */
uint64_t snes_beam_quiet_until(const Snes *snes);

/* DRAM refresh at the beam (SNESRECOMP_REFRESH_AT_BEAM): 40 master clocks at
 * a fixed H of every line, charged per point the CPU crosses. */
bool snes_refresh_at_beam(void);
/* The first refresh point after master clock `after`. */
uint64_t snes_next_refresh(const Snes *snes, uint64_t after);
/* The first HDMA run point (H=1104, V<225) after master clock `after`. */
uint64_t snes_next_hdma_master(const Snes *snes, uint64_t after);

/* 40 when a refresh point lies from `start` to `start + lead` (an access
 * `lead` clocks into the instruction that began at `start` follows its stall,
 * which the clock only pays at the instruction's end), else 0. */
uint32_t snes_refresh_stall(const Snes *snes, uint64_t start, uint32_t lead);

/* Freeze (1) / release (0) the beam across an IRQ handler dispatch — see the
 * comment on the implementation. The host's frame loop brackets
 * interp_bridge_run_interrupt with this for raster IRQs. */
void snes_beam_hold(int hold);

extern int snes_frame_counter;
/* Master clocks charged for general DMA since power-on: a frame driver that
 * needs to tell an instruction's own cycles from the DMA it started (the DMA
 * runs in the next instruction's first cycle on hardware) reads the change. */
extern uint64_t g_snes_dma_charged;

#endif
