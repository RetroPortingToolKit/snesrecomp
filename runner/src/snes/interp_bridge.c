/*
 * interp_bridge.c — interp816 <-> AOT bridge. See interp_bridge.h and
 * docs/MULTI_TIER.md.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "interp_bridge.h"
#include "hle_func.h"
#include "cpu_plain_rom_read.h"
#include "interp816.h"
#include "tier2_capture.h"
#include "cpu_trace.h"
#include "snes.h"   /* Snes, apuCatchupCycles, snes_catchupApu */
#include "snes_cycles.h"  /* SNES_MODE_* (idle-loop fast-forward) */
#include "apu.h"
#include "superfx.h"
#include "cx4.h"
#include "sa1.h"
#include "sdd1.h"
#include "debug_server.h"
#include "common_rtl.h"
#include "cosim.h"  /* cosim_insn — instruction-granular lockstep (no-op unless SNES_COSIM) */
#include "common_cpu_infra.h"  /* cpu_take_tailcall_return_context — swallow a stale
                                * tail-armed context on the LLE yield unwind */
#include "timing_horizon.h"     /* snes_refresh_charge_unless_settled */
#include "ppu_dma_trace.h"      /* ppudma_note_interrupt — per-frame tally */
#if defined(_MSC_VER) && !defined(__clang__)
#include <intrin.h>             /* _BitScanForward64 */
#endif

/* Guest-time-anchored APU (Rockman X JP gate #3 / audio pacing): the interp
 * tier advances the SPC per interpreted opcode by guest master cycles, exactly
 * like the faithful reference (cosim/ref_driver.c). Cold-boot handshakes that
 * poll an APU port ($2140 == $AABB) can only complete once the SPC has actually
 * run; the recomp's compiled steady-state paces the SPC on APU-port touches +
 * the wall-clock audio thread, but interpreted boot code hits neither before the
 * poll, so the SPC stayed frozen (co-sim: A outPorts=0000 vs B outPorts=AABB).
 * Scoped to the interp tier — the compiled path never enters here. */
extern Snes *g_snes;
extern uint64_t g_apu_last_sync_master;   /* common_rtl.c — keep synced so a bounce's accurate-mode delta excludes interp opcodes */
extern int g_interp_apu_driving;          /* common_rtl.c — suppresses the per-touch synthetic catch-up while set */
#ifdef SNES_COSIM
extern int cosim_apu_shared_clock(void);  /* common_rtl.c — SNES_COSIM_APU_SHARED touch-only APU pacing */
#endif
void RtlApuLock(void);                    /* real mutex in the windowed runner (audio thread also cycles the SPC); no-op in headless/cosim */
void RtlApuUnlock(void);
static const double kInterpApuPerMaster = (32040.0 * 32.0) / (1364.0 * 262.0 * 60.0);

/* Batched guest-time APU advance. v1 advanced the SPC per interpreted opcode:
 * RtlApuLock + snes_catchupApu once per opcode. In the windowed build that
 * mutex is contended by the audio thread's bulk SPC bursts, and the per-opcode
 * acquire/catchup collapsed interp-heavy frames ~250x (USA rich-cfg LLE live:
 * 0.25 fps vs 63 fps with audio off — the "chug"). Batch instead: accumulate
 * master cycles locally and convert at (a) any APU-port bus access — BEFORE
 * the access, so every port read/write still sees the SPC exactly as current
 * as the per-opcode scheme gave it, (b) every ~4096 master cycles (~190 SPC
 * cycles, well under one output sample quantum), (c) every bridge exit and
 * AOT bounce. Game-thread only (like the interp itself); nesting shares the
 * accumulator safely because flushing early is always correct. */
static uint64_t s_apu_pending_master = 0;
/* Master-cycle threshold below which the pre-AOT-bounce flush is skipped (see
 * the bounce site). 4096 (~1 output sample of SPC time) matches the periodic
 * batch-flush threshold. Env override SNESRECOMP_LLE_APU_FLUSH_THRESH is a
 * diagnostic lever: 0 restores the old flush-EVERY-bounce behavior. Cached
 * once, at file scope so the boundary hook's quiet test can read it (-1 =
 * not read yet). */
static int64_t s_bounce_flush_thresh = -1;
static uint64_t bridge_bounce_flush_thresh(void) {
    if (s_bounce_flush_thresh < 0) {
        const char *e = getenv("SNESRECOMP_LLE_APU_FLUSH_THRESH");
        s_bounce_flush_thresh = (e && e[0]) ? (int64_t)strtoll(e, NULL, 0) : 1024;
        if (s_bounce_flush_thresh < 0) s_bounce_flush_thresh = 0;
    }
    return (uint64_t)s_bounce_flush_thresh;
}
#ifdef SNESRECOMP_INTERP_PROFILE
#include <time.h>
uint64_t apu_prof_calls = 0;
double apu_prof_ms = 0.0;
uint64_t bridgeq_prof_calls = 0;
double bridgeq_prof_ms = 0.0;
#endif
static void bridge_apu_flush(CpuState *cpu) {
    /* SNESRECOMP_INTERP_NOAPU=1: skip the bridge's APU catch-up entirely.
     * Bisection aid for hosts that drive the SPC themselves -- if a run that
     * hangs inside a single interpreted step completes with this set, the APU
     * path is the hang and the two sides are both trying to own the clock. */
    { static int noapu = -1;
      if (noapu < 0) noapu = getenv("SNESRECOMP_INTERP_NOAPU") ? 1 : 0;
      if (noapu) { s_apu_pending_master = 0; return; } }
    if (!s_apu_pending_master) return;
#ifdef SNESRECOMP_INTERP_PROFILE
    { extern uint64_t apu_prof_calls; extern double apu_prof_ms;
      apu_prof_calls++; }
    clock_t _t0 = clock();
#endif
    if (interp_bridge_use_absolute_apu_timeline(
            rtl_apu_frame_timeline_active(),
            g_snes && cart_has_sa1(g_snes->cart),
            rtl_apu_extended_frame_timing() &&
            g_snes && g_snes->apu && g_snes->apu->portTimeValid)) {
        /* Skip snes_catchupApu (legacy relative catch-up) to avoid
         * double-counting with the absolute guest-clock sync below.
         * But we MUST still call rtl_sync_apu_to_cpu_locked() to advance
         * the SPC to the current guest time — otherwise port writes queued
         * by RtlApuWrite are never drained and the SPC never processes them.
         * Star Ocean's name-entry music transfer writes data to $2140-$2143
         * and polls for a response; without this sync the SPC is frozen. */
        RtlApuLock();
        g_apu_last_sync_master = cpu->master_cycles;
        rtl_sync_apu_to_cpu_locked();
        RtlApuUnlock();
        s_apu_pending_master = 0;
        return;
    }
    RtlApuLock();
    g_snes->apuCatchupCycles += (double)s_apu_pending_master * kInterpApuPerMaster;
    g_apu_last_sync_master = cpu->master_cycles;
    snes_catchupApu(g_snes);
    /* After the relative catch-up, resync the SPC to the absolute guest clock.
     * snes_catchupApu advances portClock proportionally to master cycles, but
     * when the bridge runs the CPU faster than real-time (interpreted mode),
     * portClock can overshoot the guest-time target computed by
     * apu_runToGuestCycle.  Calling rtl_sync_apu_to_cpu_locked re-anchors the
     * SPC to the correct absolute position so port writes scheduled by the
     * CPU are visible when the CPU reads them back. */
    rtl_sync_apu_to_cpu_locked();
    RtlApuUnlock();
    s_apu_pending_master = 0;
#ifdef SNESRECOMP_INTERP_PROFILE
    { extern uint64_t apu_prof_calls; extern double apu_prof_ms;
      apu_prof_ms += 1000.0 * ((double)(clock() - _t0)) / CLOCKS_PER_SEC; }
#endif
}
static int bridge_is_apu_port(uint32_t adr) {
    uint16_t a = (uint16_t)(adr & 0xFFFF);
    if (a < 0x2140 || a > 0x217F) return 0;
    uint8_t bank = (uint8_t)((adr >> 16) & 0xFF);
    return bank <= 0x3F || (bank >= 0x80 && bank <= 0xBF);
}

static int bridge_apu_port_diag_enabled(void) {
    static int enabled = -1;
    if (enabled < 0)
        /* SNESRECOMP_APU_PORT_DIAG (any value): log interpreter writes to APU ports $2140-$217F and changes in $2140 reads to stderr. */
        enabled = getenv("SNESRECOMP_APU_PORT_DIAG") != NULL;
    return enabled;
}

/* ── memory bus shim ───────────────────────────────────────────────────────
 * The interpreter's `mem` is the CpuState*; route every access through the
 * same AOT HLE bus the compiled code uses, so the interpreter sees identical
 * WRAM / MMIO / SRAM / ROM. One memory map, zero divergence. */
uint64_t g_interp_bridge_write_epoch;
static uint64_t s_interp_continuous_read_epoch;
/* Like s_interp_continuous_read_epoch, except that a declared poll's reads
 * leave it alone. Only the idle-poll replay keys on it; the
 * quiescent detector keeps the full epoch, so declaring a poll never changes
 * what that detector decides. */
static uint64_t s_interp_idle_live_epoch;
static uint64_t s_interp_dynamic_progress_epoch;
/* Bumped by every read whose value can change while the CPU only reads: MMIO,
 * coprocessor windows, cartridge RAM a coprocessor shares, open bus. A read of
 * WRAM or ROM leaves it alone -- those change only through a CPU write, an
 * interrupt handler, or DMA. The stable-poll detector keys on it. */
static uint64_t s_interp_volatile_read_epoch;
static uint64_t s_interp_bus_master;
static unsigned s_interp_bus_cycles;
static int s_interp_bus_timing_active;
typedef struct BridgeDynamicValue { uint32_t address; uint8_t value, valid; } BridgeDynamicValue;
static BridgeDynamicValue s_bridge_dynamic_values[64];

void interp_bridge_reset_dynamic_cache(void) {
    memset(s_bridge_dynamic_values, 0, sizeof(s_bridge_dynamic_values));
    s_interp_continuous_read_epoch = 0;
    s_interp_idle_live_epoch = 0;
    s_interp_dynamic_progress_epoch = 0;
    s_interp_volatile_read_epoch = 0;
    g_interp_bridge_write_epoch = 0;
}

/* Match Recompiler/snes_cycles.py::region_speed. During an interpreted
 * instruction the callbacks see every real bus transfer (opcode/operand
 * fetches, data, stack and vectors), so charging those addresses directly and
 * the remaining internal cycles at 6 master clocks is both more faithful and
 * less tier-divergent than the old blanket `cpu_cycles * 8` estimate. */
static unsigned bridge_region_speed(uint32_t adr) {
    /* Single C implementation shared with the AOT paced accessors
     * (cpu_state.c cpu_region_speed) so both tiers price transfers
     * identically. */
    return (unsigned)cpu_region_speed(adr);
}

/* Index of the lowest set bit; v must be non-zero. */
static inline unsigned bridge_ctz64(uint64_t v) {
#if defined(_MSC_VER) && !defined(__clang__)
    unsigned long i;
    _BitScanForward64(&i, v);
    return (unsigned)i;
#else
    return (unsigned)__builtin_ctzll(v);
#endif
}

/* The running instruction's cycles in bus order: where each ends (master
 * clocks from the instruction's start), its speed, and whether it is a read
 * (bsnes steps a read in two parts, so the beam is checked 4 clocks before its
 * end as well). Internal cycles are 6-clock non-reads. */
enum { kBridgeCycleMax = 24 };
typedef struct { uint16_t end; uint8_t speed, read; } BridgeCycle;
static BridgeCycle s_cycles[kBridgeCycleMax];
static unsigned s_ncycles;
static uint32_t s_interp_idle_master;
static void bridge_note_cycle(unsigned speed, bool read) {
    if (s_ncycles < kBridgeCycleMax)
        s_cycles[s_ncycles] = (BridgeCycle){
            (uint16_t)(s_interp_bus_master + s_interp_idle_master), (uint8_t)speed, read};
    s_ncycles++;
}

/* Where in the running instruction an I/O access samples or lands: master
 * clocks from the instruction's start to 2 clocks into the access's own bus
 * cycle (MesenCE's sample point), for the low and high byte of the access the
 * interpreter is making. Valid while s_interp_bus_timing_active. */
static uint16_t s_access_adr;
static uint32_t s_access_lead_lo, s_access_lead_hi;
/* Internal cycles of the running instruction so far (6 master clocks each,
 * reported in bus order by interp816), and how many of them preceded the
 * access noted last; whether that access was a claimed word. The access leads
 * above count bus transfers only; the DMA edge below needs the whole time. */
static uint32_t s_access_idle;
static uint32_t s_access_speed_lo, s_access_speed_hi;
/* The interpreter context whose instruction is running (for the next PC). */
static const Interp816 *s_interp_running;
static void bridge_idle(void *mem) {
    (void)mem;
    if (!s_interp_bus_timing_active) return;
    s_interp_idle_master += 6u;
    bridge_note_cycle(6u, false);
}

/* One bus access by the interpreter: its bus cycles' clocks and cycle
 * records, then where it lands (above). Each byte's region speed is looked up
 * once, for both. A word access is two bytes at adrl and adrl + 1
 * (bridge_hw_word). */
static inline void bridge_bus_access(uint32_t adrl, int word, bool read) {
    if (!s_interp_bus_timing_active) { s_access_adr = 0; return; }
    const unsigned sl = bridge_region_speed(adrl);
    const unsigned sh = word ? bridge_region_speed(adrl + 1) : 0;
    s_interp_bus_cycles++;
    s_interp_bus_master += sl;
    bridge_note_cycle(sl, read);
    if (word) {
        s_interp_bus_cycles++;
        s_interp_bus_master += sh;
        bridge_note_cycle(sh, read);
    }
    s_access_adr = (uint16_t)adrl;
    s_access_lead_lo = (uint32_t)(s_interp_bus_master - sl - sh + 2);
    s_access_lead_hi = s_access_lead_lo + sl;
    s_access_idle = s_interp_idle_master;
    s_access_speed_lo = sl;
    s_access_speed_hi = sh;
}
/* An instruction byte for timing only: ROM or WRAM, read without a bus
 * access. False elsewhere (I/O, cartridge RAM), where the bytes are not
 * needed to be known exactly. */
static bool bridge_code_byte(uint32_t adr, uint8_t *out) {
    const uint8_t bank = (uint8_t)(adr >> 16);
    const uint16_t a = (uint16_t)adr;
    if (!g_snes) return false;
    if (!g_snes->ram && (bank == 0x7e || bank == 0x7f || a < 0x2000)) return false;
    if (bank == 0x7e || bank == 0x7f) { *out = g_snes->ram[((uint32_t)(bank & 1) << 16) | a]; return true; }
    if ((bank < 0x40 || (bank >= 0x80 && bank < 0xc0)) && a < 0x2000) { *out = g_snes->ram[a]; return true; }
    const uint8_t *rom = g_snes->cart ? cart_getRomPtr(g_snes->cart, bank, a) : NULL;
    if (!rom) return false;
    *out = *rom;
    return true;
}
/* The 65816's one-byte instructions: their second cycle is internal (the
 * implied operations, pushes, pulls and returns); every other instruction's
 * is the fetch of its first operand byte. */
static bool bridge_one_byte_opcode(uint8_t op) {
    const uint8_t lo = op & 0x0f;
    return lo == 0x08 || lo == 0x0a || lo == 0x0b || op == 0x40 || op == 0x60;
}
/* The speed of the second cycle of the instruction at `pc`. */
static unsigned bridge_second_cycle_speed(uint32_t pc) {
    uint8_t op;
    const bool one_byte = bridge_code_byte(pc, &op) && bridge_one_byte_opcode(op);
    return one_byte ? 6u : bridge_region_speed((pc & 0xff0000u) | (uint16_t)(pc + 1u));
}
/* g_snes_dma_edge_hook: where the $420B write the running instruction makes
 * falls in its bus cycles, and the two cycles after it. A store's write is its
 * last cycle, except the low byte of a word store, whose high byte follows;
 * then comes the next instruction: its opcode fetch, and its operand fetch or,
 * for a one-byte instruction, an internal cycle (6 clocks). */
static bool bridge_dma_edge(uint16_t adr, SnesDmaEdge *edge) {
    if (!s_interp_bus_timing_active || !s_access_adr || !s_interp_running) return false;
    uint32_t after[3];
    unsigned n = 0;
    if (adr == s_access_adr) {
        edge->write_end = s_access_lead_lo - 2u + s_access_speed_lo + s_access_idle;
        if (s_access_speed_hi) after[n++] = s_access_speed_hi;
    } else if (s_access_speed_hi && adr == (uint16_t)(s_access_adr + 1)) {
        edge->write_end = s_access_lead_hi - 2u + s_access_speed_hi + s_access_idle;
    } else {
        return false;
    }
    const uint32_t pc = ((uint32_t)s_interp_running->k << 16) | s_interp_running->pc;
    after[n++] = bridge_region_speed(pc);
    if (n < 2) after[n++] = bridge_second_cycle_speed(pc);
    edge->next = after[0];
    edge->preempted = after[1];
    return true;
}

/* The instruction that ran last, for the beam walk that follows it: its start
 * clock, its cycles and the next PC. Valid from its end until the next
 * instruction starts, and only when every cycle was reported in order. */
static struct {
    bool valid;
    uint64_t start;
    uint32_t next_pc;
    unsigned n;
    BridgeCycle cycles[kBridgeCycleMax];
} s_last_insn;

/* The clock of a step boundary `offset` clocks into the instruction that
 * started at `i0`, after the refresh stall a check there starts (once). */
static uint64_t bridge_step_clock(uint64_t i0, uint32_t offset, uint64_t refresh, uint64_t *shift) {
    uint64_t at = i0 + offset + *shift;
    if (!*shift && refresh <= at) { *shift = 40u; at += 40u; }
    return at;
}

/* g_snes_hdma_edge_hook: a line's HDMA request at `trigger` inside the
 * instruction that just ran. bsnes checks the request after each step: a
 * write's or internal cycle's end, and 4 clocks before and at a read's end; a
 * DRAM refresh point reached at such a check stalls 40 clocks first. The
 * request is seen by the next bus cycle, which runs whole; the HDMA takes the
 * bus at its end, before the cycle after it (either may be the next
 * instruction's opcode fetch or its second cycle). */
static bool bridge_hdma_edge(uint64_t trigger, uint64_t *start, uint32_t *preempted) {
    if (!s_last_insn.valid || !g_snes || trigger <= s_last_insn.start) return false;
    const uint64_t i0 = s_last_insn.start;
    const uint64_t refresh = snes_refresh_at_beam() ? snes_next_refresh(g_snes, i0 - 1u) : UINT64_MAX;
    uint64_t shift = 0;
    const unsigned n = s_last_insn.n;
    unsigned seen = n;  /* the cycle whose check sees the request */
    for (unsigned j = 0; j < n && seen == n; j++) {
        const BridgeCycle *c = &s_last_insn.cycles[j];
        if (c->read && c->speed > 4u && bridge_step_clock(i0, c->end - 4u, refresh, &shift) >= trigger) seen = j;
        else if (bridge_step_clock(i0, c->end, refresh, &shift) >= trigger) seen = j;
    }
    if (seen == n) return false;  /* after this instruction: not ours to place */
    /* The cycles after the one that saw it: the rest of this instruction, then
     * the next instruction's opcode fetch and second cycle. */
    const uint32_t pc = s_last_insn.next_pc;
    const unsigned next_fetch = bridge_region_speed(pc);
    uint64_t end = i0 + s_last_insn.cycles[n - 1].end + shift;
    if (seen + 1u < n) end = bridge_step_clock(i0, s_last_insn.cycles[seen + 1u].end, refresh, &shift);
    else { const uint64_t e = end + next_fetch; end = !shift && refresh <= e ? e + 40u : e; }
    *start = end;
    *preempted = seen + 2u < n ? s_last_insn.cycles[seen + 2u].speed
               : seen + 2u == n ? next_fetch : bridge_second_cycle_speed(pc);
    return true;
}
uint32_t interp_bridge_access_lead(uint16_t adr, uint32_t fallback) {
    if (!s_interp_bus_timing_active || !s_access_adr) return fallback;
    if (adr == s_access_adr) return s_access_lead_lo;
    if (adr == (uint16_t)(s_access_adr + 1)) return s_access_lead_hi;
    return fallback;
}

/* interp_bridge_set_idle_poll: the opcodes declared as a pure interrupt
 * wait's poll, and whether the one executing now is one of them. Host
 * configuration, not guest state: it lasts until cleared and is not saved. */
enum { kInterpIdlePollSlots = 8 };
static uint32_t s_idle_poll_pcs[kInterpIdlePollSlots];
static int s_idle_poll_count;
static int s_idle_poll_now;

/* Execution accounting (see InterpExecutionShare). Cycles charged to
 * g_cpu.cycles without running an opcode: replayed idle polls and the
 * hand-synthesized wait loop below. They are neither interpreted nor compiled. */
static uint64_t s_scpu_replayed_cycles;
static uint64_t s_native_resumes;
/* Host work counters are not guest clock positions and never rewind. */
static uint64_t s_scpu_physical_cycles, s_scpu_cycle_origin;
static uint64_t s_scpu_clock_rebases, s_scpu_untracked_rebases;
void InterpExecutionObserveCpu(void) {
    extern CpuState g_cpu;
    const uint64_t now = g_cpu.cycles;
    if (now >= s_scpu_cycle_origin)
        s_scpu_physical_cycles += now - s_scpu_cycle_origin;
    else
        s_scpu_untracked_rebases++;
    s_scpu_cycle_origin = now;
}
void InterpExecutionRebaseCpu(void) {
    extern CpuState g_cpu;
    s_scpu_cycle_origin = g_cpu.cycles;
    s_scpu_clock_rebases++;
}

#define BRIDGE_CHARGE_REPLAYED(cpu_, n_) do { \
        (cpu_)->cycles += (n_); s_scpu_replayed_cycles += (n_); } while (0)

bool interp_bridge_set_idle_poll(uint32_t pc24) {
    const uint32_t key = pc24 & 0x7FFFFFu;
    for (int i = 0; i < s_idle_poll_count; i++)
        if (s_idle_poll_pcs[i] == key) return true;
    if (s_idle_poll_count >= kInterpIdlePollSlots) return false;
    s_idle_poll_pcs[s_idle_poll_count++] = key;
    return true;
}

void interp_bridge_clear_idle_polls(void) {
    s_idle_poll_count = 0;
    s_idle_poll_now = 0;
}

static int bridge_is_idle_poll(uint32_t pc24) {
    const uint32_t key = pc24 & 0x7FFFFFu;
    for (int i = 0; i < s_idle_poll_count; i++)
        if (s_idle_poll_pcs[i] == key) return 1;
    return 0;
}

/* Can a stable cycle of `period` steps be replayed to the master deadline
 * without skipping an event the interpreted run would meet? Under a deadline
 * the bridge samples one kind of event between instructions: an IRQ. The
 * replay syncs the beam only at APU flushes and at the end, so no IRQ may be
 * able to fire: either I is set (stable across the cycle), or no H/V timer
 * is armed. Coprocessors that run their own programs and assert IRQ are not
 * replayed at all, and neither is a frame whose HDMA writes the WRAM data
 * port: that is the one device that can change the polled byte without the
 * CPU, and interpreted, the poll would see it. */
static int bridge_idle_replay_allowed(const Interp816 *in, long period) {
    if (period <= 0 || period > 32 || !g_snes)
        return 0;
    if (!in->i && (g_snes->hIrqEnabled || g_snes->vIrqEnabled)) return 0;
    if (g_snes->cart && (g_snes->cart->superfx || g_snes->cart->cx4 ||
                         g_snes->cart->sa1))
        return 0;
    if (g_snes->dma) {
        for (int c = 0; c < 8; c++) {
            const DmaChannel *ch = &g_snes->dma->channel[c];
            if (ch->hdmaActive && !ch->terminated &&
                ch->bAdr >= 0x7D && ch->bAdr <= 0x83)
                return 0;
        }
    }
    return 1;
}

static int bridge_continuous_read(uint32_t adr) {
    uint8_t bank=(uint8_t)(adr>>16); uint16_t a=(uint16_t)adr;
    if (!(bank<=0x3f || (bank>=0x80 && bank<=0xbf))) {
        /* Banks $C0-$FF in S-DD1 carts: the MMC window returns data that
         * changes as the decompression engine advances its source pointer.
         * Marking these as dynamic prevents the quiescent detector from
         * mistaking the S-DD1 decompression inner loop for a stable spin. */
        if (g_snes && g_snes->cart && g_snes->cart->type == CART_SDD1)
            return 1;
        return 0;
    }
    /* Devices in these windows advance from CPU/master time or from the read
     * protocol itself. Repeating CPU registers around such a read is not a
     * quiescent interrupt wait: keep executing so the device can answer. */
    /* Zero-page and direct-page reads are used by S-DD1 decompression
     * loops and other game logic that must not be mistaken for quiescent
     * polling.  Mark them dynamic so the epoch advances. */
    if (a < 0x2000) return 1;
    if (a>=0x2134 && a<0x2180) return 1;       /* PPU counters + APU ports */
    if (a>=0x3000 && a<0x3300) return 1;       /* GSU registers/cache */
    if (a==0x4016 || a==0x4017 || a==0x4212) return 1;
    return 0;
}

/* Can the byte at `adr` change while the CPU does nothing but read? WRAM
 * (banks $7E/$7F and the low-8K mirror) and ROM cannot: only a CPU write, an
 * interrupt handler or DMA moves them. Everything else -- MMIO, expansion,
 * cartridge RAM (which SA-1 / Super FX share), coprocessor windows, the S-DD1
 * decompression window -- is volatile. */
static int bridge_read_is_stable(uint32_t adr) {
    const uint8_t bank = (uint8_t)(adr >> 16);
    const uint16_t a = (uint16_t)adr;
    if (bank == 0x7E || bank == 0x7F) return 1;
    const int system = bank < 0x40 || (bank >= 0x80 && bank < 0xC0);
    if (system && a < 0x2000) return 1;
    if (system && a < 0x8000) return 0;
    if (!g_snes || !g_snes->cart) return 0;
    if (g_snes->cart->type == CART_SDD1 && bank >= 0xC0) return 0;
    return cart_getRomPtr(g_snes->cart, bank, a) != NULL;
}

#ifndef SNESRECOMP_INTERP_FUSED_ROM_READ
#define SNESRECOMP_INTERP_FUSED_ROM_READ 0
#endif

static uint8_t bridge_bus_read(void *mem, uint32_t adr) {
    CpuState *cpu = (CpuState *)mem;
    bridge_bus_access(adr, 0, true);
    uint8_t value;
    int stable_rom = 0;
#if SNESRECOMP_INTERP_FUSED_ROM_READ
    /* A ROM fetch used to decode the same mapping twice: once to establish
     * stable-poll eligibility, then again inside cpu_read8 -> RomPtr. Claim
     * the immutable plain-cart case once. Device and invalid reads retain the
     * reference classifier/bus, including synchronization and diagnostics.
     * Below $8000 only the non-system banks can hold ROM (HiROM full banks,
     * LoROM mirrors); the claim itself rejects WRAM and SRAM there. */
    if ((uint16_t)adr >= 0x8000 || (adr & 0x400000))
        stable_rom = cpu_read8_plain_rom(cpu, (uint8_t)(adr >> 16),
                                         (uint16_t)adr, &value);
#endif
    if (!stable_rom && !bridge_read_is_stable(adr)) s_interp_volatile_read_epoch++;
    int continuous=bridge_continuous_read(adr);
    if (continuous) {
        s_interp_continuous_read_epoch++;
        /* A declared idle poll's read changes only when an interrupt handler
         * runs: not live for the replay. A declared PC that reads a device
         * instead (MMIO, an APU port) still bumps the volatile epoch, and the
         * replay requires that one unchanged too. */
        if (!s_idle_poll_now) s_interp_idle_live_epoch++;
    }
    if (bridge_is_apu_port(adr)) bridge_apu_flush(cpu);
    if (!stable_rom)
        value=cpu_read8(cpu,(uint8)((adr>>16)&0xff),(uint16)adr);
    if (continuous) {
        BridgeDynamicValue *d=&s_bridge_dynamic_values[(adr^(adr>>8)^(adr>>16))&63];
        if (!d->valid || d->address!=adr || d->value!=value) {
            d->valid=1; d->address=adr; d->value=value;
            s_interp_dynamic_progress_epoch++;
        }
    }
    return value;
}
/* The bridge's own look at instruction bytes (poll-shape recognition), not a
 * guest access: it must not count as a volatile read, or a shape check that
 * peeks below a bank's ROM window would disqualify the loop it is looking at. */
static uint8_t bridge_peek8(CpuState *cpu, uint32_t adr) {
    const uint64_t volatile_epoch = s_interp_volatile_read_epoch;
    const uint8_t v = bridge_bus_read(cpu, adr);
    s_interp_volatile_read_epoch = volatile_epoch;
    return v;
}
/* Diagnostic env gates, read once.
 *
 * These four sites sit on the interpreter's memory bus and in its step loop,
 * so an uncached getenv is a linear scan of the whole environment per guest
 * memory access. That is invisible in a mostly-AOT port and expensive in one
 * that runs mostly interpreted: profiling Endless Duel (whose compiled tier is
 * 31 bank-$00 entries, so effectively all execution is LLE) put getenv at 2.1%
 * of frame time, ahead of the SPC and the DSP. Every other env read in this
 * file already caches in a static; these did not.
 *
 * Kept as the FIRST operand of each guard so the almost-always-false load
 * short-circuits the port comparison behind it. */
static int bridge_yield_diag(void) {
    static int v = -1;
    /* SNESRECOMP_YIELD_DIAG (set): log the interpreter spinning in a yield-flag wait loop without the wanted flag ([yield_diag] pc, flag, regs), up to 64 lines. */
    if (v < 0) v = getenv("SNESRECOMP_YIELD_DIAG") ? 1 : 0;
    return v;
}
static void bridge_bus_write(void *mem, uint32_t adr, uint8_t val) {
    /* SNESRECOMP_REGWRITE_DIAG=1: announce every hardware-register write
     * BEFORE it is issued. For a bus access that does not return, the last
     * line printed names the register that blocked. */
    { static int rwd = -1;
      if (rwd < 0) rwd = getenv("SNESRECOMP_REGWRITE_DIAG") ? 1 : 0;
      if (rwd) { uint16_t a16 = (uint16_t)(adr & 0xFFFF);
        if (a16 >= 0x2100 && a16 <= 0x43FF)
          fprintf(stderr, "[regwrite] -> $%04X = %02X\n", (unsigned)a16,
                  (unsigned)val); } }
    bridge_bus_access(adr, 0, false);
    g_interp_bridge_write_epoch++;
    CpuState *cpu = (CpuState *)mem;
    const int is_apu_port = bridge_is_apu_port(adr);
    if (is_apu_port && bridge_apu_port_diag_enabled()) {
        static unsigned reports;
        if(reports++<131072) fprintf(stderr,"[apu_port] write $%04X=%02X master=%llu\n",
          (unsigned)(uint16_t)adr,val,(unsigned long long)cpu->master_cycles);
    }
    if (is_apu_port) bridge_apu_flush(cpu);
    cpu_write8(cpu, (uint8)((adr >> 16) & 0xFF), (uint16)(adr & 0xFFFF), val);
    /* Re-sync the SPC after the port write so it can see the new data.
     * bridge_apu_flush above consumed s_apu_pending_master, so calling it
     * again would be a no-op.  Instead advance the SPC directly so the
     * IPL loop can read the just-written port value (Star Ocean SPC700
     * upload handshake: writes to $2140-$2143, polls $2140 for $6B). */
    if (is_apu_port && g_snes && g_snes->apu) {
        RtlApuLock();
        rtl_sync_apu_to_cpu_locked();
        RtlApuUnlock();
    }
    { static int rwd2 = -1;
      if (rwd2 < 0) rwd2 = getenv("SNESRECOMP_REGWRITE_DIAG") ? 1 : 0;
      if (rwd2) { uint16_t a16 = (uint16_t)(adr & 0xFFFF);
        if (a16 >= 0x2100 && a16 <= 0x43FF)
          fprintf(stderr, "[regwrite]    $%04X done\n", (unsigned)a16); } }
}

/* Word bus (interp816 read_word/write_word): claim a CONTIGUOUS pair that
 * lands in the HW-register window and perform it through the same
 * width-preserving AOT bus the compiled code uses (cpu_read16/cpu_write16 →
 * ReadRegWord/WriteRegWord). Root cause this closes: a guest 16-bit store to
 * $2140 (kick lo, data hi) executed as two byte writes releases the APU lock
 * between the bytes, so the audio thread can run the SPC hundreds of samples
 * with the kick applied but the data stale — the driver latches garbage and
 * the upload/command handshake wedges (nondeterministic because it races the
 * callback). On silicon the two bus cycles sit within about one SPC cycle.
 * WriteRegWord issues both bytes under one claim, in hardware order on the
 * master-clock timeline (each at its own clock); ReadRegWord's snapshot
 * likewise fixes torn 16-bit $2140 polls. Non-HW / wrapping / RMW-reversed
 * pairs fall back to the exact byte-pair behavior. */
static int bridge_hw_word(uint32_t adrl, uint32_t adrh) {
    if (adrh != adrl + 1) return 0;               /* contiguous, no wrap */
    uint16_t a = (uint16_t)(adrl & 0xFFFF);
    if (a < 0x2000 || a + 1 >= 0x6000) return 0;  /* both bytes in HW window */
    uint8_t bank = (uint8_t)((adrl >> 16) & 0xFF);
    return bank <= 0x3F || (bank >= 0x80 && bank <= 0xBF);
}
static bool bridge_bus_read_word(void *mem, uint32_t adrl, uint32_t adrh,
                                 uint16_t *out) {
    if (!bridge_hw_word(adrl, adrh)) return false;
    bridge_bus_access(adrl, 1, true);    /* adrh == adrl + 1 */
    s_interp_volatile_read_epoch++;  /* a claimed word is always MMIO */
    if (bridge_continuous_read(adrl) || bridge_continuous_read(adrh))
        s_interp_continuous_read_epoch++;
    CpuState *cpu = (CpuState *)mem;
    const int is_apu_port = bridge_is_apu_port(adrl);
    if (is_apu_port) bridge_apu_flush(cpu);
    *out = cpu_read16(cpu, (uint8)((adrl >> 16) & 0xFF), (uint16)(adrl & 0xFFFF));
    if ((uint16_t)adrl == 0x2140 && bridge_apu_port_diag_enabled()) {
        static uint16_t last=0xffff; static unsigned reports;
        if (*out!=last && reports++<256) {
            fprintf(stderr,"[apu_port] read $2140=%04X pc-master=%llu pending=%llu\n",
                    *out,(unsigned long long)cpu->master_cycles,
                    (unsigned long long)s_apu_pending_master);
            last=*out;
        }
    }
    /* Byte callbacks are bypassed for a claimed word. Treat any changed byte
     * as device progress so long productive transfers do not hit the wedge cap. */
    if (bridge_continuous_read(adrl) || bridge_continuous_read(adrh)) {
        uint8_t lo=(uint8_t)*out, hi=(uint8_t)(*out>>8);
        BridgeDynamicValue *dl=&s_bridge_dynamic_values[(adrl^(adrl>>8)^(adrl>>16))&63];
        BridgeDynamicValue *dh=&s_bridge_dynamic_values[(adrh^(adrh>>8)^(adrh>>16))&63];
        if(!dl->valid||dl->address!=adrl||dl->value!=lo){dl->valid=1;dl->address=adrl;dl->value=lo;s_interp_dynamic_progress_epoch++;}
        if(!dh->valid||dh->address!=adrh||dh->value!=hi){dh->valid=1;dh->address=adrh;dh->value=hi;s_interp_dynamic_progress_epoch++;}
    }
    return true;
}
static bool bridge_bus_write_word(void *mem, uint32_t adrl, uint32_t adrh,
                                  uint16_t val, bool reversed) {
    /* reversed = RMW write-back (high byte first on hardware); keep those on
     * the faithful byte path — WriteRegWord would flip non-APU order. */
    if (reversed || !bridge_hw_word(adrl, adrh)) return false;
    bridge_bus_access(adrl, 1, false);   /* adrh == adrl + 1 */
    g_interp_bridge_write_epoch++;
    CpuState *cpu = (CpuState *)mem;
    const int is_apu_port = bridge_is_apu_port(adrl);
    if (is_apu_port && bridge_apu_port_diag_enabled()) {
        static unsigned reports;
        if(reports++<131072) fprintf(stderr,"[apu_port] writew $%04X=%04X master=%llu\n",
          (unsigned)(uint16_t)adrl,val,(unsigned long long)cpu->master_cycles);
    }
    if (is_apu_port) bridge_apu_flush(cpu);
    cpu_write16(cpu, (uint8)((adrl >> 16) & 0xFF), (uint16)(adrl & 0xFFFF), val);
    /* Re-sync SPC after port write so it can see the new data (same as
     * bridge_bus_write byte path). */
    if (is_apu_port && g_snes && g_snes->apu) {
        RtlApuLock();
        rtl_sync_apu_to_cpu_locked();
        RtlApuUnlock();
    }
    return true;
}

#ifdef SNESRECOMP_APU_PORT_DIAG_TEST
void interp_bridge_test_apu_port_diag_probe(CpuState *cpu, int apu_port) {
    uint16_t value;
    const uint32_t lo = apu_port ? 0x002140u : 0x002100u;
    s_apu_pending_master = 1364;
    bridge_bus_write(cpu, lo, 0x12);
    (void)bridge_bus_read_word(cpu, lo, lo + 1, &value);
    (void)bridge_bus_write_word(cpu, lo, lo + 1, 0x3456, false);
}
#endif

/* ── register/flag sync ────────────────────────────────────────────────────
 * interp816 carries flags as discrete bools + an `e` (emulation) bit; CpuState
 * carries packed P + per-bit mirrors + m/x/emulation. Map both directions.
 * PC has no CpuState home (control flow is host-C calls) — it is interp-only
 * and set explicitly by the run loop, never synced. */
static void sync_cpu_to_interp(const CpuState *c, Interp816 *in) {
    in->a  = c->A;  in->x = c->X;  in->y = c->Y;
    in->sp = c->S;  in->dp = c->D; in->db = c->DB; in->k = c->PB;
    in->c  = c->_flag_C; in->z = c->_flag_Z; in->v = c->_flag_V;
    in->n  = c->_flag_N; in->i = c->_flag_I; in->d = c->_flag_D;
    in->mf = c->m_flag;  in->xf = c->x_flag; in->e = c->emulation;
}
static void sync_interp_to_cpu(const Interp816 *in, CpuState *c) {
    c->A = in->a;  c->X = in->x;  c->Y = in->y;
    c->S = in->sp; c->D = in->dp; c->DB = in->db; c->PB = in->k;
    c->_flag_C = in->c; c->_flag_Z = in->z; c->_flag_V = in->v;
    c->_flag_N = in->n; c->_flag_I = in->i; c->_flag_D = in->d;
    c->m_flag  = in->mf; c->x_flag = in->xf; c->emulation = in->e;
    cpu_mirrors_to_p(c);   /* keep packed P consistent for PHP/PLP/stack ops */
}

/* Multi-PC pre-opcode hooks (Metal Warriors DMA widen + sprite draw-window
 * sites use 16). Callbacks may mutate CpuState and live DMA/PPU MMIO mirrors;
 * changes to CpuState are copied back into the interpreter before the opcode
 * runs. */
/* MW widescreen + H2H vert-widen registers ~125 unique PCs. MMX co-op,
 * weapon hooks and Boss Rush together need more than the former 192 slots. */
enum { kInterpPreOpcodeHookSlots = 1024 };
static struct {
    uint32_t pc24;
    InterpPreOpcodeHook hook;
} s_pre_opcode_hooks[kInterpPreOpcodeHookSlots];
static int s_pre_opcode_hook_count;
/* A cheap PC16 filter for native instruction boundaries. Bank collisions only
 * cause a full-key scan; callbacks still require the exact normalized key. */
static uint8_t s_pre_opcode_hook_bits[0x2000];
const uint8_t *const g_interp_bridge_pre_opcode_filter = s_pre_opcode_hook_bits;
static int s_pre_opcode_redirect_valid;
static uint32_t s_pre_opcode_redirect_pc24;
static int s_pre_opcode_redirect_is_return;

static int snapshot_pre_opcode_hooks(uint32_t key, InterpPreOpcodeHook *matched,
                                     InterpPreOpcodeHook skip) {
    int count = 0;
    for (int i = 0; i < s_pre_opcode_hook_count; ++i)
        if (s_pre_opcode_hooks[i].pc24 == key && s_pre_opcode_hooks[i].hook != skip)
            matched[count++] = s_pre_opcode_hooks[i].hook;
    return count;
}

bool interp_bridge_add_pre_opcode_hook(uint32_t pc24, InterpPreOpcodeHook hook) {
    if (!hook) return false;
    const uint32_t key=pc24 & 0x7FFFFFu;
    for (int i=0;i<s_pre_opcode_hook_count;++i)
        if (s_pre_opcode_hooks[i].pc24==key && s_pre_opcode_hooks[i].hook==hook)
            return true;
    if (s_pre_opcode_hook_count>=kInterpPreOpcodeHookSlots) return false;
    s_pre_opcode_hooks[s_pre_opcode_hook_count].pc24=key;
    s_pre_opcode_hooks[s_pre_opcode_hook_count].hook=hook;
    ++s_pre_opcode_hook_count;
    s_pre_opcode_hook_bits[(key & 0xFFFFu) >> 3] |= (uint8_t)(1u << (key & 7));
    return true;
}

bool interp_bridge_remove_pre_opcode_hook(uint32_t pc24, InterpPreOpcodeHook hook) {
    const uint32_t key = pc24 & 0x7FFFFFu;
    for (int i = 0; i < s_pre_opcode_hook_count; ++i) {
        if (s_pre_opcode_hooks[i].pc24 == key && s_pre_opcode_hooks[i].hook == hook) {
            for (int j = i + 1; j < s_pre_opcode_hook_count; ++j)
                s_pre_opcode_hooks[j - 1] = s_pre_opcode_hooks[j];
            --s_pre_opcode_hook_count;
            const uint32_t pc16 = key & 0xFFFFu;
            bool still_armed = false;
            for (int j = 0; j < s_pre_opcode_hook_count; ++j)
                if ((s_pre_opcode_hooks[j].pc24 & 0xFFFFu) == pc16) {
                    still_armed = true;
                    break;
                }
            if (!still_armed)
                s_pre_opcode_hook_bits[pc16 >> 3] &= (uint8_t)~(1u << (pc16 & 7));
            return true;
        }
    }
    return false;
}

void interp_bridge_set_pre_opcode_hook(uint32_t pc24,
                                       InterpPreOpcodeHook hook) {
    if (!hook) {
        s_pre_opcode_hook_count = 0;
        memset(s_pre_opcode_hook_bits, 0, sizeof(s_pre_opcode_hook_bits));
        return;
    }
    const uint32_t key = pc24 & 0x7FFFFFu;
    for (int i = 0; i < s_pre_opcode_hook_count; i++) {
        if (s_pre_opcode_hooks[i].pc24 == key) {
            s_pre_opcode_hooks[i].hook = hook;
            return;
        }
    }
    if (s_pre_opcode_hook_count < kInterpPreOpcodeHookSlots) {
        s_pre_opcode_hooks[s_pre_opcode_hook_count].pc24 = key;
        s_pre_opcode_hooks[s_pre_opcode_hook_count].hook = hook;
        s_pre_opcode_hook_count++;
        s_pre_opcode_hook_bits[(key & 0xFFFFu) >> 3] |= (uint8_t)(1u << (key & 7));
    } else {
        static int warned;
        if (!warned) {
            warned = 1;
            fprintf(stderr,
                    "[interp_bridge] pre-opcode hook table full (%d); "
                    "pc=$%06X ignored\n",
                    kInterpPreOpcodeHookSlots, (unsigned)pc24);
        }
    }
}

void interp_bridge_pre_opcode_redirect(uint32_t pc24) {
    s_pre_opcode_redirect_pc24 = pc24 & 0xFFFFFFu;
    s_pre_opcode_redirect_valid = 1;
    s_pre_opcode_redirect_is_return = 0;
}

void interp_bridge_pre_opcode_return(uint32_t pc24) {
    interp_bridge_pre_opcode_redirect(pc24);
    s_pre_opcode_redirect_is_return = 1;
}

bool interp_bridge_run_native_pre_opcode_hooks(CpuState *cpu, uint32_t pc24,
                                               uint32_t *redirect_pc24,
                                               bool *invoked,
                                               InterpPreOpcodeHook native_owned) {
    const uint32_t key = pc24 & 0x7FFFFFu;
    if (invoked) *invoked = false;
    if (!(s_pre_opcode_hook_bits[(key & 0xFFFFu) >> 3] & (1u << (key & 7))))
        return false;
    /* A hook can make a nested native guest call. Do not consume its caller's
     * pending redirect, and do not leak this invocation's redirect outward. */
    const int saved_valid = s_pre_opcode_redirect_valid;
    const uint32_t saved_pc = s_pre_opcode_redirect_pc24;
    const int saved_is_return = s_pre_opcode_redirect_is_return;
    bool redirected = false;
    InterpPreOpcodeHook matched[kInterpPreOpcodeHookSlots];
    const int matched_count = snapshot_pre_opcode_hooks(key, matched, native_owned);
    for (int i = 0; i < matched_count; ++i) {
        if (invoked) *invoked = true;
        cpu_mirrors_to_p(cpu);
        s_pre_opcode_redirect_valid = 0;
        s_pre_opcode_redirect_is_return = 0;
        matched[i](cpu, pc24);
        if (s_pre_opcode_redirect_valid) {
            *redirect_pc24 = s_pre_opcode_redirect_pc24;
            redirected = true;
            break;
        }
    }
    s_pre_opcode_redirect_valid = saved_valid;
    s_pre_opcode_redirect_pc24 = saved_pc;
    s_pre_opcode_redirect_is_return = saved_is_return;
    return redirected;
}

/* BRK bridge seam. The bounce is via explicit JSR/JSL interception below, not
 * via planted BRKs, so an interpreted BRK is treated as a no-op continue.
 * (Production hardening may route an unexpected BRK to a contained stop.) */
int interp816_opcode_hook(uint32_t addr) { (void)addr; return 0; }

/* ── Fiber-free LLE yield unwind (docs/LLE_SCHEDULER.md) ───────────────────
 * The guest yield primitives of a cooperative scheduler are coroutine
 * switches: they consume the caller's return frame and BRA back into the
 * scheduler loop without ever returning. A compiled task body bounced from
 * the scheduler frame that reaches one cannot host-return through the
 * paired-call chain. The game's LLE-aware yield stub arms this pending
 * unwind instead and returns the LLE sentinel; every emitted callsite
 * propagates it (`return _r - 1`) until the scheduler frame's bounce site
 * consumes it and resumes INTERPRETING at the primitive's real ROM entry —
 * the interpreter then executes the actual coroutine switch byte-exact.
 * Nested non-scheduler bridge frames (tier-2 gap runs) end on the unwind and
 * their tier helpers re-emit the sentinel, so the unwind crosses interleaved
 * compiled/interpreted frames of any depth.
 *
 * s_lle_sched_depth counts scheduler-mode (yield_pc != 0) frames on the host
 * stack; >0 is the "LLE context" the stubs test to pick unwind over fibers. */
static int      s_lle_sched_depth   = 0;
/* Bridge depth of a host-invoked interrupt handler run (stop_on_rti) that is
 * the outermost bridge frame and has a master deadline, or 0. The interpreter
 * already leaves such a run at its deadline or a pending IRQ and the host
 * resumes the handler from the published PC (the beam frame driver's
 * update_resume_pc), so compiled code the handler calls may yield there too:
 * a handler that never returns (CLI, frame waits, then into the main loop)
 * otherwise spins in a compiled wait no interrupt can reach. */
static int      s_lle_irq_owner_depth = 0;
/* The yield contract (PC + handshake flag) of the innermost SCHEDULER frame on
 * the host stack. A NESTED gap frame runs with yield_pc == 0 and so has no
 * contract of its own, but it can still walk into the program's cooperative
 * block point -- and there it must hand the block outward rather than spin on
 * a flag only the scheduler frame can clear. Saved/restored per scheduler
 * frame in interp_bridge_run_ex2. */
static uint32_t s_sched_yield_pc         = 0;
static uint16_t s_sched_yield_flag_addr  = 0;
static uint8_t  s_sched_yield_flag_value = 0;
static int      s_lle_unwind_active = 0;
static uint32_t s_lle_unwind_pc24   = 0;
static int      s_lle_unwind_owner_depth = 0;
/* Why a pending unwind was raised. A yield primitive (vblank wait, task
 * switch) wants the interpreter to resume at the primitive's ROM entry and
 * carry on. A master-deadline expiry wants the opposite: the host asked for
 * a time bound, so control has to leave the bridge entirely, or the host can
 * never re-arm and the bound fires forever on every subsequent bounce. Both
 * arrive through the same interp_bridge_lle_yield_unwind() sentinel, so the
 * cause has to be recorded where it is known. */
static int      s_lle_unwind_is_deadline = 0;
static int      s_lle_next_unwind_is_deadline = 0;
static uint32_t s_lle_resume_pc24   = 0;
static int      s_interp_pctrace    = 0;
static int      s_lle_wai_yield     = 0;
static int      s_lle_quiescent_yield = 0;
static uint64_t s_lle_master_deadline = 0;
/* The first master-deadline stop that is an event (interp_bridge.h); 0 =
 * the master deadline is one. Read only by hle_func max_master. */
static uint64_t s_lle_event_deadline = 0;
/* H/V IRQ deadline source armed by the host (NULL = off), and the master
 * clock of the last instruction boundary region-paced code reported. */
static uint64_t (*s_irq_next_latch)(void) = 0;
static uint64_t s_aot_boundary_master = 0;
static int      s_aot_boundary_marked = 0;
/* A run's first instruction executes before any IRQ is taken (the interpreter
 * polls from its second step on). When compiled code resumes at that
 * instruction, its boundary polls at this clock are before it: they leave the
 * IRQ alone. */
static uint64_t s_irq_hold_master = 0;
static int      s_irq_hold = 0;
/* Depth of nested interpreter runs and the run that owns the current paired
 * AOT bounce. A rewritten/non-local return from that AOT root must resume the
 * owning interpreter's guest call chain. */
static int      s_interp_bridge_depth = 0;
static int      s_interp_bounce_owner_depth = 0;
/* Region-paced AOT reports each actual instruction-clock increment once.
 * Queue it beside interpreted instruction credit; elapsed bounce spans also
 * contain nested interpretation/refresh/DMA and cannot safely be re-credited.
 * The existing bridge rollback state already owns this pending accumulator. */
#if SNESRECOMP_TIMING_HORIZON
/* Out of line so the per-access credit hook saves no registers for it. */
SNESRECOMP_COLD static void bridge_apu_rule_mismatch(bool accum) {
    fprintf(stderr, "[timing_horizon] VERIFY MISMATCH APU batch rule at frame %d: "
            "cached %d, fresh %d\n", snes_frame_counter, g_snes_hz.apu_rule == 1, accum);
    abort();
}
#endif
/* Whether an instruction's clocks join the APU batch (the interpreted
 * opcode's scheduling predicate). Cached with the horizon on: it changes only
 * with the frame timeline (common_rtl.c invalidates on each change), extended
 * frame timing (likewise) and the cart (reset/load invalidate). */
static inline bool bridge_apu_accumulates(void) {
#if SNESRECOMP_TIMING_HORIZON
    if (g_timing_horizon_mode == SNES_TIMING_HORIZON_ON && g_snes_hz.apu_rule)
        return g_snes_hz.apu_rule == 1;
#endif
    const bool accum = rtl_apu_extended_frame_timing() ||
        !interp_bridge_use_absolute_apu_timeline(
            rtl_apu_frame_timeline_active(), cart_has_sa1(g_snes->cart), false);
#if SNESRECOMP_TIMING_HORIZON
    if (g_timing_horizon_mode) {
        if (g_snes_hz.apu_rule && (g_snes_hz.apu_rule == 1) != accum)
            bridge_apu_rule_mismatch(accum);
        g_snes_hz.apu_rule = accum ? 1 : 2;
    }
#endif
    return accum;
}
static void bridge_aot_credit_master(CpuState *cpu, uint64 clocks) {
    (void)cpu;
    if (!s_interp_bridge_depth || !g_snes) return;
#ifdef SNES_COSIM
    if (cosim_apu_shared_clock()) return;
#endif
    /* Match the interpreted opcode's scheduling predicate. Extended-frame
     * absolute mode still needs a pending marker to schedule boundary sync;
     * bridge_apu_flush owns the absolute/relative choice and does not convert
     * this marker to relative catch-up when the absolute mapping is valid. */
    if (!bridge_apu_accumulates()) return;
    s_apu_pending_master += clocks;
}
/* The preceding native instruction is complete here. Credit callbacks run
 * during fetch/data/stack phases and cannot flush at a safe opcode boundary.
 * Apply the interpreter's existing batch threshold before another native
 * instruction or a host-deadline unwind; never infer or add elapsed credit. */
static void bridge_aot_instruction_boundary(CpuState *cpu) {
    if (!s_interp_bridge_depth || !g_snes || !s_apu_pending_master) return;
    if (s_apu_pending_master < bridge_bounce_flush_thresh()) return;
    snes_sync_master_clock(g_snes, cpu->master_cycles);
    bridge_apu_flush(cpu);
}
/* Region-paced code reports each boundary immediately before it polls
 * interp_bridge_lle_master_deadline_reached. Mark its clock for the H/V IRQ
 * deadline, which only such a poll may take.
 *
 * The interpreter walks the beam after every opcode, and a walk that crosses
 * an HDMA point charges that transfer's stall to the CPU there, before the
 * next instruction and its IRQ poll. Compiled code walks the beam only at its
 * own syncs (a register access, an APU flush), so a stall that fell inside a
 * run of plain instructions was paid at the next sync instead: the clocks of
 * the instructions in between, and the IRQ poll that judges them, were early.
 * Walk here as well once the clock has reached a point where the walk can
 * stall (refresh is already settled, as after an interpreted opcode). The
 * check is snes_next_beam_point, not the exact snes_next_beam_stall: it runs
 * at every compiled instruction, and a walk that charges nothing is harmless. */
/* snes_next_beam_point and the host's next IRQ latch, cached with the
 * horizon on (snes.h g_snes_hz): both are functions of the beam position,
 * the line structure and the IRQ registers, which change only when the beam
 * moves (beamMasterLast with it) or through a path that invalidates the
 * horizon (register access, reset, load, the snes setters). Verify mode
 * recomputes every cached answer and aborts on a difference. */
static inline uint64_t bridge_next_beam_point(void) {
#if SNESRECOMP_TIMING_HORIZON
    if (g_timing_horizon_mode) {
        if (g_snes_hz.beam_point_base == g_snes->beamMasterLast) {
            if (g_timing_horizon_mode == SNES_TIMING_HORIZON_VERIFY) {
                const uint64_t fresh = snes_next_beam_point(g_snes);
                g_snes_hz.verify_beam_point++;
                if (fresh != g_snes_hz.beam_point) {
                    fprintf(stderr, "[timing_horizon] VERIFY MISMATCH beam point at frame %d: "
                            "cached %llu, fresh %llu (beam %llu h=%u v=%u)\n",
                            snes_frame_counter, (unsigned long long)g_snes_hz.beam_point,
                            (unsigned long long)fresh,
                            (unsigned long long)g_snes->beamMasterLast,
                            g_snes->hPos, g_snes->vPos);
                    abort();
                }
            }
            return g_snes_hz.beam_point;
        }
        g_snes_hz.beam_point = snes_next_beam_point(g_snes);
        g_snes_hz.beam_point_base = g_snes->beamMasterLast;
        return g_snes_hz.beam_point;
    }
#endif
    return snes_next_beam_point(g_snes);
}

static inline uint64_t bridge_irq_next_latch(void) {
#if SNESRECOMP_TIMING_HORIZON
    if (g_timing_horizon_mode) {
        if (g_snes_hz.irq_latch_base == g_snes->beamMasterLast) {
            if (g_timing_horizon_mode == SNES_TIMING_HORIZON_VERIFY) {
                const uint64_t fresh = s_irq_next_latch();
                g_snes_hz.verify_irq_latch++;
                if (fresh != g_snes_hz.irq_latch) {
                    fprintf(stderr, "[timing_horizon] VERIFY MISMATCH IRQ latch at frame %d: "
                            "cached %llu, fresh %llu (beam %llu h=%u v=%u)\n",
                            snes_frame_counter, (unsigned long long)g_snes_hz.irq_latch,
                            (unsigned long long)fresh,
                            (unsigned long long)g_snes->beamMasterLast,
                            g_snes->hPos, g_snes->vPos);
                    abort();
                }
            }
            return g_snes_hz.irq_latch;
        }
        g_snes_hz.irq_latch = s_irq_next_latch();
        g_snes_hz.irq_latch_base = g_snes->beamMasterLast;
        return g_snes_hz.irq_latch;
    }
#endif
    return s_irq_next_latch();
}

#if SNESRECOMP_TIMING_HORIZON
/* bridge_irq_next_latch's answer when the horizon is on and the cache holds
 * it, without a call or a side effect; verify mode and a refill go through
 * bridge_irq_next_latch. */
static inline bool bridge_irq_latch_cached(uint64_t *latch) {
    if (g_timing_horizon_mode != SNES_TIMING_HORIZON_ON ||
        g_snes_hz.irq_latch_base != g_snes->beamMasterLast)
        return false;
    *latch = g_snes_hz.irq_latch;
    return true;
}
#endif

static inline void bridge_aot_boundary_mark(const CpuState *cpu) {
    if (s_irq_next_latch) {
        s_aot_boundary_master = cpu->master_cycles;
        s_aot_boundary_marked = 1;
    }
}

/* With the horizon compiled in, kept out of bridge_aot_boundary_hook: the
 * refresh charge, beam walk and APU flush it may run need a large frame that
 * the hook's common path (bridge_aot_boundary_quiet) does not. */
#if SNESRECOMP_TIMING_HORIZON
SNESRECOMP_NOINLINE
#endif
static void bridge_aot_boundary_full(CpuState *cpu) {
    /* Both from fix/ffmq-cycle-drift and #396: settle the DRAM refresh before
     * the deadline poll, as the interpreter does before each opcode, so the
     * H/V IRQ poll does not see a clock 40 short (FFMQ's line-7 raster IRQ
     * slipped past its handler's CLI/WAI window); and walk the beam once the
     * clock reaches a point where the walk can stall, so an HDMA stall lands
     * inside the instruction that crosses it. */
    if (s_interp_bridge_depth && cpu == &g_cpu)
        snes_refresh_charge_unless_settled();
    if (g_snes && cpu->master_cycles >= bridge_next_beam_point())
        snes_sync_master_clock(g_snes, cpu->master_cycles);
    bridge_aot_instruction_boundary(cpu);
    bridge_aot_boundary_mark(cpu);
}

#if SNESRECOMP_TIMING_HORIZON
/* With the horizon on, whether bridge_aot_boundary_full would only mark the
 * clock: the refresh is settled here (no charge), the clock is before the
 * cached next beam point (no walk, no cache refill) and the APU batch is
 * below the flush threshold (no flush). It only reads; verify mode, a cache
 * miss and an unread threshold all take the full path. */
static inline bool bridge_aot_boundary_quiet(const CpuState *cpu) {
    if (g_timing_horizon_mode != SNES_TIMING_HORIZON_ON) return false;
    const uint64_t m = cpu->master_cycles;
    if (s_interp_bridge_depth && cpu == &g_cpu && m != g_refresh_settled_at) return false;
    if (!g_snes) return true;
    if (g_snes_hz.beam_point_base != g_snes->beamMasterLast || m >= g_snes_hz.beam_point)
        return false;
    return !s_interp_bridge_depth || !s_apu_pending_master ||
           (s_bounce_flush_thresh >= 0 && s_apu_pending_master < (uint64_t)s_bounce_flush_thresh);
}
#endif

static void bridge_aot_boundary_hook(CpuState *cpu) {
#if SNESRECOMP_TIMING_HORIZON
    if (bridge_aot_boundary_quiet(cpu)) {
        bridge_aot_boundary_mark(cpu);
        return;
    }
#endif
    bridge_aot_boundary_full(cpu);
}

#if SNESRECOMP_TIMING_HORIZON
/* Timing horizon, interpreter side (timing_horizon.h, snes.h g_snes_hz).
 *
 * After an interpreted opcode the reference path settles the DRAM refresh,
 * copies the clock to the coprocessor clock, syncs the beam, syncs the
 * coprocessors and batches the opcode's clocks for the APU. Below the
 * horizon, refresh and beam sync are counter moves: no refresh point, line
 * end, HDMA point or IRQ match is crossed. The fast path makes exactly
 * those moves and keeps the coprocessor sync and APU batch as they are.
 *
 * It applies only while nothing else touched the clock or the beam since
 * the last boundary (`base`, `beam_base`): an MMIO access syncs the beam,
 * compiled code and DMA move the clock, and every other change to what the
 * horizon was computed from calls snes_timing_horizon_invalidate. */
static inline bool interp_hz_eligible(const CpuState *cpu, uint64_t master_step) {
    const uint64_t m = cpu->master_cycles;
    return cpu == &g_cpu && m < g_snes_hz.interp && m - master_step == g_snes_hz.base &&
           g_snes->beamMasterLast == g_snes_hz.beam_base;
}

/* Exactly the stores the reference block makes below the horizon. */
static inline void interp_hz_advance(CpuState *cpu, uint64_t master_step) {
    const uint64_t m = cpu->master_cycles;
    Snes *snes = g_snes;
    snes_refresh_advance_quiet(m);
    cpu->coprocessor_master_cycles = m;
    snes->hPos = (uint16_t)(snes->hPos + (m - snes->beamMasterLast));
    snes->beamMasterLast = m;
    snes->inVblank = snes->vPos >= 225u;
    g_snes_hz.base = m;
    g_snes_hz.beam_base = m;
    if (g_snes_hz.cart_sync) cart_sync_coprocessors(snes->cart, m);
    if (g_snes_hz.apu_accum) {
        s_apu_pending_master += master_step;
        if (s_apu_pending_master >= bridge_bounce_flush_thresh()) bridge_apu_flush(cpu);
    }
}

/* After the reference block: where the next fast path ends. */
static void interp_hz_recompute(CpuState *cpu) {
    g_snes_hz.base = cpu->master_cycles;
    if (!g_timing_horizon_mode || cpu != &g_cpu || !g_snes) {
        g_snes_hz.interp = 0;
        return;
    }
    g_snes_hz.beam_base = g_snes->beamMasterLast;
    /* The refresh bound holds from the watermark; the block's charge left
     * it at the clock unless a beam stall or APU flush moved the clock on. */
    const uint64_t refresh = g_refresh_charged_upto == cpu->master_cycles ? g_snes_hz.refresh : 0;
    const uint64_t beam = snes_beam_quiet_until(g_snes);
    g_snes_hz.interp = refresh < beam ? refresh : beam;
    const Cart *cart = g_snes->cart;
    g_snes_hz.cart_sync = cart && (cart->superfx || cart->cx4 || cart->dsp1 || cart->sdd1 || cart->sa1);
    g_snes_hz.apu_accum = bridge_apu_accumulates();
}

/* Verify mode: what the fast path would leave, checked after the reference
 * block ran instead. Kept out of the interpreter loop: static storage rather
 * than a Snes-sized local in its frame, and helpers that are not inlined. */
typedef struct {
    Snes snes;
    Dma dma;
    uint64_t master, wm, phase, next, from, pending;
    bool flush;
} InterpHzExpect;
static InterpHzExpect s_hz_expect;

#if defined(__GNUC__) || defined(__clang__)
#define INTERP_HZ_COLD __attribute__((noinline, cold))
#else
#define INTERP_HZ_COLD NOINLINE
#endif

INTERP_HZ_COLD static void interp_hz_expect(const CpuState *cpu, uint64_t master_step) {
    InterpHzExpect *x = &s_hz_expect;
    const uint64_t m = cpu->master_cycles;
    memcpy(&x->snes, g_snes, sizeof x->snes);
    if (g_snes->dma) memcpy(&x->dma, g_snes->dma, sizeof x->dma);
    x->snes.hPos = (uint16_t)(x->snes.hPos + (m - x->snes.beamMasterLast));
    x->snes.beamMasterLast = m;
    x->snes.inVblank = x->snes.vPos >= 225u;
    x->master = m;
    x->wm = m;
    x->phase = g_snes_hz.refresh_at_beam ? g_refresh_phase
                                         : g_refresh_phase + (m - g_refresh_charged_upto);
    x->next = g_refresh_next;
    x->from = g_snes_hz.refresh_at_beam ? m : g_refresh_next_from;
    x->pending = s_apu_pending_master + (g_snes_hz.apu_accum ? master_step : 0u);
    x->flush = x->pending >= bridge_bounce_flush_thresh();
}

INTERP_HZ_COLD static void interp_hz_check(const CpuState *cpu, uint32_t pc) {
    InterpHzExpect *x = &s_hz_expect;
    /* The APU batch flush is the same code on both paths; it alone moves
     * apuCatchupCycles. */
    x->snes.apuCatchupCycles = g_snes->apuCatchupCycles;
    const char *what = NULL;
    if (cpu->master_cycles != x->master) what = "master clock";
    else if (cpu->coprocessor_master_cycles != x->master) what = "coprocessor clock";
    else if (g_refresh_charged_upto != x->wm) what = "refresh watermark";
    else if (g_refresh_phase != x->phase) what = "refresh phase";
    else if (g_refresh_next != x->next || g_refresh_next_from != x->from) what = "refresh point cache";
    else if (g_refresh_settled_at != x->master) what = "refresh settled clock";
    else if (!x->flush && s_apu_pending_master != x->pending) what = "APU batch";
    else if (memcmp(&x->snes, g_snes, sizeof x->snes) != 0) what = "beam/IRQ state (Snes)";
    else if (g_snes->dma && memcmp(&x->dma, g_snes->dma, sizeof x->dma) != 0) what = "DMA/HDMA state";
    if (!what) return;
    fprintf(stderr,
            "[timing_horizon] VERIFY MISMATCH interpreter fast path at frame %d pc %06x: %s "
            "(master %llu, horizon %llu, expected h=%u v=%u, got h=%u v=%u master %llu)\n",
            snes_frame_counter, pc, what, (unsigned long long)x->master,
            (unsigned long long)g_snes_hz.interp, x->snes.hPos, x->snes.vPos,
            g_snes->hPos, g_snes->vPos, (unsigned long long)cpu->master_cycles);
    abort();
}
#endif
/* SNESRECOMP_ORACLE / SNESRECOMP_ORACLE_FRAMES (snes/aot_oracle.c): the
 * bridge side. While interp_only is set no call bounces into compiled code
 * and no paused compiled body is resumed; a nonzero exclude keeps that one
 * variant interpreted. The hooks are NULL unless the oracle is on. */
static int s_oracle_interp_only;
static uint32_t s_oracle_exclude;
/* SNESRECOMP_FUNCDIFF localisation (snes/aot_funcdiff.c): while an allow
 * list is set, a call bounces into compiled code only if its variant is on
 * the list, and every call that could have bounced is reported. */
static const uint32_t *s_oracle_allow;
static unsigned s_oracle_allow_n;
static int s_oracle_allow_on;
void (*g_interp_bridge_oracle_candidate)(uint32_t key) = 0;
static int oracle_allowed(uint32_t key) {
    if (!s_oracle_allow_on) return 1;
    for (unsigned i = 0; i < s_oracle_allow_n; i++)
        if (s_oracle_allow[i] == key) return 1;
    return 0;
}
void (*g_interp_bridge_oracle_call)(CpuState *cpu, uint32_t target, uint8_t frame_size) = 0;

/* hle_func PCs, registered by the generated hle_funcs_v2.c of a program that
 * declares any (docs/HLE_FUNC.md). The interpreter runs the replacement on
 * every arrival at one of them, not only on calls. */
#define HLE_FUNC_PCS_MAX 1024
static uint32_t s_hle_func_pcs[HLE_FUNC_PCS_MAX];
static unsigned s_hle_func_pc_count;
bool snes_hle_func_register_pcs(const uint32_t *pcs, unsigned count) {
    for (unsigned i = 0; i < count; i++) {
        if (s_hle_func_pc_count >= HLE_FUNC_PCS_MAX) return false;
        s_hle_func_pcs[s_hle_func_pc_count++] = pcs[i] & 0xFFFFFFu;
    }
    return true;
}
static int hle_func_at(uint32_t pc24) {
    for (unsigned i = 0; i < s_hle_func_pc_count; i++)
        if ((s_hle_func_pcs[i] & 0xFFFFu) == (pc24 & 0xFFFFu) &&
            cpu_dispatch_pc_matches(s_hle_func_pcs[i], pc24))
            return 1;
    return 0;
}
void (*g_interp_bridge_oracle_collect)(uint32_t key) = 0;
uint32_t interp_bridge_oracle_key(const CpuState *cpu, uint32_t target) {
    return ((target & 0xFFFFFFu) << 3) | ((cpu->emulation ? 1u : 0u) << 2) |
           ((cpu->m_flag ? 1u : 0u) << 1) | (cpu->x_flag ? 1u : 0u);
}

/* Count of AOT bodies entered through the paired ABI. Exposed so a host
 * can tell a genuinely-compiled run from one that quietly interpreted
 * everything -- without it, a wall-clock tier comparison is unreadable. */
unsigned long long g_interp_bridge_bounces = 0;
/* Opcodes the bridge INTERPRETED. Together with the bounce count this says
 * how much of a run the AOT tier is actually carrying. */
unsigned long long g_interp_bridge_steps = 0;

/* Optional host coverage hooks. Both are NULL by default and cost one
 * predictable branch when unset.
 *
 * A host that drives the guest through run_loop cannot see executed PCs the
 * way a per-opcode host can, so any executed-PC bitmap it keeps is empty --
 * which silently invalidates every coverage tool built on one.
 *
 * The two hooks are deliberately NOT interchangeable:
 *
 *   pc_hook     fires once per INTERPRETED opcode, with the architectural PC
 *               and the live widths. Exact.
 *   bounce_hook fires once per compiled body ENTERED, with its entry PC and
 *               entry widths. This is an entry, not an extent: a compiled body
 *               executes an unknown number of opcodes without reporting them.
 *
 * A host must not treat a bounce as coverage of the body interior. Manifest
 * min_pc24/max_pc24 will not fill that gap either -- those bounds swallow
 * nested routines and stop short of a truncated one, so expanding them
 * manufactures coverage that was never executed. Report entered variants
 * separately and join them by key instead. */
void (*g_interp_bridge_pc_hook)(uint32_t pc24, int m_flag, int x_flag) = 0;
int g_interp_bridge_pc_hook_aot = 0;
void (*g_interp_bridge_bounce_hook)(uint32_t pc24, int m_flag, int x_flag) = 0;
/* Architectural stack boundary of the currently active interpreter frame.
 * A rewritten AOT return that has already popped above this boundary belongs
 * to a compiled ancestor, not to this interpreter's guest call chain. */
static uint16_t s_interp_owner_exit_s = 0;
static int      s_interp_owner_exit_valid = 0;
/* ...but a SCHEDULER / whole-program frame (yield_pc != 0) has no such
 * boundary. It entered at whatever S the previous frame yielded from --
 * typically deep inside a wait-for-vblank routine -- and its guest program
 * legitimately runs and returns ABOVE that S on every frame. Its s_exit is a
 * resume point, not a compiled-ancestor boundary, so "S crossed above the
 * watermark" proves nothing there. The RTS return-past-entry watermark was
 * already disabled for yield_pc mode for exactly this reason; these three
 * owner-crossing tests were not, which is the bug.
 *
 * Super Metroid, pressing Start at the title: FileSelectMenu_0_FadeOutConfigGfx
 * ($81:944E) reaches WaitForNMI through a JSR, so the frame resumes at
 * S=$1FEC; LoadInitialMenuTiles then JSLs SetupDmaTransfer ($80:91A9) at
 * S=$1FF0, whose compiled body rewrites its return (+8 inline bytes). The
 * rewrite was read as a compiled ancestor's, run in a nested tier frame, and
 * surfaced as SKIP_1 that abandoned the live scheduler frame -- the next host
 * frame then injected NMI at a stale PC over a half-unwound stack and ran
 * garbage into InvalidInterrupt_Crash ($80:8573). */
static int      s_interp_owner_is_scheduler = 0;

/* Has a post-return S crossed above the owning interpreter frame's exit
 * watermark, into a compiled ancestor? Never true for a scheduler owner.
 * One predicate, three call sites: they must agree, and when they were
 * spelled out separately they did not. */
static int interp_owner_crossed(uint16_t post_s) {
    if (!s_interp_owner_exit_valid || s_interp_owner_is_scheduler)
        return 0;
    const uint16_t d = (uint16_t)(post_s - s_interp_owner_exit_s);
    return d != 0 && d < 0x8000u;
}
/* Recomp-stack depth immediately before any interpreter frame bounces into a
 * paired AOT root. A rewritten return in that root belongs directly to the
 * interpreter; one reached below that root belongs to a compiled ancestor
 * and must first finish/skip that ancestor in the ordinary nested tier path.
 * Saved/restored around each bounce because bridge runs nest. */
static int      s_interp_bounce_recomp_base = -1;
/* PC of the opcode the interpreter is executing, published immediately before
 * it executes; 0 while compiled code runs (cleared at every bounce into an
 * AOT body and when a bridge frame returns to its compiled caller). Write-site
 * attribution reads it: the WRAM-watch recorder (cpu_trace.c), the address
 * write-log (cpu_state.c) and the off-rails report (common_rtl.c). Compiled
 * code keeps no per-instruction PC, so 0 there means "attribute to the block",
 * never a stale interpreter PC. Always published -- one store per step, next
 * to the step ring's -- so attribution never depends on what was armed. */
uint32_t g_interp_wlog_pc24 = 0;
static uint32_t s_lle_bounce_exclusions[16];
static size_t   s_lle_bounce_exclusion_count;

static int s_aot_resume_n; /* compiled-resume records pending (AotResumeRec, below) */

/* ── Idle-loop fast-forward (docs/IDLE_POLL.md, "Table loops") ─────────────
 * A wait loop that only reads memory nothing can change before the next event
 * is charged whole iterations up to just before that event, and then runs on
 * normally, so the event is taken at the instruction boundary the spinning
 * loop would reach. The recompiler proves the loop's shape from the ROM bytes
 * (IdleLoopTable); everything that depends on the machine's state is checked
 * here before each skip. */
static const IdleLoopTable *s_idle_loops;
/* Loop heads by the low 15 bits of their PC (= of their ROM offset under
 * every mapping): a one-bit test keeps the lookup off the common path. */
static uint8_t s_idle_loop_heads[0x8000u >> 3];
/* Iterations of room kept between a skip's end and the limit. One is the
 * design (docs/IDLE_POLL.md, "Limit"); tests lower it to prove they see a
 * skip that runs late. */
static int s_idle_ff_margin = 1;
static InterpIdleFfStats s_idle_ff_stats;
/* The DRAM refresh stall (common_cpu_infra.c snes_refresh_charge). */
#define IDLE_FF_REFRESH_CLOCKS 40u
#define IDLE_FF_MAX_STEPS 8

/* Opt-in (interp_bridge.h): SNESRECOMP_IDLE_FF overrides either way. */
static bool s_idle_ff_host;
void interp_bridge_set_idle_ff(bool on) { s_idle_ff_host = on; }
static bool idle_ff_on(void) {
    static int env = -2;
    if (env == -2) {
        const char *e = getenv("SNESRECOMP_IDLE_FF");
        env = e ? e[0] != '0' : -1;
    }
    return env >= 0 ? env : s_idle_ff_host;
}

void interp_bridge_select_idle_loops(const IdleLoopTable *table) {
    s_idle_loops = table && table->count ? table : NULL;
    memset(s_idle_loop_heads, 0, sizeof s_idle_loop_heads);
    if (!s_idle_loops) return;
    for (unsigned i = 0; i < table->count; i++) {
        const uint32_t k = table->entries[i].rom_offset & 0x7FFFu;
        s_idle_loop_heads[k >> 3] |= (uint8_t)(1u << (k & 7));
    }
}
void interp_bridge_idle_ff_stats(InterpIdleFfStats *out) {
    if (out) *out = s_idle_ff_stats;
}
void interp_bridge_idle_ff_set_margin(int iterations) {
    s_idle_ff_margin = iterations;
}

static inline int idle_loop_head_bit(uint32_t pc24) {
    const uint32_t k = pc24 & 0x7FFFu;
    return (s_idle_loop_heads[k >> 3] >> (k & 7)) & 1u;
}

/* The ROM offset of pc24 with `len` bytes mapped contiguously after it, or
 * -1 (not ROM, or the bytes cross a mapping window). */
static int64_t idle_loop_rom_offset(uint32_t pc24, unsigned len) {
    if (!g_snes || !g_snes->cart || !g_snes->cart->rom) return -1;
    Cart *cart = g_snes->cart;
    const uint8_t bank = (uint8_t)(pc24 >> 16);
    const uint16_t a = (uint16_t)pc24;
    if ((uint32_t)a + len > 0x10000u) return -1;
    const uint8_t *p = cart_getRomPtr(cart, bank, a);
    if (!p || cart_getRomPtr(cart, bank, (uint16_t)(a + len - 1)) != p + len - 1)
        return -1;
    return (int64_t)(p - cart->rom);
}

static uint32_t idle_loop_hash(const uint8_t *p, unsigned len) {
    uint32_t h = 0x811C9DC5u;
    for (unsigned i = 0; i < len; i++) h = (h ^ p[i]) * 0x01000193u;
    return h;
}

/* The table entries for the loop at pc24 decoded with (m, x), as [*first,
 * *first + count); 0 when there are none or the bytes differ. */
static unsigned idle_loop_find(uint32_t pc24, uint8_t mx,
                               const IdleLoopEntry **first) {
    const IdleLoopTable *t = s_idle_loops;
    if (!t) return 0;
    const int64_t off = idle_loop_rom_offset(pc24, 1);
    if (off < 0) return 0;
    unsigned lo = 0, hi = t->count;
    while (lo < hi) {
        const unsigned mid = (lo + hi) / 2;
        const IdleLoopEntry *e = &t->entries[mid];
        if (e->rom_offset < (uint32_t)off ||
            (e->rom_offset == (uint32_t)off && e->mx < mx)) lo = mid + 1;
        else hi = mid;
    }
    unsigned n = 0;
    while (lo + n < t->count && t->entries[lo + n].rom_offset == (uint32_t)off &&
           t->entries[lo + n].mx == mx)
        n++;
    *first = &t->entries[lo];
    return n;
}

/* What one iteration costs from the head state, step by step, and whether
 * every byte it reads is WRAM or ROM (bridge_read_is_stable). */
typedef struct IdleLoopRegs {
    uint8_t pb, db, m, xf;
    uint16_t pc, d, x, y;
} IdleLoopRegs;
typedef struct IdleLoopCost {
    int n;
    uint8_t cyc[IDLE_FF_MAX_STEPS];
    uint32_t master[IDLE_FF_MAX_STEPS];
    uint64_t iter_cycles, iter_master;
} IdleLoopCost;
static int idle_loop_cost(const IdleLoopEntry *e, const IdleLoopRegs *r,
                          IdleLoopCost *c) {
    const IdleLoopTable *t = s_idle_loops;
    if (e->n_steps == 0 || e->n_steps > IDLE_FF_MAX_STEPS) return 0;
    const int64_t off = idle_loop_rom_offset(((uint32_t)r->pb << 16) | r->pc, e->len);
    if (off < 0 || (uint32_t)off != e->rom_offset ||
        idle_loop_hash(g_snes->cart->rom + off, e->len) != e->hash)
        return 0;
    memset(c, 0, sizeof *c);
    c->n = e->n_steps;
    for (int i = 0; i < c->n; i++) {
        const IdleLoopStep *s = &t->steps[e->first_step + (unsigned)i];
        unsigned cyc = s->cyc;
        uint32_t master = 0;
        const uint16_t pc = (uint16_t)(r->pc + s->off);
        for (unsigned b = 0; b < s->len; b++)
            master += cpu_region_speed(((uint32_t)r->pb << 16) | (uint16_t)(pc + b));
        if ((s->flags & IDLE_STEP_DP) && (r->d & 0xFFu)) cyc++;
        if (s->width) {
            uint32_t index = (s->flags & IDLE_STEP_INDEX_X) ? r->x
                           : (s->flags & IDLE_STEP_INDEX_Y) ? r->y : 0;
            if (r->xf) index &= 0xFFu;
            for (unsigned j = 0; j < s->width; j++) {
                uint32_t adr;
                switch (s->mode) {
                case SNES_MODE_DP: case SNES_MODE_DP_X: case SNES_MODE_DP_Y:
                    adr = (uint16_t)(r->d + s->operand + index + j);
                    break;
                case SNES_MODE_ABS: case SNES_MODE_ABS_X: case SNES_MODE_ABS_Y:
                    adr = ((((uint32_t)r->db << 16) | (uint16_t)s->operand) +
                           index + j) & 0xFFFFFFu;
                    break;
                case SNES_MODE_LONG: case SNES_MODE_LONG_X:
                    adr = (s->operand + index + j) & 0xFFFFFFu;
                    break;
                default:
                    return 0;
                }
                if (!bridge_read_is_stable(adr)) return 0;
                master += cpu_region_speed(adr);
            }
            if ((s->flags & IDLE_STEP_XCROSS) && r->xf &&
                (((uint16_t)s->operand & 0xFFu) + index) > 0xFFu)
                cyc++;
        }
        const unsigned bus = (unsigned)s->len + s->width;
        if (cyc < bus) return 0;
        master += (uint32_t)(cyc - bus) * 6u;
        c->cyc[i] = (uint8_t)cyc;
        c->master[i] = master;
        c->iter_cycles += cyc;
        c->iter_master += master;
    }
    return 1;
}

/* The master clock every skipped instruction boundary must stay before, or 0
 * when nothing may be skipped: the run's deadline; one clock past the next H/V
 * IRQ match, where the beam walk latches it (whether or not I is set: the
 * latch ends the walk there; snes_next_irq_master, as the frame driver's
 * next_irq_latch). NMI is the driver's: its deadline already sits at the
 * field's end. An HDMA point is not a limit: `*hdma` says a channel may run,
 * and idle_loop_charge walks the beam at each one it crosses. Refused
 * outright: carts with any coprocessor, DMA in progress, HDMA into the WRAM
 * port (the only way HDMA reaches memory a wait loop can read), an IRQ already
 * latched, a beam the CPU clock is not synced to. */
static uint64_t idle_loop_limit(const CpuState *cpu, int *hdma_out) {
    Snes *snes = g_snes;
    if (!snes || !snes->cart || !s_lle_master_deadline) return 0;
    const Cart *cart = snes->cart;
    if (cart->superfx || cart->cx4 || cart->sa1 || cart->dsp1 || cart->sdd1)
        return 0;
    int hdma = !snes->dma;           /* unknown: assume it may run */
    if (snes->dma) {
        if (snes->dma->dmaBusy) return 0;
        for (int c = 0; c < 8; c++) {
            const DmaChannel *ch = &snes->dma->channel[c];
            if (!ch->hdmaActive) continue;
            hdma = 1;
            if (ch->bAdr >= 0x7D && ch->bAdr <= 0x83) return 0;
        }
    }
    if (snes->beamMasterLast != cpu->master_cycles) return 0;
    /* A master deadline that is not an event (the exact driver's DRAM refresh
     * stop, a late-NMI watch step) is not a limit: the skip charges each
     * refresh stall at the clock a step crosses it, and a wait loop makes no
     * $4200 write for a watch step to see. The run yields at its first
     * boundary past the deadline, as after a long instruction
     * (interp_bridge_hle_deadline_within reads the same pair). */
    uint64_t limit = s_lle_event_deadline > s_lle_master_deadline
                         ? s_lle_event_deadline : s_lle_master_deadline;
    if (snes->hIrqEnabled || snes->vIrqEnabled) {
        if (snes->inIrq) return 0;
        uint64_t match;
        if (snes_next_irq_master(snes, snes->beamMasterLast, &match) &&
            match + 1u < limit)
            limit = match + 1u;
    }
    *hdma_out = hdma;
    return limit;
}

/* The most one line's HDMA can stall the CPU: 18 clocks of overhead, then per
 * channel 8, 16 more for an indirect address, and 4 bytes at 8 each (466 for
 * all eight). When an HDMA point falls inside the room kept before the limit,
 * the room grows by this much, so a stall there cannot carry the last
 * iterations past it. A line is at least 1360 clocks, so while the room stays
 * under one, it holds at most one HDMA point. */
#define IDLE_FF_HDMA_STALL_MAX 1024u
#define IDLE_FF_SHORT_LINE 1360u

/* Charge whole iterations of `c` while every instruction boundary of the
 * iteration, and of `s_idle_ff_margin` more, stays before `limit`: per step
 * the cycles, the master clocks, the refresh stall and the APU's pending time
 * with its flush at the same threshold as an interpreted step. With `hdma`,
 * the beam is walked at the first step boundary at or past each point where
 * its walk can stall the CPU (snes_next_beam_stall), as the interpreter walks
 * it after every opcode: the stall lands at the same boundary, and the walks
 * in between, which charge nothing, are not needed. The CPU ends where it
 * began, at the loop head. Returns the iterations charged. */
static uint64_t idle_loop_charge(CpuState *cpu, const IdleLoopCost *c,
                                 uint64_t limit, uint64_t max_iterations, int hdma) {
    const uint64_t room = s_idle_ff_margin < 0 ? 0 :
        (uint64_t)(s_idle_ff_margin + 1) * (c->iter_master + IDLE_FF_REFRESH_CLOCKS);
    if (hdma && room + IDLE_FF_HDMA_STALL_MAX >= IDLE_FF_SHORT_LINE) return 0;
    uint64_t stall_at = hdma ? snes_next_beam_stall(g_snes) : UINT64_MAX;
    const int apu_pending =
        rtl_apu_extended_frame_timing() ||
        !interp_bridge_use_absolute_apu_timeline(
            rtl_apu_frame_timeline_active(), cart_has_sa1(g_snes->cart), false);
    const uint64_t master0 = cpu->master_cycles;
    uint64_t n = 0;
    while (n < max_iterations) {
        uint64_t need = room;
        if (stall_at < cpu->master_cycles + room + IDLE_FF_HDMA_STALL_MAX)
            need += IDLE_FF_HDMA_STALL_MAX;
        if (cpu->master_cycles + need >= limit) break;
        for (int i = 0; i < c->n; i++) {
            BRIDGE_CHARGE_REPLAYED(cpu, c->cyc[i]);
            cpu->master_cycles += c->master[i];
            snes_refresh_charge();
            if (cpu->master_cycles >= stall_at) {
                cpu->coprocessor_master_cycles = cpu->master_cycles;
                snes_sync_master_clock(g_snes, cpu->master_cycles);
                stall_at = snes_next_beam_stall(g_snes);
            }
            if (apu_pending) {
                s_apu_pending_master += c->master[i];
                if (s_apu_pending_master >= bridge_bounce_flush_thresh()) {
                    cpu->coprocessor_master_cycles = cpu->master_cycles;
                    snes_sync_master_clock(g_snes, cpu->master_cycles);
                    bridge_apu_flush(cpu);
                    if (hdma) stall_at = snes_next_beam_stall(g_snes);
                }
            }
        }
        n++;
    }
    if (n) {
        cpu->coprocessor_master_cycles = cpu->master_cycles;
        snes_sync_master_clock(g_snes, cpu->master_cycles);
        cart_sync_coprocessors(g_snes->cart, cpu->master_cycles);
        s_idle_ff_stats.skips++;
        s_idle_ff_stats.iterations += n;
        s_idle_ff_stats.steps += n * (uint64_t)c->n;
        s_idle_ff_stats.cycles += n * c->iter_cycles;
        s_idle_ff_stats.master_clocks += cpu->master_cycles - master0;
    }
    return n;
}

/* The compiled tier's entry (docs/IDLE_POLL.md, "Where it runs"): `cpu`
 * stands at the head of a table loop whose previous iteration it has just
 * executed from this same state. Skips what may be skipped and returns the
 * iterations charged; execution continues at the head. */
uint64_t interp_bridge_idle_loop_ff(CpuState *cpu, uint32_t head_pc24,
                                    uint64_t max_iterations) {
    if (!s_idle_loops || !idle_ff_on() || cpu->emulation || !idle_loop_head_bit(head_pc24))
        return 0;
    const IdleLoopEntry *first;
    const unsigned n = idle_loop_find(head_pc24,
        (uint8_t)(((cpu->m_flag & 1u) << 1) | (cpu->x_flag & 1u)), &first);
    const IdleLoopRegs r = { cpu->PB, cpu->DB, (uint8_t)(cpu->m_flag & 1u),
                             (uint8_t)(cpu->x_flag & 1u), (uint16_t)head_pc24,
                             cpu->D, cpu->X, cpu->Y };
    for (unsigned k = 0; k < n; k++) {
        IdleLoopCost c;
        if (!idle_loop_cost(&first[k], &r, &c)) continue;
        int hdma = 0;
        const uint64_t limit = idle_loop_limit(cpu, &hdma);
        return limit ? idle_loop_charge(cpu, &c, limit, max_iterations, hdma) : 0;
    }
    return 0;
}

/* The interpreter's run-state ring (the quiescent detector's) and per-step
 * costs, kept for the last 64 steps of a whole-program run.
 *
 * The registers are packed into two words, because the detector records and
 * compares them after every interpreted opcode: two word compares instead of
 * seventeen field compares, and no clearing of a padded record. The program
 * bank is the PC's top byte, so it is not stored apart; the flags are bools.
 *   regs0: PC (24 bits, bank included) | A << 24 | X << 40 | DB << 56
 *   regs1: Y | S << 16 | D << 32 | C Z V N I D M X E at bits 48..56 */
typedef struct QuiescentState {
    uint64_t regs0, regs1;
    uint64_t write_epoch;
    uint64_t continuous_read_epoch;
    uint64_t idle_live_epoch, volatile_read_epoch;
    long step;
    unsigned repeats, idle_repeats;
} QuiescentState;

static inline void quiescent_pack(QuiescentState *q, uint32_t pc24, const Interp816 *in) {
    q->regs0 = (uint64_t)(pc24 & 0xFFFFFFu) | (uint64_t)in->a << 24 |
               (uint64_t)in->x << 40 | (uint64_t)in->db << 56;
    q->regs1 = (uint64_t)in->y | (uint64_t)in->sp << 16 | (uint64_t)in->dp << 32 |
               (uint64_t)((unsigned)in->c | (unsigned)in->z << 1 | (unsigned)in->v << 2 |
                          (unsigned)in->n << 3 | (unsigned)in->i << 4 | (unsigned)in->d << 5 |
                          (unsigned)in->mf << 6 | (unsigned)in->xf << 7 |
                          (unsigned)in->e << 8) << 48;
}
static inline uint32_t quiescent_pc(const QuiescentState *q) { return (uint32_t)(q->regs0 & 0xFFFFFFu); }
static inline bool quiescent_i(const QuiescentState *q) { return (q->regs1 >> 52) & 1u; }
/* The registers back into the interpreter, at the recorded state. */
static inline void quiescent_unpack(const QuiescentState *q, Interp816 *in) {
    const uint64_t r0 = q->regs0, r1 = q->regs1;
    in->k = (uint8_t)(r0 >> 16); in->pc = (uint16_t)r0;
    in->a = (uint16_t)(r0 >> 24); in->x = (uint16_t)(r0 >> 40); in->db = (uint8_t)(r0 >> 56);
    in->y = (uint16_t)r1; in->sp = (uint16_t)(r1 >> 16); in->dp = (uint16_t)(r1 >> 32);
    in->c = (r1 >> 48) & 1u; in->z = (r1 >> 49) & 1u; in->v = (r1 >> 50) & 1u;
    in->n = (r1 >> 51) & 1u; in->i = (r1 >> 52) & 1u; in->d = (r1 >> 53) & 1u;
    in->mf = (r1 >> 54) & 1u; in->xf = (r1 >> 55) & 1u; in->e = (r1 >> 56) & 1u;
}
/* What step `step` cost when it ran its opcode here. Every step records its
 * slot with its ring entry: -1 until the opcode's cost is in, so a step that
 * ran none here (a skip, a hook redirect, a bounce into compiled code) leaves
 * "no cost", never the cost of the step that used the slot before. */
typedef struct IdleStepCost { uint64_t master; long step; uint8_t cyc, open_bus; } IdleStepCost;

static int quiescent_same_regs(const QuiescentState *a, const QuiescentState *b) {
    return a->regs0 == b->regs0 && a->regs1 == b->regs1;
}

/* The interpreter's side. `steps` is the step about to run, at `pc`, a table
 * loop head reached by a backward branch; ring[steps & 63] holds its state.
 * The previous `period` steps must be one full interpreted iteration of the
 * table loop from the same state: same PCs, same per-step clocks as the
 * table's model, no write, no device read, at least one read the quiescent
 * detector counts as live (else that detector, not this, owns the loop) and no
 * declared idle poll or pre-opcode hook on the path. Returns the steps
 * skipped (whole iterations); 0 leaves the step to run normally. A skip whose
 * limit is too close sets *retry_at to that limit. */
static long bridge_idle_ff_interp(CpuState *cpu, const Interp816 *in,
                                  uint32_t pc, long steps, long step_cap,
                                  const QuiescentState *ring,
                                  const IdleStepCost *cost, uint64_t *retry_at) {
    /* Compiled-resume records need no check (docs/IDLE_POLL.md, "Runtime
     * guards"): those above the loop's S wait until S reaches them, which a
     * wait loop never changes; one at or below it was taken or dropped at the
     * first step the loop ran at this S, before any iteration was seen. */
    if (in->e) return 0;
    /* Builds that observe every instruction (beam trace, debug server,
     * co-simulation) keep interpreting it. */
#if SNESRECOMP_TRACE || defined(SNES_COSIM)
    return 0;
#endif
    const QuiescentState *now = &ring[steps & 63];
    if (now->step != steps || quiescent_pc(now) != pc) return 0;
    const IdleLoopEntry *first;
    const unsigned n = idle_loop_find(pc, (uint8_t)((in->mf << 1) | in->xf), &first);
    for (unsigned k = 0; k < n; k++) {
        const IdleLoopEntry *e = &first[k];
        const long period = e->n_steps;
        if (steps < period || period > 63) continue;
        const QuiescentState *old = &ring[(steps - period) & 63];
        if (old->step != steps - period || !quiescent_same_regs(old, now) ||
            old->write_epoch != now->write_epoch ||
            old->volatile_read_epoch != now->volatile_read_epoch)
            continue;
        const uint64_t live = now->continuous_read_epoch - old->continuous_read_epoch;
        const uint64_t idle_live = now->idle_live_epoch - old->idle_live_epoch;
        if (!live) continue;
        const IdleLoopRegs r = { in->k, in->db, in->mf, in->xf, (uint16_t)pc,
                                 in->dp, in->x, in->y };
        IdleLoopCost c;
        if (!idle_loop_cost(e, &r, &c)) continue;
        int same = 1;
        for (long j = 0; j < period && same; j++) {
            const IdleLoopStep *st = &s_idle_loops->steps[e->first_step + (unsigned)j];
            const uint32_t at = (pc & 0xFF0000u) | (uint16_t)(pc + st->off);
            const QuiescentState *q = &ring[(steps - period + j) & 63];
            const IdleStepCost *sc = &cost[(steps - period + j) & 63];
            if (q->step != steps - period + j || quiescent_pc(q) != at ||
                sc->step != q->step)
                same = 0;     /* not one interpreted iteration */
            else if (sc->cyc != c.cyc[j] || sc->master != c.master[j]) {
                s_idle_ff_stats.model_mismatches++;
                same = 0;
            } else if (s_pre_opcode_hook_count &&
                       (s_pre_opcode_hook_bits[(at & 0xFFFFu) >> 3] >> (at & 7)) & 1u)
                same = 0;
            else if (s_idle_poll_count && bridge_is_idle_poll(at))
                same = 0;
        }
        if (!same) continue;
        int hdma = 0;
        const uint64_t limit = idle_loop_limit(cpu, &hdma);
        if (!limit) return 0;
        const long left = step_cap - steps - period - 1;
        if (left < period) return 0;
        const uint64_t it = idle_loop_charge(cpu, &c, limit, (uint64_t)(left / period), hdma);
        if (!it) {
            *retry_at = limit;
            return 0;
        }
        s_interp_continuous_read_epoch += it * live;
        s_interp_idle_live_epoch += it * idle_live;
        return (long)(it * (uint64_t)period);
    }
    return 0;
}

bool interp_bridge_guest_scope_idle(void) {
    return !s_interp_bridge_depth && !s_lle_sched_depth &&
           !s_interp_bounce_owner_depth && !s_lle_unwind_active;
}
void interp_bridge_guest_scope_unwind(void) {
    s_interp_bridge_depth = s_lle_sched_depth = 0;
    s_lle_irq_owner_depth = 0;
    s_interp_bounce_owner_depth = 0;
    s_interp_bounce_recomp_base = -1;
    s_interp_owner_exit_s = 0;
    s_interp_owner_exit_valid = s_interp_owner_is_scheduler = 0;
    s_sched_yield_pc = s_sched_yield_flag_addr = s_sched_yield_flag_value = 0;
    s_lle_unwind_active = s_lle_unwind_owner_depth = 0;
    s_lle_unwind_pc24 = 0;
    s_lle_unwind_is_deadline = s_lle_next_unwind_is_deadline = 0;
    s_aot_resume_n = 0;
    g_interp_wlog_pc24 = 0;
}

/* Debug lever (SNESRECOMP_LLE_INTERP_TARGET_FILE): a file of hex PC24s, one per
 * line, each forced to the byte interpreter instead of its AOT body. Unbounded
 * (unlike the 16-slot programmatic list) so a whole seeded root set can be
 * disabled at once for structural-vs-execution bisection, editable between runs
 * with no rebuild. Sorted for bsearch; masked to 24 bits. */
static uint32_t *s_interp_file_targets;
static size_t    s_interp_file_count;
static int interp_file_target_cmp(const void *a, const void *b) {
    uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b;
    return (x > y) - (x < y);
}
/* Lazy-load the SNESRECOMP_LLE_INTERP_TARGET_FILE set (idempotent). Shared by
 * the interp->AOT bounce gate and the AOT body-entry guard (rtl_aot_node_denied),
 * so the set is populated no matter which fires first. */
static void ensure_interp_file_targets_loaded(void) {
    static int s_loaded;
    if (s_loaded) return;
    s_loaded = 1;
    const char *fp = getenv("SNESRECOMP_LLE_INTERP_TARGET_FILE");
    if (!fp || !*fp) return;
    FILE *f = fopen(fp, "r");
    if (!f) return;
    size_t cap = 256, n = 0;
    uint32_t *arr = (uint32_t *)malloc(cap * sizeof *arr);
    char line[64];
    while (arr && fgets(line, sizeof line, f)) {
        char *end = NULL;
        unsigned long pc = strtoul(line, &end, 16);
        if (end == line) continue;
        if (n == cap) {
            cap *= 2;
            uint32_t *g = (uint32_t *)realloc(arr, cap * sizeof *arr);
            if (!g) break;
            arr = g;
        }
        arr[n++] = (uint32_t)(pc & 0xFFFFFFu);
    }
    fclose(f);
    if (arr && n) {
        qsort(arr, n, sizeof *arr, interp_file_target_cmp);
        s_interp_file_targets = arr;
        s_interp_file_count = n;
    } else {
        free(arr);
    }
}

/* AOT body-entry guard: generated variant bodies (when emitted with the
 * SNESRECOMP_EMIT_AOT_DENY_GATE codegen flag) call this at the prologue and
 * tier down to the interpreter if their PC is in the deny set. Unlike the
 * interp->AOT bounce gate, this fires for EVERY entry path (direct call, tail,
 * dispatch, alias), so a subset can be soundly disabled for bisection. */
int rtl_aot_node_denied(uint32 pc24) {
    ensure_interp_file_targets_loaded();
    if (!s_interp_file_count) return 0;
    uint32_t key = (uint32_t)pc24 & 0xFFFFFFu;
    return bsearch(&key, s_interp_file_targets, s_interp_file_count,
                   sizeof key, interp_file_target_cmp) != NULL;
}

/* ── Always-on LLE resume-PC ring ──────────────────────────────────────
 * There is ONE resume PC (s_lle_resume_pc24) and one pending unwind PC
 * (s_lle_unwind_pc24), and more than a dozen sites that write them. When a
 * poll deep inside a routine yields, the PC it records can be overwritten by
 * a later yield on the way out (the scheduler's own WaitForNMI, say), and the
 * guest then resumes somewhere that never finishes the abandoned routine --
 * anything that routine held behind a PHP is lost. Telling "the inner PC was
 * never recorded" from "it was recorded and then clobbered" needs the history
 * of every assignment, old -> new, with the site that made it.
 *
 * Every write goes through lle_resume_set()/lle_unwind_arm() and lands here,
 * continuously, in every build: a late observer reads it backward (debug
 * server `resume_ring`, or the interp dump at a halt/trap) instead of
 * deciding before the run which assignments to print. */
#define INTERP_RESUME_RING_LEN 1024
static InterpResumeEvent g_resume_ring[INTERP_RESUME_RING_LEN];
static uint64_t g_resume_ring_n = 0;

static const char *const k_resume_site_names[INTERP_RESUME_SITE_COUNT] = {
    [INTERP_RESUME_SITE_IRQ_PENDING]     = "irq_pending",
    [INTERP_RESUME_SITE_DEADLINE]        = "deadline",
    [INTERP_RESUME_SITE_D9_IRQ]          = "d9_irq",
    [INTERP_RESUME_SITE_D9_DEADLINE]     = "d9_deadline",
    [INTERP_RESUME_SITE_QUIESCENT]       = "quiescent",
    [INTERP_RESUME_SITE_STABLE_POLL]     = "stable_poll",
    [INTERP_RESUME_SITE_JOYPAD_WAIT]     = "joypad_wait",
    [INTERP_RESUME_SITE_NESTED_HANDOFF]  = "nested_handoff",
    [INTERP_RESUME_SITE_YIELD_FLAG]      = "yield_flag",
    [INTERP_RESUME_SITE_WAI]             = "wai",
    [INTERP_RESUME_SITE_DEADLINE_UNWIND] = "deadline_unwind",
    [INTERP_RESUME_SITE_YIELD_UNWIND]    = "yield_unwind",
    [INTERP_RESUME_SITE_YIELD_PRIMITIVE] = "yield_primitive",
    [INTERP_RESUME_SITE_STEP_CAP]        = "step_cap",
    [INTERP_RESUME_SITE_EXTERNAL]        = "external",
    [INTERP_RESUME_SITE_ROLLBACK]        = "rollback",
};
static const char *const k_resume_kind_names[] = {
    "set", "unwind_arm", "unwind_consume", "restore",
};

const char *interp_bridge_resume_site_name(int site) {
    return (site >= 0 && site < INTERP_RESUME_SITE_COUNT &&
            k_resume_site_names[site]) ? k_resume_site_names[site] : "?";
}
const char *interp_bridge_resume_kind_name(int kind) {
    return (kind >= 0 &&
            kind < (int)(sizeof k_resume_kind_names / sizeof *k_resume_kind_names))
               ? k_resume_kind_names[kind] : "?";
}

static void resume_ring_note(int site, int kind, uint32_t old_pc24,
                             uint32_t new_pc24, uint16_t sp) {
    extern int snes_frame_counter;
    InterpResumeEvent *e =
        &g_resume_ring[g_resume_ring_n++ & (INTERP_RESUME_RING_LEN - 1)];
    e->old_pc24 = old_pc24 & 0xFFFFFFu;
    e->new_pc24 = new_pc24 & 0xFFFFFFu;
    e->frame = snes_frame_counter;
    e->sp = sp;
    e->site = (uint8_t)site;
    e->kind = (uint8_t)kind;
    e->bridge_depth = (int8_t)s_interp_bridge_depth;
    e->sched_depth = (int8_t)s_lle_sched_depth;
}

uint64_t interp_bridge_resume_total(void) { return g_resume_ring_n; }
int interp_bridge_resume_capacity(void) { return INTERP_RESUME_RING_LEN; }
int interp_bridge_resume_get(uint64_t seq, InterpResumeEvent *out) {
    if (!out || seq >= g_resume_ring_n ||
        g_resume_ring_n - seq > INTERP_RESUME_RING_LEN)
        return 0;
    *out = g_resume_ring[seq & (INTERP_RESUME_RING_LEN - 1)];
    return 1;
}

void interp_bridge_dump_resume_ring(int n, FILE *out) {
    if (!out) out = stderr;
    const uint64_t have = g_resume_ring_n < INTERP_RESUME_RING_LEN
                              ? g_resume_ring_n : INTERP_RESUME_RING_LEN;
    if (n <= 0 || (uint64_t)n > have) n = (int)have;
    fprintf(out, "[interp_resume] last %d resume-PC writes (of %llu total):\n",
            n, (unsigned long long)g_resume_ring_n);
    for (uint64_t seq = g_resume_ring_n - (uint64_t)n; seq < g_resume_ring_n; seq++) {
        const InterpResumeEvent *e =
            &g_resume_ring[seq & (INTERP_RESUME_RING_LEN - 1)];
        fprintf(out, "  f%-6d %-15s %-14s $%06X -> $%06X sp=%04X depth=%d sched=%d\n",
                e->frame, interp_bridge_resume_site_name(e->site),
                interp_bridge_resume_kind_name(e->kind),
                (unsigned)e->old_pc24, (unsigned)e->new_pc24, (unsigned)e->sp,
                (int)e->bridge_depth, (int)e->sched_depth);
    }
}

/* Publish the PC the owning scheduler resumes at. */
static void lle_resume_set(uint32_t pc24, int site, uint16_t sp) {
    resume_ring_note(site, INTERP_RESUME_KIND_SET, s_lle_resume_pc24, pc24, sp);
    s_lle_resume_pc24 = pc24;
}

/* Arm a yield unwind that an outer frame consumes (resumes at pc24). */
static void lle_unwind_arm(uint32_t pc24, int owner_depth, int is_deadline,
                           int site, uint16_t sp) {
    resume_ring_note(site, INTERP_RESUME_KIND_UNWIND_ARM,
                     s_lle_unwind_active ? s_lle_unwind_pc24 : 0, pc24, sp);
    s_lle_unwind_active = 1;
    s_lle_unwind_pc24 = pc24 & 0xFFFFFFu;
    s_lle_unwind_owner_depth = owner_depth;
    s_lle_unwind_is_deadline = is_deadline;
}

/* A deadline unwind reached a bridge frame (a bounce site or an hle_func run
 * at an interpreted arrival). The scheduler frame publishes the suspended PC,
 * as does an outermost interrupt handler run with a deadline
 * (s_lle_irq_owner_depth), which leaves at its own deadline the same way.
 * Every other frame leaves the unwind armed, and returns, so it goes on
 * outward. */
static void lle_deadline_unwind_end(uint32_t yield_pc, int stop_on_rti, uint16_t sp) {
    if (!yield_pc &&
        !(stop_on_rti && s_lle_irq_owner_depth == s_interp_bridge_depth))
        return;
    lle_resume_set(s_lle_unwind_pc24, INTERP_RESUME_SITE_DEADLINE_UNWIND, sp);
    s_lle_unwind_active = 0;
    s_lle_unwind_owner_depth = 0;
    s_lle_unwind_is_deadline = 0;
}

int interp_bridge_in_lle_scheduler(void) { return s_lle_sched_depth > 0; }
/* A hardware wait can be reached inside an AOT body's nested fallback, not
 * just in the outer scheduler. Preserve the guest continuation and hand it
 * outward through the existing paired-call unwind until the host can run. */
static int bridge_cooperative_yield(CpuState *cpu, const Interp816 *in,
                                    uint32_t pc24, uint32_t yield_pc,
                                    int site) {
    if (yield_pc) {
        lle_resume_set(pc24, site, in->sp);
    } else {
        lle_unwind_arm(pc24, s_interp_bridge_depth - 1, 0, site, in->sp);
    }
    sync_interp_to_cpu(in, cpu);
    bridge_apu_flush(cpu);
    return 1;
}
uint32 interp_bridge_lle_resume_pc(void) { return s_lle_resume_pc24; }
int interp_bridge_lle_unwind_pending(void) { return s_lle_unwind_active; }
void interp_bridge_set_lle_resume_pc(uint32_t pc) {
    lle_resume_set(pc, INTERP_RESUME_SITE_EXTERNAL, 0);
}

/* ── rollback state (see interp_bridge.h) ─────────────────────────────── */

/* Interrupt poll timing (interp_bridge.h, interp_bridge_irq_poll_sampled).
 * The 65816 samples IRQ/NMI at the start of each instruction's last cycle.
 * CLI, SEI, REP, SEP and PLP change I in that last cycle, so their poll sees
 * the I from before them: after CLI a pending IRQ waits for one more
 * instruction, and after SEI one pending at its poll is still taken. RTI
 * restores P before its last cycle and every other instruction leaves I
 * alone: their poll sees the live I. The record is stamped with cpu->cycles
 * at the end of the instruction that made it, so it applies only at the
 * boundary right after that instruction: any later instruction or interrupt
 * entry moves the counter on. state: 0 none, 1 the poll saw I clear, 2 set. */
static uint64_t s_irq_poll_cycles;
static uint8_t  s_irq_poll_state;

void interp_bridge_irq_poll_sampled(CpuState *cpu, uint8 i) {
    s_irq_poll_cycles = cpu->cycles;
    s_irq_poll_state = i ? 2u : 1u;
}

static uint8_t irq_poll_i(const CpuState *cpu, uint8_t live_i) {
    if (s_irq_poll_state && s_irq_poll_cycles == cpu->cycles)
        return s_irq_poll_state == 2u;
    return live_i;
}

uint8 interp_bridge_irq_poll_i(const CpuState *cpu) {
    return irq_poll_i(cpu, cpu->_flag_I);
}

void interp_bridge_irq_poll_reset(void) { s_irq_poll_state = 0; }

/* The instructions that write I in their last cycle (bsnes: CLI/SEI are
 * instructionClearFlag/SetFlag, REP/SEP instructionResetP/SetP, PLP
 * instructionPullP; each polls with its `L` before the write). */
static int irq_poll_sees_old_i(uint8_t op) {
    return op == 0x58 || op == 0x78 || op == 0xC2 || op == 0xE2 || op == 0x28;
}

typedef struct {
    uint32_t magic;
    uint64_t apu_pending_master;
    uint64_t write_epoch;
    uint64_t continuous_read_epoch;
    uint64_t dynamic_progress_epoch;
    uint64_t bus_master;
    unsigned bus_cycles;
    int      bus_timing_active;
    uint32_t lle_resume_pc24;
    int      lle_wai_yield;
    uint64_t lle_master_deadline;
    BridgeDynamicValue dynamic_values[64];
    /* The interrupt poll the last instruction made (irq_poll_i). */
    uint64_t irq_poll_cycles;
    uint32_t irq_poll_state;
} InterpBridgeRbState;

#define INTERP_BRIDGE_RB_MAGIC 0x49425253u /* 'IBRS' */
_Static_assert(sizeof(InterpBridgeRbState) <= INTERP_BRIDGE_STATE_CAPACITY,
               "increase the public bridge state capacity");

bool interp_bridge_rb_state_valid(const void *in, size_t size) {
    if (!in || size != sizeof(InterpBridgeRbState)) return false;
    InterpBridgeRbState state;
    memcpy(&state, in, sizeof state);
    if (state.magic != INTERP_BRIDGE_RB_MAGIC ||
        state.apu_pending_master > UINT32_MAX ||
        state.bus_cycles > UINT16_MAX ||
        (state.bus_timing_active != 0 && state.bus_timing_active != 1) ||
        (state.lle_wai_yield != 0 && state.lle_wai_yield != 1) ||
        state.lle_resume_pc24 > 0xffffffu || state.irq_poll_state > 2) return false;
    for (unsigned i = 0; i < 64; ++i)
        if (state.dynamic_values[i].valid > 1 ||
            (state.dynamic_values[i].valid &&
             state.dynamic_values[i].address > 0xffffffu)) return false;
    return true;
}

size_t interp_bridge_rb_state_size(void) { return sizeof(InterpBridgeRbState); }

void interp_bridge_rb_state_save(void *out) {
    InterpBridgeRbState *s = (InterpBridgeRbState *)out;
    if (!s) return;
    memset(s, 0, sizeof(*s));
    s->magic                  = INTERP_BRIDGE_RB_MAGIC;
    s->apu_pending_master     = s_apu_pending_master;
    s->write_epoch            = g_interp_bridge_write_epoch;
    s->continuous_read_epoch  = s_interp_continuous_read_epoch;
    s->dynamic_progress_epoch = s_interp_dynamic_progress_epoch;
    s->bus_master             = s_interp_bus_master;
    s->bus_cycles             = s_interp_bus_cycles;
    s->bus_timing_active      = s_interp_bus_timing_active;
    s->lle_resume_pc24        = s_lle_resume_pc24;
    s->lle_wai_yield          = s_lle_wai_yield;
    s->lle_master_deadline    = s_lle_master_deadline;
    s->irq_poll_cycles        = s_irq_poll_cycles;
    s->irq_poll_state         = s_irq_poll_state;
    memcpy(s->dynamic_values, s_bridge_dynamic_values,
           sizeof(s->dynamic_values));
}

void interp_bridge_rb_state_load(const void *in) {
    const InterpBridgeRbState *s = (const InterpBridgeRbState *)in;
    if (!s || s->magic != INTERP_BRIDGE_RB_MAGIC)
        return;
    s_apu_pending_master          = s->apu_pending_master;
    g_interp_bridge_write_epoch   = s->write_epoch;
    s_interp_continuous_read_epoch = s->continuous_read_epoch;
    s_interp_dynamic_progress_epoch = s->dynamic_progress_epoch;
    s_interp_bus_master           = s->bus_master;
    s_interp_bus_cycles           = s->bus_cycles;
    s_interp_bus_timing_active    = s->bus_timing_active;
    /* Rollback loads can run many times a frame under netplay; only a load
     * that actually moves the resume PC is worth a slot. */
    if (s->lle_resume_pc24 != s_lle_resume_pc24)
        resume_ring_note(INTERP_RESUME_SITE_ROLLBACK, INTERP_RESUME_KIND_RESTORE,
                         s_lle_resume_pc24, s->lle_resume_pc24, 0);
    s_lle_resume_pc24             = s->lle_resume_pc24;
    s_lle_wai_yield               = s->lle_wai_yield;
    s_lle_master_deadline         = s->lle_master_deadline;
    s_lle_event_deadline          = 0; /* host-side: the master deadline counts */
    s_irq_poll_cycles             = s->irq_poll_cycles;
    s_irq_poll_state              = (uint8_t)s->irq_poll_state;
    s_aot_resume_n                = 0; /* host-side frames; the restored guest may not have them */
    memcpy(s_bridge_dynamic_values, s->dynamic_values,
           sizeof(s_bridge_dynamic_values));    snes_timing_horizon_invalidate();   /* the clock and beam came back too */
}

int interp_bridge_lle_took_wai(void) {
    const int v = s_lle_wai_yield;
    s_lle_wai_yield = 0;
    return v;
}
/* The last yield was a quiescent read-only spin (stable CPU/memory state)
 * rather than a WAI. Whole-program LLE games that block on NMI by polling
 * $4210 (Star Ocean's $00:F6F5 wait) yield this way; the frame driver needs
 * to distinguish it from IRQ/deadline returns so it can deliver the vblank
 * NMI to a blocked game the same way it does after a WAI. */
int interp_bridge_lle_took_quiescent(void) {
    const int v = s_lle_quiescent_yield;
    s_lle_quiescent_yield = 0;
    return v;
}
void interp_bridge_set_master_deadline(uint64_t master_clock) {
    s_lle_master_deadline = master_clock;
    s_lle_event_deadline = 0;
}
void interp_bridge_set_event_deadline(uint64_t master_clock) {
    s_lle_event_deadline = master_clock;
}
void interp_bridge_set_irq_deadline(uint64_t (*next_latch)(void)) {
    s_irq_next_latch = next_latch;
    s_aot_boundary_marked = 0;
    snes_timing_horizon_invalidate();
}

/* H/V IRQ deadline (interp_bridge.h). Only the poll that directly follows a
 * region-paced instruction boundary takes it: there master_cycles is the
 * exact clock of that boundary. The bridge's own boundary call after a paired
 * bounce is followed by interpreted opcodes, which charge clocks before any
 * compiled poll, so its mark never matches.
 *
 * 1 = taken, 0 = not, IRQ_DEADLINE_AT_LATCH = taken once the clock reaches
 * the host's next latch (irq_latch_reached). That last test may call the
 * host, so the deadline poll makes it last and out of line, and its own
 * common path saves no registers. */
enum { IRQ_DEADLINE_AT_LATCH = 2 };
static int irq_deadline_hit(const CpuState *cpu) {
    if (!s_irq_next_latch)
        return 0;
    const int at_boundary = s_aot_boundary_marked &&
                            cpu->master_cycles == s_aot_boundary_master;
    s_aot_boundary_marked = 0;
    if (s_irq_hold) {
        if (cpu->master_cycles == s_irq_hold_master)
            return 0;
        s_irq_hold = 0;
    }
    if (!at_boundary || !g_snes || irq_poll_i(cpu, cpu->_flag_I))
        return 0;
    if (g_snes->inIrq)
        return 1;
    return IRQ_DEADLINE_AT_LATCH;
}
static inline int irq_latch_reached(const CpuState *cpu, uint64_t latch) {
    return latch != 0 && cpu->master_cycles >= latch;
}

/* Compiled resume (generate --aot-resume; SNESRECOMP_AOT_RESUME=0
 * at run time turns it off). A deadline unwinds every compiled frame of the
 * bounce it hits, and the scheduler used to interpret the rest of each: the
 * suspended routine and, after its RTS, its callers, until the next call
 * bounced. Instead the unwind records each abandoned frame (innermost last):
 * the S at which it continues and its own entry S and return contract. When
 * the scheduler's run reaches a record's S -- at once for the innermost, after
 * the callee's return for the others -- it re-enters that frame in compiled
 * code at the instruction it is at (cpu_dispatch_resume_paired), and the
 * frame's RTS/RTL host-returns to the scheduler as a bounced call's does.
 * Compiled code charges and checks the deadline per instruction exactly as the
 * interpreter does (region-paced code), so which tier runs an instruction does not
 * change the run. Records whose frame is gone (S above them) are dropped. */
typedef struct AotResumeRec {
    uint32_t pc;      /* the instruction to resume at; 0 = wherever the return lands */
    uint16_t s;       /* S at which the frame continues */
    uint16_t entry_s; /* the frame's entry S: its return frame is at entry_s + 1 */
    uint8_t hrv;      /* its return contract: 2 = JSR frame, 3 = JSL frame */
    /* The variant the frame was running: its code after an instruction
     * follows from its own entry (a PLP restores the flags its entry pushed),
     * so another variant holding the same (pc, m, x) can continue differently.
     * NULL (unknown) does not resume. */
    RecompReturn (*fn)(CpuState *);
} AotResumeRec;
#define AOT_RESUME_RECS 64
static AotResumeRec s_aot_resume[AOT_RESUME_RECS];
static int s_aot_resume_n;
/* One instruction handed back by this guest call chain, or all ones. */
static uint32_t s_aot_resume_skip = 0xFFFFFFFFu;

/* Live host progress, never part of a suspended guest's call-control state. */
static uint64_t s_native_host_resume_epoch;

void interp_bridge_with_host_context(CpuState *cpu, void (*host)(void *), void *argument) {
    /* Pending guest time is shared with the host/NMI/other tasks, unlike the
     * suspended fiber's call-control metadata. Settle it, never snapshot it. */
    bridge_apu_flush(cpu);
    const int depth=s_interp_bridge_depth, sched_depth=s_lle_sched_depth;
    const int irq_owner_depth=s_lle_irq_owner_depth;
    const int bounce_depth=s_interp_bounce_owner_depth, bounce_base=s_interp_bounce_recomp_base;
    const uint16_t owner_s=s_interp_owner_exit_s, flag_addr=s_sched_yield_flag_addr;
    const int owner_valid=s_interp_owner_exit_valid, owner_sched=s_interp_owner_is_scheduler;
    const uint32_t yield_pc=s_sched_yield_pc, unwind_pc=s_lle_unwind_pc24;
    const uint8_t flag_value=s_sched_yield_flag_value;
    const int unwind_active=s_lle_unwind_active, unwind_depth=s_lle_unwind_owner_depth;
    const int unwind_deadline=s_lle_unwind_is_deadline, next_deadline=s_lle_next_unwind_is_deadline;
    const int resume_n=s_aot_resume_n, apu_driving=g_interp_apu_driving;
    const uint32_t resume_skip=s_aot_resume_skip;
    const uint32_t wlog_pc=g_interp_wlog_pc24, redirect_pc=s_pre_opcode_redirect_pc24;
    const int redirect_valid=s_pre_opcode_redirect_valid, redirect_return=s_pre_opcode_redirect_is_return;
    AotResumeRec resumes[AOT_RESUME_RECS];
    memcpy(resumes,s_aot_resume,sizeof resumes);
    interp_bridge_guest_scope_unwind();
    s_aot_resume_skip=0xFFFFFFFFu;
    g_interp_apu_driving=0;
    s_pre_opcode_redirect_valid=s_pre_opcode_redirect_is_return=0;
    cpu_with_host_context(cpu,host,argument);
    if (!interp_bridge_guest_scope_idle()) {
        fprintf(stderr,"[interp_bridge] host context returned with an unfinished guest bridge\n");
        abort();
    }
    s_interp_bridge_depth=depth; s_lle_sched_depth=sched_depth;
    s_lle_irq_owner_depth=irq_owner_depth;
    s_interp_bounce_owner_depth=bounce_depth; s_interp_bounce_recomp_base=bounce_base;
    s_interp_owner_exit_s=owner_s; s_interp_owner_exit_valid=owner_valid;
    s_interp_owner_is_scheduler=owner_sched;
    s_sched_yield_pc=yield_pc; s_sched_yield_flag_addr=flag_addr; s_sched_yield_flag_value=flag_value;
    s_lle_unwind_active=unwind_active; s_lle_unwind_pc24=unwind_pc;
    s_lle_unwind_owner_depth=unwind_depth; s_lle_unwind_is_deadline=unwind_deadline;
    s_lle_next_unwind_is_deadline=next_deadline;
    memcpy(s_aot_resume,resumes,sizeof resumes); s_aot_resume_n=resume_n;
    s_aot_resume_skip=resume_skip;
    g_interp_apu_driving=apu_driving; g_interp_wlog_pc24=wlog_pc;
    s_pre_opcode_redirect_pc24=redirect_pc; s_pre_opcode_redirect_valid=redirect_valid;
    s_pre_opcode_redirect_is_return=redirect_return;
    ++s_native_host_resume_epoch;
}

static int lle_yield_bounce_enabled(void);
static int aot_resume_on(void) {
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("SNESRECOMP_AOT_RESUME");
        const char *t = getenv("SNESRECOMP_LLE_INTERP_TARGET_FILE");
        /* Off with the interpreter levers too: a run that keeps compiled entries
         * interpreted (bounce off, a target list) must not reach them mid-way. */
        on = !(e && e[0] == '0') && !(t && t[0]);
    }
    return on && cpu_aot_resume_count() && lle_yield_bounce_enabled();
}

/* At an unwind from compiled code: record the frames of this bounce,
 * from the one that yielded (just popped, its slot is the stack top) out to
 * the bounce root. A frame that is not paired (dispatch ABI) ends the chain:
 * where its return lands is not known. */
static void aot_resume_push(const AotResumeRec *chain, int k);
static void aot_resume_walk(int slot, uint32_t pc, uint16_t at_s,
                            AotResumeRec *chain, int k) {
    const int base = s_interp_bounce_recomp_base < 0 ? 0 : s_interp_bounce_recomp_base;
    int tail;
    uint16_t entry_s;
    uint8_t hrv;
    while (k < AOT_RESUME_RECS && slot >= base &&
           cpu_entry_frame(slot, &entry_s, &hrv, &tail) && (hrv == 2 || hrv == 3)) {
        /* A frame whose RTS/RTL already ran (S above its entry: a return to
         * the interpreter owner) continues nowhere; its caller does. */
        if (at_s <= entry_s)
            chain[k++] = (AotResumeRec){ pc, at_s, entry_s, hrv, cpu_entry_frame_fn(slot) };
        /* A tail-entered frame shares its tail caller's guest frame, and the
         * tail caller has nothing left to run: skip to the frame that owns it. */
        while (tail && --slot >= base) {
            uint16_t e; uint8_t h;
            if (!cpu_entry_frame(slot, &e, &h, &tail)) { slot = base - 1; break; }
        }
        slot--;
        /* A caller's continuation is pending until the child actually
         * returns. JSR describes the pushed frame, not the eventual pop:
         * PHK; JSR; JML may legitimately finish with RTL. Keep the child's
         * entry as a lower bound, then bind the actual return PC and S. */
        at_s = entry_s;
        pc = 0;
    }
    aot_resume_push(chain, k);
}

static void aot_resume_capture(const CpuState *cpu, uint32_t pc24) {
    if (!aot_resume_on() || !cpu) return;
    CpuTailcallContextSave tc;
    cpu_tailcall_context_save(&tc);
    if (tc.valid) return; /* a tail callee yielded before adopting its frame */
    AotResumeRec chain[AOT_RESUME_RECS];
    const int slot = g_recomp_yield_popped_top == g_recomp_stack_top
        ? g_recomp_stack_top : g_recomp_stack_top - 1;
    aot_resume_walk(slot, pc24 & 0xFFFFFFu, cpu->S, chain, 0);
}

/* A tail transfer out of a variant's CFG (interp_tier_dispatch_tail): the
 * target runs in the transferring frame, whose entry S and contract the call
 * site passes. Its slot may still be live (a switch-case call site) or popped
 * (a `return` call site); a live one has this entry S. */
static int s_aot_captured;
/* The instruction compiled code last handed back to the interpreter in place
 * (a tail transfer to its own PC), or all ones. */
static void aot_resume_note_handback(uint32_t target_pc24, uint32_t site_pc24) {
    if (aot_resume_on() && cpu_dispatch_pc_matches(target_pc24, site_pc24))
        s_aot_resume_skip = target_pc24 & 0xFFFFFFu;
}
static int aot_resume_take_handback(uint32_t pc24) {
    const int skip=s_aot_resume_skip!=0xFFFFFFFFu &&
        cpu_dispatch_pc_matches(s_aot_resume_skip,pc24);
    s_aot_resume_skip=0xFFFFFFFFu;
    return skip;
}
static void aot_resume_capture_tail(const CpuState *cpu, uint32_t pc24,
                                    uint16_t entry_s, uint8_t hrv) {
    if (!aot_resume_on() || !cpu) return;
    s_aot_captured = 1;
    AotResumeRec chain[AOT_RESUME_RECS];
    int slot = g_recomp_stack_top - 1;
    uint16_t e; uint8_t h; int t;
    if (slot >= 0 && cpu_entry_frame(slot, &e, &h, &t) && e == entry_s) {
        aot_resume_walk(slot, pc24 & 0xFFFFFFu, cpu->S, chain, 0);
        return;
    }
    if (hrv != 2 && hrv != 3) return;
    /* The transferring variant's slot is gone; keep it interpreted. Preserve
     * the current actual-pop boundary when walking its caller frames. */
    chain[0] = (AotResumeRec){ pc24 & 0xFFFFFFu, cpu->S, entry_s, hrv, NULL };
    aot_resume_walk(slot, 0, entry_s, chain, 1);
}

static void aot_resume_push(const AotResumeRec *chain, int k) {
    if (!k) return;
    while (s_aot_resume_n &&
           s_aot_resume[s_aot_resume_n - 1].entry_s <= chain[k - 1].entry_s)
        s_aot_resume_n--;
    for (int i = k - 1; i >= 0; i--) {
        if (s_aot_resume_n == AOT_RESUME_RECS) {
            memmove(s_aot_resume, s_aot_resume + 1, sizeof s_aot_resume[0] * (AOT_RESUME_RECS - 1));
            s_aot_resume_n--;
        }
        s_aot_resume[s_aot_resume_n++] = chain[i];
    }
}

/* Complete a pending caller using an executed RTS/RTL, rather than guessing
 * its pop width from the child's original entry contract. Internal returns
 * stay at or below the child's entry S and cannot bind this continuation. */
static void aot_resume_note_return(uint32_t pc24, uint16_t sp) {
    while (s_aot_resume_n && sp > s_aot_resume[s_aot_resume_n - 1].entry_s)
        --s_aot_resume_n;
    if (s_aot_resume_n) {
        AotResumeRec *r = &s_aot_resume[s_aot_resume_n - 1];
        if (!r->pc && sp > r->s) {
            r->pc = pc24 & 0xFFFFFFu;
            r->s = sp;
        }
    }
}

/* Where a resumed frame's return went: its return frame, still in memory at
 * entry_s + 1 after the RTS/RTL popped it (rewritten by an inline-argument
 * callee, as the RTS saw it). An RTL takes its bank from that frame; an RTS
 * keeps the program bank in effect when it ran, which is not the caller's when
 * the callee left it by JML (a hook that JMLs back into the other half of a
 * LoROM mirror, $01 <-> $81, and returns there: SlowROM vs FastROM). */
static uint32_t aot_resume_return_pc(CpuState *cpu, uint16_t entry_s, uint8_t hrv,
                                     uint32_t pc24);

/* A region-paced compiled instruction that stays compiled, at its start: the
 * host's per-instruction hook, as the interpreter calls it (a frame driver that
 * judges the last instruction before an interrupt needs every one), and
 * SNESRECOMP_CYC_WATCH's line with the start clock (the interpreter's
 * `start=`). The hook runs with g_interp_bridge_pc_hook_aot set, so a
 * coverage host can tell these calls from the interpreter's. The watch is
 * read on the first call (-1 = not yet, 0 = off, 1 = on); until it is known
 * to be off, calls take the cold path, which keeps the original order (the
 * hook, then the watch). The common call is then one test and the hook. */
static int s_cyc_watch = -1;
static unsigned long s_cyc_watch_lo, s_cyc_watch_hi;
static inline void cpu_aot_pc_hook(uint32_t pc24, const CpuState *cpu) {
    g_interp_bridge_pc_hook_aot = 1;
    g_interp_bridge_pc_hook(pc24, cpu->m_flag ? 1 : 0, cpu->x_flag ? 1 : 0);
    g_interp_bridge_pc_hook_aot = 0;
}
SNESRECOMP_COLD static void cpu_aot_insn_begin_watch(const CpuState *cpu, uint32_t pc24) {
    if (g_interp_bridge_pc_hook) cpu_aot_pc_hook(pc24, cpu);
    if (s_cyc_watch < 0) {
        const char *e = getenv("SNESRECOMP_CYC_WATCH");
        s_cyc_watch = (e && e[0] &&
                       sscanf(e, "%lx-%lx", &s_cyc_watch_lo, &s_cyc_watch_hi) == 2) ? 1 : 0;
    }
    if (!s_cyc_watch || pc24 < s_cyc_watch_lo || pc24 > s_cyc_watch_hi) return;
    extern int snes_frame_counter;
    fprintf(stderr, "[acyc] f=%d pc=$%06X start=%llu\n", snes_frame_counter,
            (unsigned)pc24, (unsigned long long)cpu->master_cycles);
}
/* Not inlined, like the deadline poll: one call per compiled instruction. */
SNESRECOMP_NOINLINE void cpu_aot_insn_begin(const CpuState *cpu, uint32_t pc16) {
    const uint32_t pc24 = ((uint32_t)cpu->PB << 16) | (pc16 & 0xFFFF);
    if (s_cyc_watch) {
        cpu_aot_insn_begin_watch(cpu, pc24);
        return;
    }
    if (g_interp_bridge_pc_hook) cpu_aot_pc_hook(pc24, cpu);
}

/* SNESRECOMP_DEADLINE_DIAG=1: report why the bound is not firing.
 *
 * Every generated block polls the deadline, so a host that arms one and still
 * hangs cannot tell whether the deadline was never reached or one of the two
 * depth guards is zero -- the guards are file-static and invisible from
 * outside. Rate-limited to a handful of lines. */
SNESRECOMP_COLD static void deadline_diag_suppressed(const CpuState *cpu) {
    static int diag_n = -1;
    if (diag_n < 0) diag_n = getenv("SNESRECOMP_DEADLINE_DIAG") ? 0 : 1000;
    if (diag_n < 8) {
        diag_n++;
        fprintf(stderr,
                "[deadline_diag] past deadline but suppressed: "
                "sched_depth=%d bounce_owner_depth=%d master=%llu "
                "deadline=%llu\n",
                s_lle_sched_depth, s_interp_bounce_owner_depth,
                (unsigned long long)cpu->master_cycles,
                (unsigned long long)s_lle_master_deadline);
    }
}

/* SNESRECOMP_DEADLINE_DIAG's lines for a deadline that fired: -1 = the
 * variable not read yet, then lines printed (1000 = off). */
static int s_deadline_fired_diag = -1;
SNESRECOMP_COLD static void deadline_diag_fired(const CpuState *cpu) {
    if (s_deadline_fired_diag < 0)
        s_deadline_fired_diag = getenv("SNESRECOMP_DEADLINE_DIAG") ? 0 : 1000;
    if (s_deadline_fired_diag < 4) {
        s_deadline_fired_diag++;
        fprintf(stderr, "[deadline_diag] FIRED master=%llu deadline=%llu "
                "sched=%d bounce=%d S=%04X X=%04X Y=%04X "
                "DB=%02X D=%04X PB=%02X m=%u x=%u\n",
                (unsigned long long)cpu->master_cycles,
                (unsigned long long)s_lle_master_deadline,
                s_lle_sched_depth, s_interp_bounce_owner_depth,
                (unsigned)cpu->S, (unsigned)cpu->X, (unsigned)cpu->Y,
                (unsigned)cpu->DB, (unsigned)cpu->D, (unsigned)cpu->PB,
                (unsigned)cpu->m_flag, (unsigned)cpu->x_flag);
    }
}

/* The poll took the deadline: the next unwind is a deadline's. Returns 1, the
 * poll's answer. It can run at every instruction of a run of one-instruction
 * slices, so the diagnostic stays out of line. */
static inline int deadline_fired(const CpuState *cpu) {
    s_lle_next_unwind_is_deadline = 1;
    if (s_deadline_fired_diag < 4)
        deadline_diag_fired(cpu);
    return 1;
}

/* The IRQ test once the host's next latch decides it and no cached answer
 * does: the host call, out of line and last. */
SNESRECOMP_NOINLINE static int deadline_irq_latch_poll(const CpuState *cpu) {
    return irq_latch_reached(cpu, bridge_irq_next_latch()) ? deadline_fired(cpu) : 0;
}

/* Not inlined into the generated code that polls it once per block. Its
 * common path makes no call: the diagnostics and the host's latch callback
 * are out of line, so it saves no registers. */
SNESRECOMP_NOINLINE int interp_bridge_lle_master_deadline_reached(const CpuState *cpu) {
    if (!cpu)
        return 0;
    const int past = s_lle_master_deadline != 0 &&
                     cpu->master_cycles >= s_lle_master_deadline;
    if (!((s_lle_sched_depth > 0 || s_lle_irq_owner_depth > 0) &&
          s_interp_bounce_owner_depth > 0)) {
        if (past)
            deadline_diag_suppressed(cpu);
        return 0;
    }
    if (past)
        return deadline_fired(cpu);
    const int irq = irq_deadline_hit(cpu);
    if (irq != IRQ_DEADLINE_AT_LATCH)
        return irq ? deadline_fired(cpu) : 0;
#if SNESRECOMP_TIMING_HORIZON
    uint64_t latch;
    if (bridge_irq_latch_cached(&latch))
        return irq_latch_reached(cpu, latch) ? deadline_fired(cpu) : 0;
#endif
    return deadline_irq_latch_poll(cpu);
}

RecompReturn interp_bridge_aot_rti(CpuState *cpu, uint32 popped_pc24) {
    if (s_interp_bridge_depth > 0 && s_interp_owner_is_scheduler) {
        /* The handler's frame is done, not suspended: nothing to resume later. */
        s_aot_captured = 1;
        return interp_bridge_lle_yield_unwind(cpu, popped_pc24 & 0xFFFFFFu);
    }
    return RECOMP_RETURN_NORMAL;
}

RecompReturn interp_bridge_lle_yield_unwind(CpuState *cpu, uint32 resume_pc24) {
    /* DIAGNOSTIC (SNESRECOMP_TRAP_YIELD=<lo>-<hi> hex pc24 range): print every
     * LLE yield unwind whose resume PC falls in the range, with the live guest
     * S and the function that yielded. A yield mid-body returns the unwind
     * sentinel, which every caller propagates as `return _r - 1` — so a yield
     * deep in a call chain makes each ancestor exit without its epilogue. This
     * names the originating block. Env-gated, zero cost when unset. */
    {
        static int s_ty_init = 0;
        static unsigned long s_ty_lo = 0, s_ty_hi = 0;
        if (!s_ty_init) {
            s_ty_init = 1;
            const char *e = getenv("SNESRECOMP_TRAP_YIELD");
            if (!e || sscanf(e, "%lx-%lx", &s_ty_lo, &s_ty_hi) != 2) {
                s_ty_lo = 1; s_ty_hi = 0;   /* empty range = disabled */
            }
        }
        if (s_ty_lo <= s_ty_hi &&
            (unsigned long)(resume_pc24 & 0xFFFFFFu) >= s_ty_lo &&
            (unsigned long)(resume_pc24 & 0xFFFFFFu) <= s_ty_hi) {
            extern int snes_frame_counter;
            extern const char *g_last_recomp_func;
            fprintf(stderr,
                "[trap-yield] f%d resume=$%06X S=$%04X func=%s deadline=%d depth=%d\n",
                snes_frame_counter, (unsigned)(resume_pc24 & 0xFFFFFFu),
                (unsigned)cpu->S,
                g_last_recomp_func ? g_last_recomp_func : "?",
                (int)s_lle_next_unwind_is_deadline,
                (int)s_interp_bounce_owner_depth);
            fflush(stderr);
        }
    }
    (void)cpu;
    /* A JMP-reached primitive (task-die / scheduler-dispatch) arrives via a
     * gen tail-call that armed a tailcall return context for a callee that
     * never takes it (the hle wrapper has no prologue). Swallow it here so
     * the NEXT emitted function entered (the next bounce) can't adopt a
     * stale _entry_s/_hrv. */
    /* Every unwind from compiled code to the scheduler: a deadline, or a
     * transfer the variant cannot follow (a branch out of its CFG). */
    if (!s_aot_captured) aot_resume_capture(cpu, resume_pc24);
    s_aot_captured = 0;
    cpu_take_tailcall_return_context(NULL, NULL);
    lle_unwind_arm(resume_pc24, s_interp_bounce_owner_depth,
                   s_lle_next_unwind_is_deadline,
                   INTERP_RESUME_SITE_YIELD_PRIMITIVE, cpu ? cpu->S : 0);
    s_lle_next_unwind_is_deadline = 0;
    return (RecompReturn)RECOMP_RETURN_LLE_UNWIND_BASE;
}

int interp_bridge_has_direct_paired_bounce(void) {
    if (s_interp_bounce_owner_depth <= 0)
        return 0;
    if (s_interp_bounce_recomp_base < 0 ||
        g_recomp_stack_top <= s_interp_bounce_recomp_base + 1)
        return 1;

    /* A generated root may reach its terminal return through one or more
     * architectural tail transfers. Those transfers add host frames, but
     * every callee inherits the root's _entry_s watermark; semantically they
     * are still the direct paired bounce owned by the active interpreter.
     *
     * A real nested JSR/JSL has a lower entry S and therefore fails this
     * test. Its rewritten return continues to use the compiled-ancestor
     * SKIP path, while a pure tail chain is handed back to the interpreter. */
    const int base = s_interp_bounce_recomp_base;
    const uint16_t root_entry_s = g_cpu_entry_s[base];
    for (int i = base + 1; i < g_recomp_stack_top; i++) {
        if (g_cpu_entry_s[i] != root_entry_s)
            return 0;
    }
    return 1;
}

int interp_bridge_return_targets_owner(uint16 ret_s, uint16 post_s) {
    if (s_interp_bounce_owner_depth <= 0 ||
        s_interp_bounce_recomp_base < 0 ||
        !s_interp_owner_exit_valid)
        return 0;

    const int base = s_interp_bounce_recomp_base;
    if (base >= g_recomp_stack_top)
        return 0;

    /* A generated child can manually discard enough guest-stack data that its
     * final RTS/RTL returns past the generated bounce root and into a caller
     * that is currently being interpreted. That caller has no entry in
     * g_cpu_entry_s[], so the ordinary compiled-ancestor lookup cannot name
     * it. The real continuation is the PC just popped by the return; the
     * caller uses this predicate to arm the existing LLE unwind sentinel and
     * hand that PC back to the owning interpreter.
     *
     * Require both boundaries:
     *   1. ret_s is shallower than the generated bounce root, proving that the
     *      popped frame is not owned by any frame in this bounce; and
     *   2. the return stays inside this interpreter, or consumes precisely
     *      its own entry frame. The latter completes a finite host call;
     *      its popped PC must not be interpreted as a compiled ancestor's
     *      continuation.
     *
     * The 65816 stack grows downward; a small positive unsigned delta means
     * "shallower", while zero/large deltas remain at or below the watermark. */
    const uint16 root_delta = (uint16)(ret_s - g_cpu_entry_s[base]);
    if (root_delta == 0 || root_delta >= 0x8000u)
        return 0;

    return !interp_owner_crossed(post_s) || ret_s == s_interp_owner_exit_s;
}

void interp_bridge_set_lle_bounce_exclusions(const uint32 *targets,
                                              size_t count) {
    if (count > sizeof(s_lle_bounce_exclusions) /
                    sizeof(s_lle_bounce_exclusions[0]))
        count = sizeof(s_lle_bounce_exclusions) /
                sizeof(s_lle_bounce_exclusions[0]);
    s_lle_bounce_exclusion_count = count;
    for (size_t i = 0; i < count; i++)
        s_lle_bounce_exclusions[i] = targets[i] & 0xFFFFFFu;
}

/* Yield-mode bounce switch. Env SNESRECOMP_LLE_BOUNCE overrides; the build
 * default comes from SNESRECOMP_LLE_BOUNCE_DEFAULT so an immature variant
 * can ship interpret-everything while its cfg is enriched (Rockman X JP:
 * its auto-discovered compiled bodies have never passed a fixes pass, and
 * the bounced-vs-interpreted differential splits wholesale at cp2 — bounce
 * stays off there until the tier-2 loop matures the cfg). Rich validated
 * cfgs default ON — compiled task bodies are the point. The env is also the
 * co-sim differential lever: bounced (=1) vs interpreted (=0) must be
 * guest-state bit-exact; any persistent split is a recompiler bug. */
#ifndef SNESRECOMP_LLE_BOUNCE_DEFAULT
#define SNESRECOMP_LLE_BOUNCE_DEFAULT 1
#endif
static int s_scheduler_aot_policy = -1;
void interp_bridge_set_scheduler_aot_policy(int enabled) {
    s_scheduler_aot_policy = enabled < 0 ? -1 : enabled != 0;
}
static int lle_yield_bounce_enabled(void) {
    if (s_scheduler_aot_policy >= 0) return s_scheduler_aot_policy;
    static int v = -1;
    if (v < 0) {
        const char *e = getenv("SNESRECOMP_LLE_BOUNCE");
        v = (e && e[0]) ? (e[0] != '0') : SNESRECOMP_LLE_BOUNCE_DEFAULT;
    }
    return v;
}

/* Target-scoped LLE differential: keep the rich scheduler/AOT bounce enabled
 * globally while forcing one suspect call through the byte interpreter.
 * Value is a hex PC24 (LoROM mirrors compare equal). */
static int lle_bounce_target_excluded(uint32_t target_pc24) {
    static int s_init;
    static uint32_t s_target = 0xFFFFFFFFu;
    if (!s_init) {
        const char *v = getenv("SNESRECOMP_LLE_INTERP_TARGET");
        if (v && *v)
            s_target = (uint32_t)strtoul(v, NULL, 16) & 0xFFFFFFu;
        ensure_interp_file_targets_loaded();
        s_init = 1;
    }
    if (s_target != 0xFFFFFFFFu &&
        (target_pc24 & 0x7FFFFFu) == (s_target & 0x7FFFFFu))
        return 1;
    for (size_t i = 0; i < s_lle_bounce_exclusion_count; i++) {
        if ((target_pc24 & 0x7FFFFFu) ==
            (s_lle_bounce_exclusions[i] & 0x7FFFFFu))
            return 1;
    }
    if (s_interp_file_count) {
        uint32_t key = target_pc24 & 0xFFFFFFu;
        if (bsearch(&key, s_interp_file_targets, s_interp_file_count,
                    sizeof key, interp_file_target_cmp))
            return 1;
    }
    return 0;
}

/* Safety cap: a coverage gap must never wedge the host in an unbounded loop.
 * A real self-contained routine is thousands–tens-of-thousands of steps; a
 * bail means the interpreted routine didn't terminate (an infinite loop —
 * e.g. a garbage indirect target from upstream-corrupted state, as the
 * $0FE8B7 / JMP ($0012)=$FFFF investigation showed). Default 2M is well clear
 * of any real routine while keeping a bail's freeze short; tunable via
 * SNESRECOMP_INTERP_STEP_CAP. (A proper fix detects the tight repeating-PC
 * loop and bails early — future work.) Native host suspension ends an
 * uninterrupted run: a resumed task receives a fresh budget, so this guard
 * cannot limit a correctly yielding coroutine's lifetime. */
static long interp_step_cap(void) {
    static long v = 0;
    if (v == 0) {
        /* SNESRECOMP_INTERP_STEP_CAP=N: max interpreter steps per uninterrupted run before it bails (default 2000000, minimum 1000). */
        const char *e = getenv("SNESRECOMP_INTERP_STEP_CAP");
        v = e ? atol(e) : 2000000L;
        if (v < 1000) v = 1000;
    }
    return v;
}

/* Opt-in diagnostic (SNESRECOMP_INTERP_TRACE=1): on a step-cap BAIL, dump the
 * entry path + the loop the interpreter was stuck in, so we can classify a
 * bail as hardware-wait spin vs wrong-target vs mis-decode. Off by default. */
typedef struct { uint32_t pc; uint8_t op; } ITraceEnt;
static int itrace_enabled(void) {
    static int v = -1;
    if (v < 0) v = getenv("SNESRECOMP_INTERP_TRACE") ? 1 : 0;
    return v;
}
static void itrace_dump(uint32_t entry, const ITraceEnt *head, int nhead,
                        const ITraceEnt *ring, long total) {
    fprintf(stderr, "[interp_trace] BAIL entry=$%06X total_steps=%ld\n",
            entry, total);
    fprintf(stderr, "[interp_trace] entry path:\n");
    for (int i = 0; i < nhead; i++)
        fprintf(stderr, "    [%d] $%06X op=$%02X\n", i, head[i].pc, head[i].op);
    /* Last 48 steps = the loop it is stuck in. */
    long start = total > 48 ? total - 48 : 0;
    fprintf(stderr, "[interp_trace] last %ld steps (the spin):\n", total - start);
    for (long i = start; i < total; i++) {
        const ITraceEnt *e = &ring[i & 255];
        fprintf(stderr, "    $%06X op=$%02X\n", e->pc, e->op);
    }
}

/* ── Always-on global interp step ring ─────────────────────────────────
 * The per-run head[]/ring[] above are stack locals — invisible to a
 * post-mortem or halt fired mid-run. This ring records EVERY interpreted
 * step (pc, op, sp, frame) continuously so a late observer can read the
 * interpreter's recent control flow backward (ring-buffer doctrine: no
 * arm-then-capture). 8192 entries ≈ several frames of pure-interp code. */
#define ITRACE_RECENT_LEN 8192
typedef struct { uint32_t pc; int32_t frame; uint16_t sp; uint8_t op; uint8_t pad; } ITraceRecentEnt;
static ITraceRecentEnt g_itrace_recent[ITRACE_RECENT_LEN];
static uint64_t g_itrace_recent_n = 0;

void interp_bridge_dump_recent_steps(int n, FILE *out) {
    if (!out) out = stderr;
    if (n <= 0 || (uint64_t)n > g_itrace_recent_n) n = (int)(g_itrace_recent_n < ITRACE_RECENT_LEN
                                                            ? g_itrace_recent_n : ITRACE_RECENT_LEN);
    if ((uint64_t)n > g_itrace_recent_n) n = (int)g_itrace_recent_n;
    fprintf(out, "[interp_recent] last %d interp steps (of %llu total):\n",
            n, (unsigned long long)g_itrace_recent_n);
    for (int i = n; i >= 1; i--) {
        const ITraceRecentEnt *e =
            &g_itrace_recent[(g_itrace_recent_n - (uint64_t)i) & (ITRACE_RECENT_LEN - 1)];
        fprintf(out, "  f%-6d $%06X op=%02X sp=%04X\n", e->frame, e->pc, e->op, e->sp);
    }
}

/* ── Always-on interpreter control-flow edge ring ──────────────────────
 * The step ring above answers "what ran last", which stops being useful the
 * moment the guest spins: 8192 steps of a two-instruction poll leave nothing
 * of the path that reached it, and a bail or halt reports only the spin.
 * This ring records control transfers instead -- a taken branch, a jump, a
 * call, a return, a BRK/COP vector, an interrupt or resume landing, a bounce
 * into compiled code, an entry into the bridge -- and folds a transfer that
 * repeats one of the last INTERP_EDGE_FOLD records into that record's count.
 * A spin costs one record per distinct transfer in its loop however long it
 * runs, so the arrival stays readable after the fact.
 *
 * Questions previously answered by arming a catch before the run (dump the
 * ring at the first / nth arrival at a PC; dump it when execution first
 * fetches from register or open-bus space) are queries over this ring: an
 * arrival is an edge whose to_pc24 is that PC. Debug-server `interp_edges`
 * filters it; halts and traps dump its tail.
 *
 * Detection is by discontinuity, so it needs no per-opcode hooks: each step
 * knows where the previous opcode would have fallen through to, and a PC
 * anywhere else is an edge from that opcode. */
#define INTERP_EDGE_RING_LEN 16384
#define INTERP_EDGE_FOLD 8
static InterpEdge g_interp_edges[INTERP_EDGE_RING_LEN];
static uint64_t g_interp_edges_n = 0;

/* 65816 instruction length at M=1/X=1; the eight accumulator immediates grow
 * by one when M=0 and the four index immediates when X=0. Generated from
 * recompiler/snes65816.py's opcode table. */
static const uint8_t k_interp_op_len[256] = {
    2, 2, 2, 2, 2, 2, 2, 2, 1, 2, 1, 1, 3, 3, 3, 4,  /* 0_ */
    2, 2, 2, 2, 2, 2, 2, 2, 1, 3, 1, 1, 3, 3, 3, 4,  /* 1_ */
    3, 2, 4, 2, 2, 2, 2, 2, 1, 2, 1, 1, 3, 3, 3, 4,  /* 2_ */
    2, 2, 2, 2, 2, 2, 2, 2, 1, 3, 1, 1, 3, 3, 3, 4,  /* 3_ */
    1, 2, 2, 2, 3, 2, 2, 2, 1, 2, 1, 1, 3, 3, 3, 4,  /* 4_ */
    2, 2, 2, 2, 3, 2, 2, 2, 1, 3, 1, 1, 4, 3, 3, 4,  /* 5_ */
    1, 2, 3, 2, 2, 2, 2, 2, 1, 2, 1, 1, 3, 3, 3, 4,  /* 6_ */
    2, 2, 2, 2, 2, 2, 2, 2, 1, 3, 1, 1, 3, 3, 3, 4,  /* 7_ */
    2, 2, 3, 2, 2, 2, 2, 2, 1, 2, 1, 1, 3, 3, 3, 4,  /* 8_ */
    2, 2, 2, 2, 2, 2, 2, 2, 1, 3, 1, 1, 3, 3, 3, 4,  /* 9_ */
    2, 2, 2, 2, 2, 2, 2, 2, 1, 2, 1, 1, 3, 3, 3, 4,  /* A_ */
    2, 2, 2, 2, 2, 2, 2, 2, 1, 3, 1, 1, 3, 3, 3, 4,  /* B_ */
    2, 2, 2, 2, 2, 2, 2, 2, 1, 2, 1, 1, 3, 3, 3, 4,  /* C_ */
    2, 2, 2, 2, 2, 2, 2, 2, 1, 3, 1, 1, 3, 3, 3, 4,  /* D_ */
    2, 2, 2, 2, 2, 2, 2, 2, 1, 2, 1, 1, 3, 3, 3, 4,  /* E_ */
    2, 2, 2, 2, 3, 2, 2, 2, 1, 3, 1, 1, 3, 3, 3, 4,  /* F_ */
};

static unsigned interp_op_len(uint8_t op, int mf, int xf) {
    unsigned len = k_interp_op_len[op];
    if (!mf && (op & 0x1F) == 0x09) len++;          /* ORA/AND/EOR/ADC/BIT/LDA/CMP/SBC #imm */
    if (!xf && (op == 0xA0 || op == 0xA2 || op == 0xC0 || op == 0xE0)) len++;
    return len;
}

/* Where an opcode that does not transfer control falls through to. Program
 * counter increments wrap within the bank on the 65816. */
static uint32_t interp_fallthrough_pc(uint32_t pc24, uint8_t op, int mf, int xf) {
    return (pc24 & 0xFF0000u) |
           (uint16_t)((uint16_t)pc24 + interp_op_len(op, mf, xf));
}

static uint8_t interp_edge_kind_for_op(uint8_t op) {
    switch (op) {
    case 0x10: case 0x30: case 0x50: case 0x70: case 0x90: case 0xB0:
    case 0xD0: case 0xF0: case 0x80: case 0x82: return INTERP_EDGE_BRANCH;
    case 0x4C: case 0x5C: case 0x6C: case 0x7C: case 0xDC: return INTERP_EDGE_JUMP;
    case 0x20: case 0x22: case 0xFC: return INTERP_EDGE_CALL;
    case 0x60: case 0x6B: case 0x40: return INTERP_EDGE_RETURN;
    case 0x00: case 0x02: return INTERP_EDGE_VECTOR;
    default: return INTERP_EDGE_EXTERNAL;
    }
}

static void interp_edge_note(uint32_t from_pc24, uint32_t to_pc24,
                             uint8_t kind, uint8_t op, uint16_t sp) {
    extern int snes_frame_counter;
    from_pc24 &= 0xFFFFFFu;
    to_pc24 &= 0xFFFFFFu;
    const uint64_t n = g_interp_edges_n;
    const uint64_t back = n < INTERP_EDGE_FOLD ? n : INTERP_EDGE_FOLD;
    for (uint64_t i = 1; i <= back; i++) {
        InterpEdge *e = &g_interp_edges[(n - i) & (INTERP_EDGE_RING_LEN - 1)];
        if (e->to_pc24 == to_pc24 && e->from_pc24 == from_pc24 &&
            e->kind == kind) {
            e->count++;
            e->last_frame = snes_frame_counter;
            return;
        }
    }
    InterpEdge *e = &g_interp_edges[n & (INTERP_EDGE_RING_LEN - 1)];
    e->from_pc24 = from_pc24;
    e->to_pc24 = to_pc24;
    e->first_frame = e->last_frame = snes_frame_counter;
    e->count = 1;
    e->sp = sp;
    e->kind = kind;
    e->op = op;
    g_interp_edges_n = n + 1;
}

uint64_t interp_bridge_edge_total(void) { return g_interp_edges_n; }
int interp_bridge_edge_capacity(void) { return INTERP_EDGE_RING_LEN; }
int interp_bridge_edge_get(uint64_t seq, InterpEdge *out) {
    if (!out || seq >= g_interp_edges_n ||
        g_interp_edges_n - seq > INTERP_EDGE_RING_LEN)
        return 0;
    *out = g_interp_edges[seq & (INTERP_EDGE_RING_LEN - 1)];
    return 1;
}

const char *interp_bridge_edge_kind_name(int kind) {
    static const char *const names[INTERP_EDGE_KIND_COUNT] = {
        "?", "branch", "jump", "call", "return", "vector", "external",
        "aot_call", "entry",
    };
    return (kind > 0 && kind < INTERP_EDGE_KIND_COUNT) ? names[kind] : "?";
}

void interp_bridge_dump_recent_edges(int n, FILE *out) {
    if (!out) out = stderr;
    const uint64_t have = g_interp_edges_n < INTERP_EDGE_RING_LEN
                              ? g_interp_edges_n : INTERP_EDGE_RING_LEN;
    if (n <= 0 || (uint64_t)n > have) n = (int)have;
    fprintf(out, "[interp_edges] last %d control transfers (of %llu recorded):\n",
            n, (unsigned long long)g_interp_edges_n);
    for (uint64_t seq = g_interp_edges_n - (uint64_t)n; seq < g_interp_edges_n; seq++) {
        const InterpEdge *e = &g_interp_edges[seq & (INTERP_EDGE_RING_LEN - 1)];
        fprintf(out, "  f%-6d..%-6d %-8s $%06X -> $%06X op=%02X sp=%04X x%u\n",
                e->first_frame, e->last_frame,
                interp_bridge_edge_kind_name(e->kind),
                (unsigned)e->from_pc24, (unsigned)e->to_pc24, e->op,
                (unsigned)e->sp, (unsigned)e->count);
    }
}

void interp_bridge_dump_recent(int n, FILE *out) {
    interp_bridge_dump_recent_steps(n, out);
    interp_bridge_dump_recent_edges(n / 4 > 0 ? n / 4 : n, out);
    interp_bridge_dump_resume_ring(64, out);
}

/* Install the ring dump as cpu_state.c's halt-path hook (explicit hook, not
 * a PE weak symbol — see cpu_state.c). Runs at image load.
 *
 * __attribute__((constructor)) is a GCC/Clang extension; MSVC rejects it
 * outright ("syntax error: missing ')' before '('"), which broke every target
 * that compiles this file. MSVC's equivalent is a function pointer placed in
 * the .CRT$XCU section, which the CRT walks before main(). */
static void itrace_install_dump_hook(void);
#if defined(_MSC_VER)
#  pragma section(".CRT$XCU", read)
__declspec(allocate(".CRT$XCU"))
/* External linkage: /include: below needs a symbol the linker can see,
 * and it stops the section pointer being discarded. */
void (*itrace_install_dump_hook_ctor)(void) = itrace_install_dump_hook;
#  if defined(_M_IX86)
#    pragma comment(linker, "/include:_itrace_install_dump_hook_ctor")
#  else
#    pragma comment(linker, "/include:itrace_install_dump_hook_ctor")
#  endif
static void itrace_install_dump_hook(void)
#else
__attribute__((constructor))
static void itrace_install_dump_hook(void)
#endif
{
    g_interp_recent_dump_hook = interp_bridge_dump_recent;
}

/* Tier-2 coverage table (definitions below, § gap manifest): shared by the
 * tier-down entries AND the in-bridge gap recorders in the core loop. */
enum { TIER2_KIND_DISPATCH = 0, TIER2_KIND_INDIRECT_GOTO = 1,
       TIER2_KIND_BANK_MISS = 2,
       /* In-bridge sightings (recorded as observations — they are observations,
        * not bounded runs): a JSR/JSL/JSR(abs,X) whose target has no compiled
        * variant for the live (m,x) (the interp runs it inline), and an
        * indirect JMP/JML landing with no compiled variant (JMP arrivals are
        * never bounced). Together these are the cfg-enrichment worklist for
        * minimal-cfg variants (Rockman X JP): tools/tier2_ingest.py folds
        * their targets into `func` directives, the next regen compiles them,
        * and the bridge then bounces instead of interpreting. */
       TIER2_KIND_CALL_GAP = 3, TIER2_KIND_GOTO_GAP = 4 };
static void tier2_record(uint32_t site, uint32_t target, uint8_t mx,
                         uint8_t kind, int clean);
static uint8_t tier2_entry_mx(const CpuState *cpu);

/* Core: interpret from entry_pc24 until an RTS/RTL leaves cpu->S strictly
 * above `s_exit` (the routine returned to its caller). `s_exit` is the FRAME
 * BASE to unwind to — for a tail-dispatch / PEA+JMP re-interpret it is the
 * enclosing function's _entry_s, NOT the current cpu->S (a PEA may have pushed
 * a return below entry, and the target's RTS-to-PEA must NOT end the bridge). */
/* yield_pc != 0 selects "cooperative-loop" mode: the interpreted routine is an
 * infinite loop (e.g. MMX's $8099 task scheduler) that never returns — it only
 * yields when it reaches yield_pc with the vblank flag at yield_flag_addr
 * cleared (0), i.e. it is about to block waiting for the next NMI. In this mode
 * the return-past-entry watermark exit is DISABLED, because such loops reset
 * their own stack (MMX: LDX #$02FF; TXS at $8099), which would otherwise trip
 * the is_ret watermark on the first task RTS. */
#ifdef SNESRECOMP_INTERP_PROFILE
/* Dev-only per-PC histogram of interpreted steps. Compiled ONLY when the
 * cosim toolchain passes -DSNESRECOMP_INTERP_PROFILE; production builds
 * (2.Beta / 1.Release) never define it, so they are byte-identical in
 * behavior. Dumps the top PCs to stderr at exit. */
#define PROFILE_HIST_CAP 65536
uint64_t g_interp_total_steps = 0;
typedef struct { uint32_t pc24; uint64_t n; double ms; } InterpHistEnt;
static InterpHistEnt s_interp_hist[PROFILE_HIST_CAP];
static long s_interp_prof_start = -1;
static long s_interp_prof_end = -1;
static long s_interp_ppu_start_frame = -1;   /* bracket for per-frame PPU split */
static void interp_hist_add(uint32_t pc24) {
    uint32_t h = (pc24 * 2654435761u) & (PROFILE_HIST_CAP - 1);
    for (unsigned i = 0; i < PROFILE_HIST_CAP; i++) {
        uint32_t idx = (h + i) & (PROFILE_HIST_CAP - 1);
        if (s_interp_hist[idx].pc24 == pc24) { s_interp_hist[idx].n++; return; }
        if (s_interp_hist[idx].pc24 == 0 && s_interp_hist[idx].n == 0) {
            s_interp_hist[idx].pc24 = pc24; s_interp_hist[idx].n = 1; return;
        }
    }
}
static void interp_hist_time(uint32_t pc24, double dms) {
    if (dms <= 0.0) return;
    uint32_t h = (pc24 * 2654435761u) & (PROFILE_HIST_CAP - 1);
    for (unsigned i = 0; i < PROFILE_HIST_CAP; i++) {
        uint32_t idx = (h + i) & (PROFILE_HIST_CAP - 1);
        if (s_interp_hist[idx].pc24 == pc24) { s_interp_hist[idx].ms += dms; return; }
        if (s_interp_hist[idx].pc24 == 0 && s_interp_hist[idx].n == 0) {
            s_interp_hist[idx].pc24 = pc24; s_interp_hist[idx].ms = dms; return;
        }
    }
}
static int _hist_cmp(const void *a, const void *b) {
    const double na = ((const InterpHistEnt *)a)->ms;
    const double nb = ((const InterpHistEnt *)b)->ms;
    return na < nb ? 1 : (na > nb ? -1 : 0);
}
static void interp_hist_dump(void) {
    unsigned count = 0;
    for (unsigned i = 0; i < PROFILE_HIST_CAP; i++)
        if (s_interp_hist[i].n) count++;
    fprintf(stderr, "\n[interp_profile] %u distinct PCs, top 60 by host-ms (n = steps):\n", count);
    qsort(s_interp_hist, PROFILE_HIST_CAP, sizeof s_interp_hist[0], _hist_cmp);
    double total_ms = 0.0;
    uint64_t total = 0;
    for (unsigned i = 0; i < PROFILE_HIST_CAP; i++) { total += s_interp_hist[i].n; total_ms += s_interp_hist[i].ms; }
    for (unsigned i = 0; i < 60 && i < PROFILE_HIST_CAP && s_interp_hist[i].n; i++)
        fprintf(stderr, "  $%06X  %10.1f ms  %12llu  (%5.2f%% ms)\n",
                (unsigned)s_interp_hist[i].pc24,
                s_interp_hist[i].ms,
                (unsigned long long)s_interp_hist[i].n,
                total_ms > 0.0 ? 100.0 * s_interp_hist[i].ms / total_ms : 0.0);
    extern int snes_frame_counter;
    extern void ppu_sec_read(double*, double*, double*, double*, double*, double*);
    double ev = 0, ln = 0, bg = 0, sp = 0, cp = 0, hd = 0;
    ppu_sec_read(&ev, &ln, &bg, &sp, &cp, &hd);
    long nframes = snes_frame_counter - s_interp_ppu_start_frame;
    if (nframes <= 0) nframes = 1;
    /* Per-bank LLE coverage: distinct PCs and steps per ROM bank. AOT'd
     * blocks are not interpreted, so they never appear here; complement
     * with the VFF/AOT logs when judging candidates. */
    unsigned bank_pcs[256] = {0};
    unsigned long long bank_steps[256] = {0};
    for (unsigned i = 0; i < PROFILE_HIST_CAP; i++)
        if (s_interp_hist[i].n) {
            unsigned b = (s_interp_hist[i].pc24 >> 16) & 0xff;
            bank_pcs[b]++;
            bank_steps[b] += s_interp_hist[i].n;
        }
    fprintf(stderr, "\n[coverage] per-bank LLE (distinct PCs / steps):\n");
    for (unsigned b = 0; b < 256; b++)
        if (bank_pcs[b])
            fprintf(stderr, "  $%02X  %5u PCs  %12llu steps\n", b, bank_pcs[b],
                    (unsigned long long)bank_steps[b]);
    fprintf(stderr,
        "\n[ppu_split] frames=%ld facade=%.1fms => phases per frame:\n",
        nframes, (ln + hd) / nframes);
    fprintf(stderr,
        "  eval(sprites-oam) %8.3f ms/f  %6.1f%%\n"
        "  bg(main+sub)      %8.3f ms/f  %6.1f%%   <- BG1/BG2/BG3 tile blit\n"
        "  sprites(draw)     %8.3f ms/f  %6.1f%%\n"
        "  compose/colormath %8.3f ms/f  %6.1f%%   <- window+color math mix\n"
        "  hdma              %8.3f ms/f  %6.1f%%\n",
        ev / nframes, ev / (ln + hd) * 100.0,
        bg / nframes, bg / (ln + hd) * 100.0,
        sp / nframes, sp / (ln + hd) * 100.0,
        cp / nframes, cp / (ln + hd) * 100.0,
        hd / nframes, hd / (ln + hd) * 100.0);
}
static void interp_hist_init(void) {
    static int _done = 0;
    if (!_done) {
        _done = 1;
        /* SNESRECOMP_INTERP_PROFILE_START=<frame>: first frame counted by the per-PC interpreter histogram (SNESRECOMP_INTERP_PROFILE builds); default all. */
        const char *s = getenv("SNESRECOMP_INTERP_PROFILE_START");
        /* SNESRECOMP_INTERP_PROFILE_END=<frame>: last frame counted by the per-PC interpreter histogram (SNESRECOMP_INTERP_PROFILE builds); default all. */
        const char *e = getenv("SNESRECOMP_INTERP_PROFILE_END");
        if (s && *s) s_interp_prof_start = strtol(s, NULL, 0);
        if (e && *e) s_interp_prof_end = strtol(e, NULL, 0);
        atexit(interp_hist_dump);
    }
}
#endif

static uint32_t aot_resume_return_pc(CpuState *cpu, uint16_t entry_s, uint8_t hrv,
                                     uint32_t pc24) {
    /* The stack is in bank $00's WRAM mirror: read the RAM itself, no bus cycle. */
    const uint8_t *st = cpu->ram;
    const uint16_t lo = st[(uint16_t)(entry_s + 1u) & 0x1FFFu];
    const uint16_t hi = st[(uint16_t)(entry_s + 2u) & 0x1FFFu];
    /* For a short hardware return PB is live. A resumed body may have
     * crossed banks since entry; its resume PC is not a return bank. Popped
     * dispatch continuations use their actual PC through the unwind path. */
    (void)pc24;
    const uint32_t bank = hrv == 3 ? st[(uint16_t)(entry_s + 3u) & 0x1FFFu] : cpu->PB;
    return (bank << 16) | (uint16_t)(((hi << 8) | lo) + 1u);
}

/* A declared wait must charge stalls at the same instruction boundaries as
 * its ordinary execution, even while I masks delivery of a latched IRQ. */
static uint64_t idle_beam_event(const Snes *snes) {
    uint64_t bound = snes_next_beam_stall(snes);
    uint64_t match;
    if ((snes->hIrqEnabled || snes->vIrqEnabled) &&
        snes_next_irq_master(snes, snes->beamMasterLast, &match) && match + 1u < bound)
        bound = match + 1u;
    return bound;
}

static int _interp_run_core(CpuState *cpu, uint32_t entry_pc24,
                                 uint16_t s_exit, uint32_t *out_landing,
                                 uint32_t *out_return_pc,
                                 uint32_t yield_pc, uint16_t yield_flag_addr,
                                 uint8_t yield_flag_value,
                                 int reset_cap_on_bounce,
                                 const uint32_t *stop_pcs, int n_stop,
                                 int stop_on_rti) {
    const int auto_quiescent = yield_pc == 0xFFFFFFFEu;
    const int compiled_resume = auto_quiescent && aot_resume_on();
    /* Local interpreter context → nesting (an AOT bounce that itself traps and
     * re-enters the bridge) gets its own frame; no shared mutable interp. */
    Interp816 in;
    memset(&in, 0, sizeof in);
    in.mem = cpu;
    in.read = bridge_bus_read;
    in.write = bridge_bus_write;
    in.read_word = bridge_bus_read_word;
    in.write_word = bridge_bus_write_word;
    in.idle = bridge_idle;
    in.brkHookEnabled = true;
    g_snes_dma_edge_hook = bridge_dma_edge;
    g_snes_hdma_edge_hook = bridge_hdma_edge;
    /* Read once: this runs on every bridge entry, and a getenv per entry
     * (ucrt's is slow) took half of Final Fantasy Mystic Quest's frame time. */
    static int s_wlog_state_sync = -1;
    if (s_wlog_state_sync < 0) s_wlog_state_sync = getenv("SNESRECOMP_WLOG_STATE") != NULL;
    const int wlog_state_sync = s_wlog_state_sync;

    sync_cpu_to_interp(cpu, &in);
    in.k  = (uint8)((entry_pc24 >> 16) & 0xFF);
    in.pc = (uint16)(entry_pc24 & 0xFFFF);

    /* Frame base: the routine has returned to its caller when an RTS/RTL pops
     * cpu->S strictly above this. */
    const uint16_t s_enter = s_exit;

    /* Focused bridge trace: SNESRECOMP_IBRWATCH="lo-hi" (hex pc24). When the
     * bridge entry_pc24 is in range, log every call/ret with sp + the AOT-bounce
     * return value, to localize a tail-dispatch over-pop step by step.
     * SNESRECOMP_IBRWATCH_FRAME optionally restricts it to one host frame. */
    int _ibrw = 0;
    {
        extern int snes_frame_counter;
        static int _iw_init = 0;
        static int _iw_has_range = 0;
        static unsigned long _iw_lo = 0, _iw_hi = 0;
        static long _iw_frame = -1;
        if (!_iw_init) { _iw_init = 1;
            const char *_e = getenv("SNESRECOMP_IBRWATCH");
            const char *_f = getenv("SNESRECOMP_IBRWATCH_FRAME");
            if (_e) _iw_has_range = sscanf(_e, "%lx-%lx", &_iw_lo, &_iw_hi) == 2;
            if (_f && *_f) _iw_frame = strtol(_f, NULL, 0);
        }
        if (_iw_has_range && (unsigned long)entry_pc24 >= _iw_lo &&
            (unsigned long)entry_pc24 <= _iw_hi &&
            (_iw_frame < 0 || snes_frame_counter == _iw_frame)) {
            _ibrw = 1;
            fprintf(stderr,
                    "[ibr] ENTER frame=%d pc=$%06X s_exit=$%04X cpu->S=$%04X\n",
                    snes_frame_counter, (unsigned)entry_pc24,
                    (unsigned)s_exit, (unsigned)cpu->S);
        }
    }

    const int trace = itrace_enabled();
    static int dtrace = -1;
    if (dtrace < 0)
        /* SNESRECOMP_INTERP_DTRACE (set): log every interpreted instruction that changes the direct page register ([interp_d] frame, pc, op, D, S). */
        dtrace = getenv("SNESRECOMP_INTERP_DTRACE") ? 1 : 0;
    ITraceEnt head[8], ring[256];
    long itn = 0;
    /* Edge-ring cursor: the opcode last executed by THIS frame and where it
     * falls through to. A nested frame keeps its own, so a bounce never
     * looks like a transfer in the frame that made it. */
    uint32_t edge_from = 0, edge_expect = entry_pc24 & 0xFFFFFFu;
    uint8_t edge_op = 0;
    interp_edge_note(0, entry_pc24, INTERP_EDGE_ENTRY, 0, (uint16_t)cpu->S);

    QuiescentState qring[64];
    memset(qring, 0, sizeof qring);
    /* What each step cost, parallel to qring, for replaying a declared idle
     * poll's cycle (interp_bridge_set_idle_poll). Recorded on every step, so
     * a poll declared while a run is live never replays a stale entry. Each
     * step records its slot with its ring entry: `step` is -1 until the
     * step's opcode has run, so a step that ran none here (a pre-opcode hook
     * redirect, a bounce into compiled code) leaves "no cost", never the cost
     * of the step that used the slot before. */
    IdleStepCost idle_cost[64];
    for (int k = 0; k < 64; k++) idle_cost[k].step = -1;
    /* The quiescent detector's candidates, bucketed by a hash of every field
     * both matchers compare (PC, registers, flags, widths, write epoch and
     * idle-live read epoch). The ordinary matcher still compares its full
     * continuous-read epoch; the idle matcher also compares volatile reads.
     * An entry
     * that matches has the same hash, so it is in now's bucket: qbucket[b]
     * has bit s set while ring slot s holds a state hashing to b, and
     * qslot_bucket[s] says which bucket that is (0xFF: slot still empty).
     * Every slot in the bucket is a candidate, not just the latest visit to
     * the PC -- a loop whose state at a PC alternates matches only an older
     * one -- and they are compared in full in ascending slot order, so the
     * entry chosen, and with it the repeat count, is the one the full
     * 64-entry scan chooses. A collision only costs a compare. */
    uint64_t qbucket[64];
    uint8_t qslot_bucket[64];
    memset(qbucket, 0, sizeof qbucket);
    memset(qslot_bucket, 0xFF, sizeof qslot_bucket);
    /* Stable-poll detector state: the architectural state at the last few
     * loop heads this frame branched back to (see the detector below). */
    typedef struct PollHeadState {
        uint32_t pc;
        uint16_t a, x, y, sp, dp;
        uint8_t db, c, z, v, n, i, d, mf, xf, e;
        uint64_t write_epoch;
        uint64_t volatile_read_epoch;
        long step;
    } PollHeadState;
    PollHeadState poll_heads[4];
    memset(poll_heads, 0, sizeof poll_heads);
    unsigned poll_head_next = 0;
    uint64_t idle_ff_retry = 0;   /* no fast-forward before this clock */

    const long step_cap = interp_step_cap();
    long steps = 0;
    uint64_t cap_host_resume_epoch = s_native_host_resume_epoch;
    uint64_t progress_write_epoch=g_interp_bridge_write_epoch;
    uint64_t progress_dynamic_epoch=s_interp_dynamic_progress_epoch;
    /* The pre-opcode poll-shape recognition below reads instruction bytes
     * only under an explicit cooperative scheduler, including its nested
     * fallbacks. Auto-quiescent schedulers use their own state-cycle detector.
     * SNESRECOMP_NO_POLLGATE=1 disables the shape recognizers for diagnostics.
     * The reads happen outside
     * the bus-timing window (s_interp_bus_timing_active), so they never
     * contributed to master_cycles. */
    static int s_poll_gate = -1;
    static int s_d9ff = -1;
    if (s_d9ff < 0) {
        /* SNESRECOMP_NO_D9FF=1: disable the interpreter fast path for the LDA $D9 / BEQ work-wait loop at $C0:84B2 (same timing, less dispatch). Default on. */
        const char *_e = getenv("SNESRECOMP_NO_D9FF");
        s_d9ff = (_e && _e[0] && _e[0] != '0') ? 0 : 1;
    }
    if (s_poll_gate < 0) {
        const char *_e = getenv("SNESRECOMP_NO_POLLGATE");
        s_poll_gate = (_e && _e[0] && _e[0] != '0') ? 0 : 1;
    }
    for (;; steps++) {
        /* A native scheduler can suspend this very C stack across frames.
         * Check resume progress before testing the limit, including a yield
         * on its last permitted opcode. Other tasks do not inherit its budget. */
        if (cap_host_resume_epoch != s_native_host_resume_epoch) {
            cap_host_resume_epoch = s_native_host_resume_epoch;
            steps = 0;
        }
        if (steps >= step_cap) break;
        RtlGuestScopeCheckpoint();
        const uint32_t pc_before = ((uint32_t)in.k << 16) | in.pc;
        /* Settle the DRAM refresh tax owed by clocks generated code charged
         * after its last per-block settlement: the interpreter settles after
         * each of its own opcodes, so without this the first interpreted step
         * after a compiled body samples the deadline and IRQs 40 master
         * clocks early per owed line. A no-op when the previous step was
         * interpreted. */
        snes_refresh_charge_unless_settled();
#ifdef SNESRECOMP_INTERP_PROFILE
        g_interp_total_steps++;
        interp_hist_init();
        if ((steps & 255u) == 0) {
            static int _it_on = -1;
            /* SNESRECOMP_INTERP_MS_PROF=1: add host milliseconds per sampled PC to the interpreter histogram (SNESRECOMP_INTERP_PROFILE builds). */
            if (_it_on < 0) { const char *_e = getenv("SNESRECOMP_INTERP_MS_PROF");
                              _it_on = (_e && _e[0] && _e[0] != '0') ? 1 : 0; }
            if (_it_on == 1) {
                static clock_t _it_last = 0;
                static uint32_t _it_pc = 0;
                clock_t _now = clock();
                if (_it_last) interp_hist_time(_it_pc,
                    1000.0 * (double)(_now - _it_last) / CLOCKS_PER_SEC);
                _it_last = _now;
                _it_pc = pc_before;
            }
        }
        if ((s_interp_prof_start < 0 || snes_frame_counter >= s_interp_prof_start) &&
            (s_interp_prof_end < 0 || snes_frame_counter <= s_interp_prof_end)) {
            if (s_interp_prof_start >= 0 && s_interp_ppu_start_frame < 0) {
                extern void ppu_sec_reset(void);
                s_interp_ppu_start_frame = snes_frame_counter;
                ppu_sec_reset();   /* PPU phase-ms split covers window only */
            }
            interp_hist_add(pc_before);
        }
#endif
        /* SNESRECOMP_INTERP_PCTRACE=N: print the PC every N steps. For the case
         * the bail-time trace cannot reach -- a run that never bails and never
         * returns, where the question is simply "where is it". */
        { static long pct = -1;
          if (pct < 0) { const char *e = getenv("SNESRECOMP_INTERP_PCTRACE");
                         pct = e ? atol(e) : 0; if (pct < 0) pct = 0;
                         s_interp_pctrace = pct != 0; }
          if (pct && (steps % pct) == 0)
            fprintf(stderr, "[pctrace] step=%ld pc=%06X op=%02X\n", steps,
                    (unsigned)pc_before, bridge_bus_read(cpu, pc_before)); }
        /* SNESRECOMP_AOTBLK="lo-hi" also logs each INTERPRETED instruction,
         * in cpu_trace_block's format with tier "I", so a mixed run is one
         * stream of (pc, master clock at instruction start) to diff against
         * an all-interpreted run or a reference emulator. */
        { static int ib_init; static long ib_lo = -1, ib_hi = -1;
          extern int snes_frame_counter;
          if (!ib_init) { ib_init = 1; const char *e = getenv("SNESRECOMP_AOTBLK");
                          if (e) sscanf(e, "%ld-%ld", &ib_lo, &ib_hi); }
          if (ib_lo >= 0 && snes_frame_counter >= ib_lo && snes_frame_counter <= ib_hi)
            fprintf(stderr, "[aotblk] f=%d pc=$%06X master=%llu I\n", snes_frame_counter,
                    (unsigned)pc_before, (unsigned long long)cpu->master_cycles); }
#if SNESRECOMP_TRACE
        /* Continuous observation, with no arm, pause or stepping requirement.
         * Match the register snapshot available for compiled block entries. */
        sync_interp_to_cpu(&in, cpu);
        cpu_trace_event(cpu, pc_before, CPU_TR_INTERP_INSN, 0, 0);
#endif
#if SNESRECOMP_REVERSE_DEBUG
        /* The reverse debugger must observe whichever execution tier owns the
         * next guest instruction. AOT blocks arrive through cpu_trace_block;
         * interpreted instructions arrive here. Synchronize the live bridge
         * registers so breakpoint-time TCP snapshots report the state the
         * interpreter will execute, then accept debugger register edits before
         * continuing. This is compiled out of production builds. */
        sync_interp_to_cpu(&in, cpu);
        debug_on_block_enter(pc_before, in.a, in.x, in.y);
        sync_cpu_to_interp(cpu, &in);
#endif
        /* IRQs are sampled between instructions.  An auto-quiescent whole-
         * program run must return to its owning scheduler as soon as either
         * the CPU H/V comparator or a coprocessor asserts IRQ; otherwise a
         * perfectly live hardware-poll loop can monopolize the bridge and
         * starve the handler forever. */
        if ((auto_quiescent || (stop_on_rti && s_lle_master_deadline)) && steps && !irq_poll_i(cpu, in.i) && g_snes &&
            (g_snes->inIrq ||
             (g_snes->cart && g_snes->cart->superfx &&
              g_snes->cart->superfx->irq_pending) ||
             /* The Cx4 asserts the CPU IRQ line when its program halts with
              * interrupts enabled ($7F51 bit 0 clear). Same shape as the GSU
              * line above; omitting it would starve the handler. */
             (g_snes->cart && g_snes->cart->cx4 &&
              cx4_irq_pending(g_snes->cart->cx4)) ||
             (g_snes->cart && g_snes->cart->sa1 &&
              sa1_cpu_irq_pending(g_snes->cart->sa1)))) {
            lle_resume_set(pc_before, INTERP_RESUME_SITE_IRQ_PENDING, in.sp);
            sync_interp_to_cpu(&in,cpu);
            bridge_apu_flush(cpu);
            return 1;
        }
        if ((auto_quiescent || stop_on_rti) && s_lle_master_deadline &&
            cpu->master_cycles >= s_lle_master_deadline) {
            lle_resume_set(pc_before, INTERP_RESUME_SITE_DEADLINE, in.sp);
            sync_interp_to_cpu(&in,cpu);
            bridge_apu_flush(cpu);
            return 1;
        }
        /* A nested run (interpreted code a compiled body tiered down to) stops
         * at the same points as a top-level one when the host walks the beam
         * (the IRQ-latch deadline is armed): the master deadline, or the IRQ
         * line with I clear. It cannot return to the host itself, so it raises
         * the deadline unwind compiled code raises, which every frame passes
         * outward until the frame that owns the deadline publishes this PC.
         * Without this an interpreted wait under a compiled caller (a frame
         * wait kept interpreted) spins past the raster IRQ's line, and the IRQ
         * lands later in other code: Final Fantasy Mystic Quest then BRKs in
         * its raster handlers.
         *
         * Unlike a top-level run, the first instruction is checked too: the
         * host checked the IRQ line before starting a top-level run, but a
         * nested run starts mid-slice, where a compiled body would poll before
         * its first instruction. Skipping it took the IRQ one instruction late
         * whenever it latched during the call that tiered down (FFMQ, a game
         * flag routine run as ROM from its hle_func helper). */
        if (!yield_pc && !stop_on_rti && !auto_quiescent && s_irq_next_latch &&
            s_interp_bridge_depth > 1 && (s_lle_sched_depth > 0 || s_lle_irq_owner_depth > 0) &&
            !s_lle_unwind_active && g_snes &&
            ((s_lle_master_deadline && cpu->master_cycles >= s_lle_master_deadline) ||
             (!in.i && (g_snes->inIrq ||
                        (g_snes->cart && g_snes->cart->superfx &&
                         g_snes->cart->superfx->irq_pending) ||
                        (g_snes->cart && g_snes->cart->cx4 &&
                         cx4_irq_pending(g_snes->cart->cx4)) ||
                        (g_snes->cart && g_snes->cart->sa1 &&
                         sa1_cpu_irq_pending(g_snes->cart->sa1)))))) {
            sync_interp_to_cpu(&in, cpu);
            s_aot_captured = 1; /* no compiled frame to record: this one is interpreted */
            s_lle_next_unwind_is_deadline = 1;
            (void)interp_bridge_lle_yield_unwind(cpu, pc_before);
            bridge_apu_flush(cpu);
            return 1;
        }
        /* Star Ocean battle $00D9 work-wait specialization. This does not skip
         * the wait; it executes the LDA $00D9 / BEQ loop with the same master
         * timing and IRQ/deadline sampling, but avoids the full interpreter bus
         * dispatch overhead in the battle vIRQ case. */
        if (s_d9ff && auto_quiescent && g_snes && !in.i &&
            !s_interp_bus_timing_active && in.mf && !in.e && !in.dp &&
            in.k == 0xC0u && (in.pc == 0x84B2u || in.pc == 0x84B4u) &&
            g_snes->vIrqEnabled && g_snes->vTimer == 216u) {
            static int s_d9_bytes_ok = -1;
            if (s_d9_bytes_ok < 0) {
                s_d9_bytes_ok =
                    bridge_bus_read(cpu, 0xC084B2u) == 0xA5u &&
                    bridge_bus_read(cpu, 0xC084B3u) == 0xD9u &&
                    bridge_bus_read(cpu, 0xC084B4u) == 0xF0u &&
                    bridge_bus_read(cpu, 0xC084B5u) == 0xFCu;
            }
            if (s_d9_bytes_ok) {
                for (;;) {
                    if (auto_quiescent && !in.i && g_snes && g_snes->inIrq) {
                        lle_resume_set(((uint32_t)in.k << 16) | in.pc, INTERP_RESUME_SITE_D9_IRQ, in.sp);
                        sync_interp_to_cpu(&in, cpu);
                        bridge_apu_flush(cpu);
                        return 1;
                    }
                    if (auto_quiescent && s_lle_master_deadline &&
                        cpu->master_cycles >= s_lle_master_deadline) {
                        lle_resume_set(((uint32_t)in.k << 16) | in.pc, INTERP_RESUME_SITE_D9_DEADLINE, in.sp);
                        sync_interp_to_cpu(&in, cpu);
                        bridge_apu_flush(cpu);
                        return 1;
                    }
                    if (in.pc == 0x84B4u) {
                        if (in.z) {
                            BRIDGE_CHARGE_REPLAYED(cpu, 3u);
                            cpu->master_cycles += 18u;
                            in.pc = 0x84B2u;
                        } else {
                            BRIDGE_CHARGE_REPLAYED(cpu, 2u);
                            cpu->master_cycles += 12u;
                            in.pc = 0x84B5u;
                        }
                        if (g_snes) snes_sync_master_clock(g_snes, cpu->master_cycles);
                        if (g_snes && g_snes->cart)
                            cart_sync_coprocessors(g_snes->cart, cpu->master_cycles);
                        cpu->coprocessor_master_cycles = cpu->master_cycles;
                        if (in.pc == 0x84B5u) break;
                        continue;
                    }

                    BRIDGE_CHARGE_REPLAYED(cpu, 3u);
                    cpu->master_cycles += 18u;
                    {
                        const uint8_t v = (uint8_t)cpu->ram[0x00D9u];
                        in.a = (uint16_t)((in.a & 0xFF00u) | v);
                        in.z = (v == 0);
                        in.n = (v & 0x80u) != 0;
                    }
                    if (g_snes) snes_sync_master_clock(g_snes, cpu->master_cycles);
                    if (g_snes && g_snes->cart)
                        cart_sync_coprocessors(g_snes->cart, cpu->master_cycles);
                    cpu->coprocessor_master_cycles = cpu->master_cycles;
                    if (auto_quiescent && !in.i && g_snes && g_snes->inIrq) {
                        lle_resume_set(0xC084B4u, INTERP_RESUME_SITE_D9_IRQ, in.sp);
                        sync_interp_to_cpu(&in, cpu);
                        bridge_apu_flush(cpu);
                        return 1;
                    }
                    if (auto_quiescent && s_lle_master_deadline &&
                        cpu->master_cycles >= s_lle_master_deadline) {
                        lle_resume_set(0xC084B4u, INTERP_RESUME_SITE_D9_DEADLINE, in.sp);
                        sync_interp_to_cpu(&in, cpu);
                        bridge_apu_flush(cpu);
                        return 1;
                    }
                    if (in.z) {
                        BRIDGE_CHARGE_REPLAYED(cpu, 3u);
                        cpu->master_cycles += 18u;
                        if (g_snes) snes_sync_master_clock(g_snes, cpu->master_cycles);
                        if (g_snes && g_snes->cart)
                            cart_sync_coprocessors(g_snes->cart, cpu->master_cycles);
                        cpu->coprocessor_master_cycles = cpu->master_cycles;
                    } else {
                        BRIDGE_CHARGE_REPLAYED(cpu, 2u);
                        cpu->master_cycles += 12u;
                        in.pc = 0x84B5u;
                        if (g_snes) snes_sync_master_clock(g_snes, cpu->master_cycles);
                        if (g_snes && g_snes->cart)
                            cart_sync_coprocessors(g_snes->cart, cpu->master_cycles);
                        cpu->coprocessor_master_cycles = cpu->master_cycles;
                        break;
                    }
                }
                continue;
            }
        }
        /* --- Star Ocean vblank-spin fast-forward ---
         * The game has several copies of the same beam-wait routine: the
         * main loop ($C8:F40F/F414/F425/F42A), battle engine ($CC:0538/3D/4E/53),
         * title screen ($CA:6D13/18), intro ($C2:0B51/57 � LDA-long 0xAF),
         * text screens ($C2:DB39/3E), and text zone ($C6:18D1/D6).
         * Each pair is LDA $4212 + branch: BMI = vblank-end wait (vPos 225..261),
         * BPL = vblank-start wait (vPos 1..224). The reads advance nothing
         * while g_interp_apu_driving=1, the SPC is batch-synced, and the
         * beam advance is path-independent (one big snes_sync_master_clock
         * equals the sum of per-opcode advances), so jumping the beam to
         * the natural exit point and flushing the skipped SPC time is
         * state-exact. Disabled with SNESRECOMP_NO_VBLANK_FF=1. */
        if (auto_quiescent && g_snes && !in.i && !s_lle_master_deadline &&
            ((pc_before == 0xC8F425u || pc_before == 0xC8F42Au ||
              pc_before == 0xC8F40Fu || pc_before == 0xC8F414u ||
              pc_before == 0xCC0538u || pc_before == 0xCC053Du ||
              pc_before == 0xCC054Eu || pc_before == 0xCC0553u
              /* C2 text-screen vblank spin DB39/DB3E: byte-verified pure
               * (LDA $4212; BMI-BPL), no per-iter work. Added 20260828+
               * per FASE 2b so the spin FF-aligns the beam to the 42-mpq
               * boundary while the dump (DB43+) runs AOT. Distinguish from
               * $CA/$C2:0B51/$C6 which DO carry real work and stay out. */
              || pc_before == 0xC2DB39u || pc_before == 0xC2DB3Eu
              /* FASE 2b step 2 (20260828): title wait $CA:6D13/18 tried
               * individually — validate A/B before keeping. */
              || pc_before == 0xCA6D13u || pc_before == 0xCA6D18u
              /* FASE 2b step 3 (20260828): text-zone $C6:18D1/D6 tried
               * individually (intro $C2:0B51/57 REVERTED — diverges f284:
               * its vblank spin is pure but NOT frame-last; FF from mid-
               * field (v=138) shifts the phase of the title task's real
               * work (writewatch: $01E5 writers ca6d13->ca6d16, ca6430->
               * ca642f). Left LLE; see HANDOFF §4.8). */
              || pc_before == 0xC618D1u || pc_before == 0xC618D6u
              /* Intro $C2:0B51/57 (LDA-long 0xAF) — validated 20260828 (§4.9):
               * its spin iteration costs 48 master cycles, not the 42 of the
               * LDA-abs spins, so it needs the step=48 target rounding below.
               * A/B 3050 frames bit-exact. */
              || pc_before == 0xC20B51u || pc_before == 0xC20B57u
              /* Field copy of the vblank wait at $C2:0B82/87 (LDA abs
               * $4212; BMI/BPL, step 42 — same family as C8/CC/DB/6D/18).
               * Added 20260830: game ground-truth profile showed this spin
               * at ~57% of the field's interpreted opcodes (PC-watch:
               * $C20B87/$C20B8A), with NO guard covering it. */
              || pc_before == 0xC20B82u || pc_before == 0xC20B87u
              || pc_before == 0xC0849Eu || pc_before == 0xC084A1u
              || pc_before == 0xC084A3u || pc_before == 0xC084A6u))) {
            static int s_vff_ok = -1;
            static int s_vff_log = -1;
            if (s_vff_ok < 0) {
                /* SNESRECOMP_NO_VBLANK_FF=1: disable fast-forwarding the beam through recognized $4212 vblank-wait spin loops. */
                const char *_e = getenv("SNESRECOMP_NO_VBLANK_FF");
                s_vff_ok = (_e && _e[0] && _e[0] != '0') ? 0 : 1;
                /* SNESRECOMP_VFF_LOG=1: log each arrival at a recognized $4212 vblank-wait spin ([VFF] frame, pc, master clock, beam position). */
                const char *_l = getenv("SNESRECOMP_VFF_LOG");
                s_vff_log = (_l && _l[0] && _l[0] != '0') ? 1 : 0;
            }
            extern int snes_frame_counter;
            if (s_vff_log) {
                fprintf(stderr, "[VFF] entry f=%d pc=%06X m=%llu intra=%llu v=%u h=%u beamML=%llu apu_pend=%llu\n",
                        snes_frame_counter, (unsigned)pc_before,
                        (unsigned long long)cpu->master_cycles,
                        (unsigned long long)(cpu->master_cycles % 357368u),
                        g_snes->vPos, g_snes->hPos,
                        (unsigned long long)g_snes->beamMasterLast,
                        (unsigned long long)s_apu_pending_master);
            }
            if (s_vff_ok) {
                extern int snes_frame_counter;
                if (snes_frame_counter > 10 && !g_snes->hIrqEnabled) {
                    const uint8_t op = bridge_bus_read(cpu, pc_before);
                    const uint8_t lo = bridge_bus_read(cpu, pc_before + 1);
                    const uint8_t hi = bridge_bus_read(cpu, pc_before + 2);
                    /* Both LDA abs (0xAD, branch at pc+3) and LDA long
                     * (0xAF, branch at pc+4) read $4212. Detect variant
                     * and locate the branch opcode accordingly. */
                    int is_abs = (op == 0xAD && lo == 0x12 && hi == 0x42);
                    int is_long = (op == 0xAF && lo == 0x12 && hi == 0x42);
                    if (is_abs || is_long) {
                        const int br_off = is_long ? 4 : 3;
                        const uint8_t br = bridge_bus_read(cpu, pc_before + br_off);
                        const int is_bmi = (br == 0x30);
                        const int is_bpl = (br == 0x10);
                        const uint32_t v = g_snes->vPos;
                        /* Step of the spin loop's repeated iteration in
                         * master cycles: LDA abs $4212 + branch costs 42
                         * (measured: validated spins C8/CC/DB/6D/18 all
                         * bit-exact with mpq-42); the LDA LONG $4212 + branch
                         * variant (0xAF, intro C2:0B51/57) costs 48 per
                         * iteration (measured 20260828 f284: LLE reads at
                         * intra 306894->306942 = +48; FF rounded to 42
                         * landed 30 cycles early and shifted the phase of
                         * the title task's real work). Use the variant's
                         * real step so the FF lands on the same read the
                         * LLE makes when it detects the vblank edge. */
                        const uint64_t step = is_long ? 48u : 42u;
                        uint64_t target = 0;
                        if (is_bpl && v >= 1u && v < 225u) {
                            if (!(g_snes->vIrqEnabled && g_snes->vTimer > v &&
                                  g_snes->vTimer <= 224u)) {
                                const uint64_t d = 225u * 1364u -
                                    (cpu->master_cycles % 357368u);
                                if (d >= step)
                                    target = cpu->master_cycles +
                                             step * ((d + step - 1u) / step);
                            } else {
                                const uint64_t trig =
                                    (uint64_t)g_snes->vTimer * 1364u;
                                const uint64_t pos =
                                    cpu->master_cycles % 357368u;
                                if (trig > pos) {
                                    const uint64_t d = trig - pos;
                                    const uint64_t k = (d - 1u) / step;
                                    if (k >= 1u)
                                        target = cpu->master_cycles + step * k;
                                }
                            }
                        } else if (is_bmi && v >= 225u && v <= 261u) {
                            if (!(g_snes->vIrqEnabled && g_snes->vTimer >= v &&
                                  g_snes->vTimer <= 261u)) {
                                const uint64_t d = 357368u -
                                    (cpu->master_cycles % 357368u);
                                if (d >= step)
                                    target = cpu->master_cycles +
                                             step * (d / step);
                            }
                        }
                        if (target > cpu->master_cycles) {
                            const uint64_t skip = target - cpu->master_cycles;
                            if (s_vff_log) {
                                fprintf(stderr, "[VFF] fire f=%d pc=%06X m=%llu v=%u h=%u d=%llu target=%llu skip=%llu\n",
                                        snes_frame_counter, (unsigned)pc_before,
                                        (unsigned long long)cpu->master_cycles,
                                        g_snes->vPos, g_snes->hPos,
                                        (unsigned long long)(target - cpu->master_cycles),
                                        (unsigned long long)target,
                                        (unsigned long long)skip);
                            }
                            /* CRITICAL: flush SPC BEFORE jumping master.
                             * bridge_apu_flush -> rtl_sync_apu_to_cpu_locked
                             * re-anchors SPC to current master. If master
                             * is already at target, the first chunk pulls
                             * portClock to full-skip and subsequent chunks
                             * advance AGAIN (double count). Flushing
                             * pre-jump anchors to pre-skip guest time
                             * (no-op re-anchor), catchup adds exactly
                             * skip * kInterpApuPerMaster. */
                            s_apu_pending_master += skip;
                            for (int _g = 0; s_apu_pending_master && _g < 64;
                                 _g++) {
                                const uint64_t _max_feed =
                                    (uint64_t)(9000.0 / kInterpApuPerMaster);
                                uint64_t _chunk = s_apu_pending_master;
                                if (_chunk > _max_feed) _chunk = _max_feed;
                                uint64_t _rest = s_apu_pending_master - _chunk;
                                s_apu_pending_master = _chunk;
                                bridge_apu_flush(cpu);
                                s_apu_pending_master += _rest;
                                if (!_chunk) break;
                            }
                            cpu->master_cycles = target;
                            snes_sync_master_clock_parked(g_snes, target);
                        }
                    }
                }
            }
        }
        if (auto_quiescent) {
            QuiescentState now;
            quiescent_pack(&now, pc_before, &in);
            now.write_epoch=g_interp_bridge_write_epoch; now.step=steps;
            idle_cost[steps & 63].step = -1;   /* until its opcode's cost is in */
            now.continuous_read_epoch=s_interp_continuous_read_epoch;
            now.idle_live_epoch=s_interp_idle_live_epoch;
            now.volatile_read_epoch=s_interp_volatile_read_epoch;
            now.repeats = now.idle_repeats = 0;
            int idle_seen = 0;
            /* Four independent products, not a chain: the top bits of an
             * odd-constant product depend on every bit of its word, and the
             * bucket is only an index (see qbucket above). */
            const unsigned qb = (unsigned)((now.regs0 * 0x9E3779B97F4A7C15ull ^
                                            now.regs1 * 0xC2B2AE3D27D4EB4Full ^
                                            now.write_epoch * 0x165667B19E3779F9ull ^
                                            now.idle_live_epoch * 0xD6E8FEB86659FD93ull) >> 58);
            for (uint64_t qm = qbucket[qb]; qm; qm &= qm - 1) {
                QuiescentState *old=&qring[bridge_ctz64(qm)];
                if (!(old->step && steps-old->step<=256 &&
                      quiescent_same_regs(old, &now) &&
                      old->write_epoch==now.write_epoch))
                    continue;
                /* A declared idle poll's cycle: same state, no write, no
                 * volatile read, and no live read but the declared poll's.
                 * Replay it to the deadline (docs/IDLE_POLL.md). Every guard
                 * that fails leaves the run to the detector below, exactly
                 * as if nothing were declared. */
                if (s_idle_poll_count && !idle_seen &&
                    old->idle_live_epoch==now.idle_live_epoch &&
                    old->volatile_read_epoch==now.volatile_read_epoch) {
                    idle_seen = 1;
                    now.idle_repeats=old->idle_repeats+1;
                    if (now.idle_repeats>=2 && s_lle_master_deadline &&
                        bridge_idle_replay_allowed(&in, steps - old->step)) {
                        const long first = old->step;
                        const long period = steps - old->step;
                        int idle = 0, irq_unmasked = 0, ran = 1;
                        for (long j = 0; j < period; j++) {
                            const QuiescentState *state = &qring[(first + j) & 63];
                            idle |= bridge_is_idle_poll(quiescent_pc(state));
                            irq_unmasked |= !quiescent_i(state);
                            /* Every step of the cycle ran its opcode here, at
                             * the cost recorded for it. */
                            ran &= idle_cost[(first + j) & 63].step == first + j;
                        }
                        /* Equal endpoint flags do not prove I stayed set:
                         * SEI / poll / CLI can recur at a masked phase while
                         * an armed timer is observable elsewhere in the cycle. */
                        if (idle && ran && !(irq_unmasked &&
                            (g_snes->hIrqEnabled || g_snes->vIrqEnabled))) {
                            const int apu_pending =
                                rtl_apu_extended_frame_timing() ||
                                !interp_bridge_use_absolute_apu_timeline(
                                    rtl_apu_frame_timeline_active(),
                                    cart_has_sa1(g_snes->cart), false);
                            const QuiescentState *at = &qring[first & 63];
                            int capped = 0;
                            uint64_t beam_event = idle_beam_event(g_snes);
                            for (long j = 0;; j++) {
                                const long e = (first + j % period) & 63;
                                at = &qring[e];
                                /* The checks the interpreted loop makes before
                                 * each step, in its order: the step cap, then
                                 * the deadline. */
                                if (steps + j >= step_cap) { capped = 1; break; }
                                if (cpu->master_cycles >= s_lle_master_deadline)
                                    break;
                                g_interp_bridge_steps++;
                                BRIDGE_CHARGE_REPLAYED(cpu, idle_cost[e].cyc);
                                cpu->master_cycles += idle_cost[e].master;
                                snes_refresh_charge();
                                cpu->open_bus = idle_cost[e].open_bus;
                                if (cpu->master_cycles >= beam_event) {
                                    cpu->coprocessor_master_cycles = cpu->master_cycles;
                                    snes_sync_master_clock(g_snes, cpu->master_cycles);
                                    beam_event = idle_beam_event(g_snes);
                                }
                                if (apu_pending) {
                                    s_apu_pending_master += idle_cost[e].master;
                                    if (s_apu_pending_master >= bridge_bounce_flush_thresh()) {
                                        cpu->coprocessor_master_cycles = cpu->master_cycles;
                                        snes_sync_master_clock(g_snes, cpu->master_cycles);
                                        bridge_apu_flush(cpu);
                                    }
                                }
                            }
                            quiescent_unpack(at, &in);
                            cpu->coprocessor_master_cycles = cpu->master_cycles;
                            snes_sync_master_clock(g_snes, cpu->master_cycles);
                            if (g_snes->cart)
                                cart_sync_coprocessors(g_snes->cart, cpu->master_cycles);
                            if (capped) {
                                steps = step_cap;
                                goto idle_replay_step_cap;
                            }
                            lle_resume_set(quiescent_pc(at), INTERP_RESUME_SITE_DEADLINE, in.sp);
                            sync_interp_to_cpu(&in, cpu);
                            bridge_apu_flush(cpu);
                            return 1;
                        }
                    }
                }
                if (old->continuous_read_epoch==now.continuous_read_epoch) {
                    now.repeats=old->repeats+1;
                    if (now.repeats>=2) {
                        /* Stable CPU/memory state is a genuine cooperative
                         * wait.  The owning scheduler advances idle hardware
                         * to the next timer comparator or vblank and resumes
                         * here after servicing that event.  Burning the poll
                         * inside the interpreter until any enabled timer fired
                         * made a single host frame consume many guest frames
                         * and could starve rendering.  Live MMIO polls are not
                         * mistaken for this path: continuous_read_epoch changes
                         * on every such read. */
                        lle_resume_set(pc_before,
                                       INTERP_RESUME_SITE_QUIESCENT, in.sp);
                        s_lle_quiescent_yield = 1;
                        /* Flush accumulated SPC time BEFORE yielding so the
                         * SPC700 processes any pending port writes (Star Ocean
                         * boot handshake: CPU writes to $2140-$2143 and polls
                         * $2140 for response; without this flush the SPC stays
                         * frozen and the game hangs at $C8F425). */
                        bridge_apu_flush(cpu);
                        sync_interp_to_cpu(&in,cpu);
                        return 1;
                    }
                    break;
                }
            }
            {
                const unsigned qs = (unsigned)(steps & 63);
                if (qslot_bucket[qs] != 0xFF)
                    qbucket[qslot_bucket[qs]] &= ~(1ull << qs);
                qbucket[qb] |= 1ull << qs;
                qslot_bucket[qs] = (uint8_t)qb;
            }
            qring[steps & 63]=now;
            idle_cost[steps & 63].step = -1;   /* until its opcode's cost is in */
        }
        /* Idle-loop fast-forward (docs/IDLE_POLL.md, "Table loops"): at a
         * table loop's head, reached by a backward branch after one full interpreted
         * iteration from the same state, charge the iterations that end
         * before the next event and come back here, at the head, to run the
         * rest normally. */
        if (auto_quiescent && s_idle_loops && steps > 0 && idle_ff_on() &&
            ((pc_before ^ edge_from) & 0xFF0000u) == 0 &&
            (uint16_t)pc_before < (uint16_t)edge_from &&
            (uint16_t)((uint16_t)edge_from - (uint16_t)pc_before) < 64u &&
            idle_loop_head_bit(pc_before) && cpu->master_cycles >= idle_ff_retry) {
            const long skipped = bridge_idle_ff_interp(cpu, &in, pc_before, steps,
                                                       step_cap, qring, idle_cost,
                                                       &idle_ff_retry);
            if (skipped > 0) {
                steps += skipped - 1;   /* the loop's increment adds the last */
                continue;
            }
        }
        if (s_pre_opcode_hook_count > 0) {
            const uint32_t key = pc_before & 0x7FFFFFu;
            bool redirected = false;
            /* Snapshot this PC's callbacks first: one may add or remove
             * registrations (a mod_hook disarming itself), which reorders the
             * table under a live index. */
            InterpPreOpcodeHook matched[kInterpPreOpcodeHookSlots];
            const int matched_count = snapshot_pre_opcode_hooks(key, matched, NULL);
            for (int hi = 0; hi < matched_count; hi++) {
                {
                    sync_interp_to_cpu(&in, cpu);
                    s_pre_opcode_redirect_valid = 0;
                    s_pre_opcode_redirect_is_return = 0;
                    matched[hi](cpu, pc_before);
                    sync_cpu_to_interp(cpu, &in);
                    if (s_pre_opcode_redirect_valid) {
                        in.k = (uint8_t)((s_pre_opcode_redirect_pc24 >> 16) & 0xFF);
                        in.pc = (uint16_t)(s_pre_opcode_redirect_pc24 & 0xFFFF);
                        s_pre_opcode_redirect_valid = 0;
                        /* A native primitive may have consumed a real guest
                         * return frame (including a tail-inherited frame).
                         * Honor the same watermark as an interpreted RTS/RTL;
                         * do not execute its caller inside this bridge frame. */
                        if (s_pre_opcode_redirect_is_return && !yield_pc &&
                            !stop_on_rti && (uint16_t)in.sp > s_enter) {
                            if (out_return_pc)
                                *out_return_pc = ((uint32_t)in.k << 16) | in.pc;
                            s_pre_opcode_redirect_is_return = 0;
                            sync_interp_to_cpu(&in, cpu);
                            bridge_apu_flush(cpu);
                            return 1;
                        }
                        s_pre_opcode_redirect_is_return = 0;
                        redirected = true;
                        break;
                    }
                }
            }
            /* Restart opcode decoding at the destination, including
             * call/return bookkeeping. A redirect completes handling for the
             * original PC (later hooks composed on it do not run). Continuing
             * with the old pc_before would execute one opcode and classify
             * another, and could miss a terminal RTS. */
            if (redirected) continue;
        }
        /* An hle_func PC reached by a jump, a branch, a fall-through or a
         * resumed compiled body: run the replacement, as compiled arrivals
         * and interpreted calls do (docs/HLE_FUNC.md). The helper pops what
         * the original's RTS/RTL pops, so execution continues at that return
         * address. Not at the first step of a run started at the PC (a helper
         * running the ROM bytes), and not where bouncing is off for the
         * target or for the oracle's all-interpreted pass: there the ROM
         * bytes run. */
        if (s_hle_func_pc_count && !s_oracle_interp_only && (steps || pc_before != entry_pc24) &&
            (!yield_pc || lle_yield_bounce_enabled()) &&
            !lle_bounce_target_excluded(pc_before) && hle_func_at(pc_before)) {
            sync_interp_to_cpu(&in, cpu);
            const uint16_t s0 = cpu->S;
            const uint8_t ret_lo = bridge_bus_read(cpu, (uint16_t)(s0 + 1u));
            const uint8_t ret_hi = bridge_bus_read(cpu, (uint16_t)(s0 + 2u));
            const uint8_t ret_bank = bridge_bus_read(cpu, (uint16_t)(s0 + 3u));
            const int apu_driving = g_interp_apu_driving;
            const int saved_base = s_interp_bounce_recomp_base, saved_owner = s_interp_bounce_owner_depth;
            g_interp_apu_driving = 0;
            s_interp_bounce_recomp_base = g_recomp_stack_top;
            s_interp_bounce_owner_depth = s_interp_bridge_depth;
            const RecompReturn hle_r = cpu_dispatch_pc_paired(cpu, pc_before, 0);
            if (s_apu_pending_master) {
                snes_refresh_charge();
                cpu_aot_instruction_boundary(cpu);
            }
            s_interp_bounce_owner_depth = saved_owner;
            s_interp_bounce_recomp_base = saved_base;
            g_interp_apu_driving = apu_driving;
            /* The helper yielded: it ran the ROM (itself, or the stub's
             * max_master check did) and that run stopped at the deadline, or
             * compiled code under it yielded. Pass the unwind on as a bounce
             * site does. The suspended PC is inside the routine, with its
             * frame still on the stack, so the routine finishes interpreted. */
            if (s_lle_unwind_active) {
                if (g_snes) snes_sync_master_clock(g_snes, cpu->master_cycles);
                sync_cpu_to_interp(cpu, &in);
                if (s_lle_unwind_is_deadline) {
                    lle_deadline_unwind_end(yield_pc, stop_on_rti, in.sp);
                    sync_interp_to_cpu(&in, cpu);
                    bridge_apu_flush(cpu);
                    return 1;
                }
                if (s_lle_unwind_owner_depth == s_interp_bridge_depth) {
                    resume_ring_note(INTERP_RESUME_SITE_YIELD_UNWIND,
                                     INTERP_RESUME_KIND_UNWIND_CONSUME,
                                     pc_before, s_lle_unwind_pc24, cpu->S);
                    s_lle_unwind_active = 0;
                    s_lle_unwind_owner_depth = 0;
                    s_lle_unwind_is_deadline = 0;
                    if (!yield_pc && !stop_on_rti && (uint16_t)in.sp > s_enter) {
                        if (out_return_pc)
                            *out_return_pc = s_lle_unwind_pc24;
                        sync_interp_to_cpu(&in, cpu);
                        bridge_apu_flush(cpu);
                        return 1;
                    }
                    in.k = (uint8_t)((s_lle_unwind_pc24 >> 16) & 0xFF);
                    in.pc = (uint16_t)(s_lle_unwind_pc24 & 0xFFFF);
                    continue;
                }
                sync_interp_to_cpu(&in, cpu);
                return 1;
            }
            const uint16_t popped = (uint16_t)(cpu->S - s0);
            if (hle_r != RECOMP_RETURN_NORMAL || (popped != 2 && popped != 3)) {
                fprintf(stderr, "[interp_bridge] hle_func $%06X at an interpreted arrival: the helper "
                        "returned %d and popped %u bytes; there only a yield or a normal return popping "
                        "an RTS (2) or RTL (3) frame is supported\n",
                        (unsigned)pc_before, (int)hle_r, (unsigned)popped);
                abort();
            }
            if (g_snes) snes_sync_master_clock(g_snes, cpu->master_cycles);
            sync_cpu_to_interp(cpu, &in);
            const uint16_t ret_pc = (uint16_t)((((uint16_t)ret_hi << 8) | ret_lo) + 1u);
            in.k = popped == 3 ? ret_bank : in.k;
            in.pc = ret_pc;
            /* The frame it consumed may belong to this bridge's caller: honor
             * the RTS/RTL watermark, as a returning pre-opcode hook does. */
            if (!yield_pc && !stop_on_rti && (uint16_t)in.sp > s_enter) {
                if (out_return_pc)
                    *out_return_pc = ((uint32_t)in.k << 16) | in.pc;
                sync_interp_to_cpu(&in, cpu);
                bridge_apu_flush(cpu);
                return 1;
            }
            continue;
        }
        /* Opt-in control-flow tripwire: game code normally executes from the
         * LoROM $8000-$FFFF half of a bank.  If a return/jump crosses from ROM
         * into the low I/O/RAM half, capture the transition and a substantial
         * predecessor window immediately; continuing through zero-filled I/O
         * space would otherwise erase the causal tail before a later COP/cap. */
        if (trace && itn > 0 && (pc_before & 0xFFFFu) < 0x8000u) {
            const ITraceEnt *_prev = &ring[(itn - 1) & 255];
            if ((_prev->pc & 0xFFFFu) >= 0x8000u) {
                static int s_low_exec_reports;
                if (s_low_exec_reports < 8) {
                    s_low_exec_reports++;
                    fprintf(stderr,
                            "[interp_low_exec] from=$%06X/%02X to=$%06X "
                            "m=%u x=%u db=$%02X sp=$%04X a=$%04X prior:",
                            (unsigned)_prev->pc, _prev->op,
                            (unsigned)pc_before, in.mf, in.xf, in.db,
                            in.sp, in.a);
                    long _low_start = itn > 64 ? itn - 64 : 0;
                    for (long _li = _low_start; _li < itn; _li++) {
                        const ITraceEnt *_le = &ring[_li & 255];
                        fprintf(stderr, " $%06X/%02X",
                                (unsigned)_le->pc, _le->op);
                    }
                    fputc('\n', stderr);
                }
            }
        }
#ifdef SNES_COSIM
        /* Instruction-granular co-sim checkpoint: sync the live interp state into
         * g_cpu (what cosim_state snapshots on the recomp A-side) and offer this
         * opcode boundary. No-op unless SNES_COSIM_SYNC_PC is armed. */
        sync_interp_to_cpu(&in, cpu);
        cosim_insn(pc_before);
#endif
        /* Cooperative-loop yield: stop when the loop reaches its wait point with
         * the vblank flag cleared (one frame's dispatch complete). Checked BEFORE
         * executing so we don't re-enter the spin.
         *
         * Compared bank-mirrored (& 0x7FFFFF), like the stop-PC intercept below:
         * a LoROM scheduler loop re-enters $8099 in whichever of the $00/$80
         * mirror banks the last transfer left in K. MMX's boot walk lands the
         * loop back in bank $00 while yield_pc is given as $80:80A1, so an exact
         * compare never matches — the interp spins the vblank wait to the step
         * cap and bails (JP boot froze here at Task0 state=3). */
        const int _cooperative_poll = s_poll_gate &&
            ((yield_pc && !auto_quiescent) ||
             (!yield_pc && s_lle_sched_depth > 0 &&
              s_sched_yield_pc && s_sched_yield_pc != 0xFFFFFFFEu &&
              s_interp_bridge_depth > 1));
        const uint8_t _poll_op =
            _cooperative_poll
                ? bridge_peek8(cpu, pc_before) : 0;
        /* Stable-state poll: the general form of an interrupt wait.
         *
         * A loop that branches back to its head with the CPU in exactly the
         * state it had there last time -- every register, every flag, the
         * stack -- having written nothing and read only WRAM and ROM in
         * between, will do so forever: the machine is deterministic and none
         * of its inputs can change until an interrupt handler or DMA writes
         * memory. That is the definition of waiting for an interrupt, whatever
         * the instructions are (`LDA v; CMP v; BEQ`, `LDA flag; BMI`, `BIT
         * flag; BPL`, `LDA dp; AND #mask; BNE`, an indexed or long read ...),
         * so it needs no opcode pattern and no game address.
         *
         * In a frame that owns a yield contract the scheduler resumes here
         * after delivering the interrupt. A NESTED frame (no contract of its
         * own) can never see the interrupt -- the host is below it on the
         * stack -- so bridge_cooperative_yield hands the block outward to the
         * frame that can. Resuming at the loop head is exact: it is the PC
         * whose state just repeated.
         *
         * MMIO and coprocessor reads (s_interp_volatile_read_epoch) and any
         * write (g_interp_bridge_write_epoch) disqualify a lap, so device
         * polls ($4212, APU ports, SA-1 / Super FX status) keep running here
         * where time advances. Only short backward transfers are loop heads;
         * the check is a handful of compares per taken back-branch. */
        if (_cooperative_poll &&
            ((pc_before ^ edge_from) & 0xFF0000u) == 0 &&
            (uint16_t)pc_before < (uint16_t)edge_from &&
            (uint16_t)((uint16_t)edge_from - (uint16_t)pc_before) <= 64u) {
            PollHeadState now;
            memset(&now, 0, sizeof now);
            now.pc = pc_before; now.a = in.a; now.x = in.x; now.y = in.y;
            now.sp = in.sp; now.dp = in.dp; now.db = in.db;
            now.c = in.c; now.z = in.z; now.v = in.v; now.n = in.n;
            now.i = in.i; now.d = in.d; now.mf = in.mf; now.xf = in.xf;
            now.e = in.e;
            now.write_epoch = g_interp_bridge_write_epoch;
            now.volatile_read_epoch = s_interp_volatile_read_epoch;
            now.step = steps;
            PollHeadState *slot = NULL;
            for (unsigned hi = 0; hi < 4; hi++)
                if (poll_heads[hi].step && poll_heads[hi].pc == now.pc)
                    slot = &poll_heads[hi];
            if (slot && now.step - slot->step <= 256 &&
                slot->a == now.a && slot->x == now.x && slot->y == now.y &&
                slot->sp == now.sp && slot->dp == now.dp &&
                slot->db == now.db && slot->c == now.c && slot->z == now.z &&
                slot->v == now.v && slot->n == now.n && slot->i == now.i &&
                slot->d == now.d && slot->mf == now.mf &&
                slot->xf == now.xf && slot->e == now.e &&
                slot->write_epoch == now.write_epoch &&
                slot->volatile_read_epoch == now.volatile_read_epoch) {
                return bridge_cooperative_yield(cpu, &in, pc_before, yield_pc,
                                                INTERP_RESUME_SITE_STABLE_POLL);
            }
            if (!slot) slot = &poll_heads[poll_head_next++ & 3];
            *slot = now;
        }
        /* Canonical automatic-joypad wait used by synchronous message boxes:
         *
         *   loop: LDA $4212      ; wait for auto-read to finish
         *         BIT #$01
         *         BNE loop
         *         LDA $4218      ; controller 1 low byte/word
         *         BNE done
         *         LDA $4219
         *         BEQ loop
         *
         * With no button held this is intentionally an input-owned blocking
         * loop.  A single-threaded scheduler cannot let it spin atomically:
         * the host must process input and advance a frame before the register
         * can change.  Recognise the register/opcode shape (not a game PC) at
         * the final taken BEQ, yield to the owning LLE scheduler, and resume at
         * the backward target so $4212/$4218/$4219 are sampled again. */
        if (_cooperative_poll && _poll_op == 0xF0 && in.z &&
            bridge_peek8(cpu, pc_before - 8) == 0xAD &&
            bridge_peek8(cpu, pc_before - 7) == 0x18 &&
            bridge_peek8(cpu, pc_before - 6) == 0x42 &&
            bridge_peek8(cpu, pc_before - 5) == 0xD0 &&
            bridge_peek8(cpu, pc_before - 4) == 0x05 &&
            bridge_peek8(cpu, pc_before - 3) == 0xAD &&
            bridge_peek8(cpu, pc_before - 2) == 0x19 &&
            bridge_peek8(cpu, pc_before - 1) == 0x42) {
            const int8_t _rel = (int8_t)bridge_peek8(cpu, pc_before + 1);
            if (_rel < 0) {
                const uint32_t resume = (pc_before & 0xFF0000u) |
                    (uint16_t)(pc_before + 2 + _rel);
                return bridge_cooperative_yield(cpu, &in, resume, yield_pc,
                                                INTERP_RESUME_SITE_JOYPAD_WAIT);
            }
        }
        /* A NESTED frame (yield_pc == 0) standing on the active scheduler's
         * yield PC. It has no yield contract of its own: the handshake flag is
         * cleared by the NMI the host delivers between scheduler frames, and
         * this frame is below the scheduler on the host stack, so the host
         * cannot run until it returns. Interpreting the wait loop here spins to
         * the step cap, and the cap is a BAIL -- interp_tier_dispatch_balanced
         * then abandons the site with its handler's side effects skipped, which
         * is silent state corruption rather than a stall.
         *
         * Measured (Super Metroid, Ceres entrance, frame 2619, deterministic
         * from boot with no input): StartGameplay_Async $80:A07B and
         * InitAndLoadGameData_Async $82:8000 each reach an unresolved dispatch
         * that opens a nested frame ($80:A0A7 / $82:8063). Inside it a bounce
         * into the WaitForNMI HLE arms the LLE yield unwind; this frame -- not
         * the scheduler -- consumed it and resumed interpreting $80:8338, whose
         * loop at $80:8343 it can never satisfy. 32k steps later: two abandons,
         * then ppu_read's `assert(0)` on the state they left behind.
         *
         * Hand the block OUTWARD instead: arm the unwind at this PC for the
         * next frame out and end this one. The tier helper re-emits the
         * sentinel into its compiled caller, every emitted callsite propagates
         * it, and the frame that owns the yield contract resumes interpreting
         * here -- where the wait loop is the contract's own block point and is
         * serviced normally. A frame between here and the scheduler that also
         * cannot yield re-arms one level further out, so this walks outward to
         * the scheduler from any depth. */
        /* A nested frame on any OTHER interrupt wait -- a stable-value poll
         * that is not the scheduler's own yield PC (Super Metroid's message
         * box waits a frame at $85:813C, reached through a PLM dispatch) --
         * is the same block point, and the stable-poll detector above hands
         * it outward through the same unwind. */
        if (!yield_pc && s_lle_sched_depth > 0 && s_sched_yield_pc &&
            s_interp_bridge_depth > 1 &&
            (pc_before & 0x7FFFFF) == (s_sched_yield_pc & 0x7FFFFF)) {
            const uint8_t _sched_flag =
                bridge_bus_read(cpu, s_sched_yield_flag_addr);
            const int _blocked = _sched_flag == s_sched_yield_flag_value;
            if (_blocked) {
                lle_unwind_arm(pc_before, s_interp_bridge_depth - 1, 0,
                               INTERP_RESUME_SITE_NESTED_HANDOFF, in.sp);
                if (_ibrw)
                    fprintf(stderr,
                            "[ibr] nested yield hand-off -> $%06X sp=$%04X "
                            "flag=$%02X owner_depth=%d\n",
                            (unsigned)s_lle_unwind_pc24, (unsigned)in.sp,
                            _sched_flag, s_interp_bridge_depth - 1);
                sync_interp_to_cpu(&in, cpu);
                bridge_apu_flush(cpu);
                return 1;
            }
        }
        if (yield_pc && !auto_quiescent &&
            (pc_before & 0x7FFFFF) == (yield_pc & 0x7FFFFF)) {
            const uint8_t _yield_flag = bridge_bus_read(cpu, yield_flag_addr);
            /* Canonical byte wait loop: LDA <flag>; BNE -5.  A synthetic
             * scheduler resume can arrive with DB/M inherited from a compiled
             * coroutine rather than the PHK/PLB + SEP prologue that precedes
             * this loop in ROM.  When the real low flag is clear, repair the
             * instruction-local state before executing LDA; otherwise a
             * 16-bit or foreign-bank read can see an adjacent nonzero byte and
             * spin to the step cap.  Match the bytes and operand so this is a
             * reusable loop contract, not a game/address special case. */
            const int _canonical_wait_loop =
                bridge_bus_read(cpu, pc_before) == 0xAD &&
                bridge_bus_read(cpu, pc_before + 1) ==
                    (uint8_t)yield_flag_addr &&
                bridge_bus_read(cpu, pc_before + 2) ==
                    (uint8_t)(yield_flag_addr >> 8) &&
                bridge_bus_read(cpu, pc_before + 3) == 0xD0 &&
                bridge_bus_read(cpu, pc_before + 4) == 0xFB;
            if (_yield_flag != yield_flag_value && _canonical_wait_loop) {
                in.mf = 1;
                in.db = in.k;
            }
            if (bridge_yield_diag() &&
                _yield_flag != yield_flag_value && steps > 16) {
                static int _yield_diag_n;
                if (_yield_diag_n < 64) {
                    _yield_diag_n++;
                    fprintf(stderr,
                            "[yield_diag] pc=$%06X flag=$%02X want=$%02X "
                            "m=%u x=%u db=$%02X sp=$%04X a=$%04X z=%u\n",
                            (unsigned)pc_before, _yield_flag,
                            yield_flag_value, in.mf, in.xf, in.db, in.sp,
                            in.a, in.z);
                }
            }
            if (_yield_flag == yield_flag_value) {
                lle_resume_set(pc_before, INTERP_RESUME_SITE_YIELD_FLAG, in.sp);
                sync_interp_to_cpu(&in, cpu);
                bridge_apu_flush(cpu);
                return 1;
            }
            /* If the validated wait loop recurs after normal execution had a
             * chance to leave it, treat that recurrence as the cooperative
             * block point.  This contains a stale/corrupt flag without a
             * multi-million-instruction spin; the next host frame injects NMI
             * and resumes through the same architectural contract. */
            if (_canonical_wait_loop && steps > 16) {
                sync_interp_to_cpu(&in, cpu);
                bridge_apu_flush(cpu);
                return 1;
            }
        }
        /* Stop-PC intercept (task-resume mode): JMP/BRA arrival at a PC whose
         * real asm is incompatible with interpretation (fiber-HLE'd machinery
         * like MMX's task-die $80F8). Run its registered HLE body instead and
         * treat the task frame as ended. JSR arrivals never get here — they
         * bounce via the paired-call path below. Compared bank-mirrored. */
        if (n_stop) {
            const uint32_t pc_norm = pc_before & 0x7FFFFF;
            for (int si = 0; si < n_stop; si++) {
                if ((stop_pcs[si] & 0x7FFFFF) == pc_norm) {
                    sync_interp_to_cpu(&in, cpu);
                    bridge_apu_flush(cpu);
                    if (cpu_dispatch_has_entry(cpu, pc_before)) {
                        cpu_dispatch_pc_paired(cpu, pc_before, 0);
                        if (s_apu_pending_master) {
                            snes_refresh_charge();
                            cpu_aot_instruction_boundary(cpu);
                        }
                    }
                    return 1;
                }
            }
        }
        const uint8_t  op = bridge_bus_read(cpu, pc_before);
#ifdef SNESRECOMP_INTERP_PROFILE
        if ((steps & 8191u) == 0) {
            static clock_t _rl_last = 0;
            static uint32_t _rl_start_step = 0;
            static int _rl_on = -1;
            /* SNESRECOMP_INTERP_RATE_LOG (set): log host time per 8192 interpreted steps ([rate] ns/step) (SNESRECOMP_INTERP_PROFILE builds). */
            if (_rl_on < 0) _rl_on = getenv("SNESRECOMP_INTERP_RATE_LOG") ? 1 : 0;
            if (_rl_on == 1) {
                clock_t _now = clock();
                if (_rl_last) {
                    double _ms = 1000.0 * (double)(_now - _rl_last) / CLOCKS_PER_SEC;
                    fprintf(stderr, "[rate] step=%ld pc=$%06X m=%llu 8192 steps in %.1f ms (%.0f ns/step)\n",
                            (long)steps, (unsigned)pc_before,
                            (unsigned long long)cpu->master_cycles, _ms,
                            _ms * 1e6 / 8192.0);
                }
                _rl_last = _now;
                _rl_start_step = (long)steps;
            }
        }
#endif
        /* A COP reached by interpreted game code vectors to the ROM's invalid-
         * interrupt crash loop.  When the opt-in instruction trace is active,
         * report the first few COP arrivals with their immediate predecessor
         * path before that crash loop erases the useful tail of the ring. */
        if (trace && op == 0x02) {
            static int s_cop_reports;
            if (s_cop_reports < 8) {
                s_cop_reports++;
                fprintf(stderr,
                        "[interp_cop] pc=$%06X m=%u x=%u db=$%02X "
                        "sp=$%04X a=$%04X prior:",
                        (unsigned)pc_before, in.mf, in.xf, in.db,
                        in.sp, in.a);
                long _cop_start = itn > 16 ? itn - 16 : 0;
                for (long _ci = _cop_start; _ci < itn; _ci++) {
                    const ITraceEnt *_ce = &ring[_ci & 255];
                    fprintf(stderr, " $%06X/%02X",
                            (unsigned)_ce->pc, _ce->op);
                }
                fputc('\n', stderr);
            }
        }
        /* Focused mode-switch trace (SNESRECOMP_XCE_TRACE=1): every interpreted
         * XCE with pc/frame/e-before — localizes which guest routine leaves the
         * frame in emulation mode when an A/B run splits on the E flag. */
        {
            static int _xt = -1;
            if (_xt < 0) _xt = getenv("SNESRECOMP_XCE_TRACE") ? 1 : 0;
            if (_xt && op == 0xFB) {
                extern int snes_frame_counter;
                /* post-XCE e = pre-XCE carry */
                fprintf(stderr, "[xce] f=%d pc=$%06X e=%d->%d sp=$%04X\n",
                        snes_frame_counter, (unsigned)pc_before,
                        (int)in.e, (int)in.c, (unsigned)in.sp);
            }
        }
        {
            ITraceEnt _e = { pc_before, op };
            if (itn < 8) head[itn] = _e;
            if (trace) ring[itn & 255] = _e;
            itn++;
            extern int snes_frame_counter;
            ITraceRecentEnt *_g =
                &g_itrace_recent[g_itrace_recent_n++ & (ITRACE_RECENT_LEN - 1)];
            _g->pc = pc_before; _g->frame = snes_frame_counter;
            _g->sp = in.sp; _g->op = op; _g->pad = 0;
            if ((pc_before & 0xFFFFFFu) != edge_expect && itn > 1)
                interp_edge_note(edge_from, pc_before,
                                 interp_edge_kind_for_op(edge_op), edge_op,
                                 in.sp);
            edge_from = pc_before & 0xFFFFFFu;
            edge_op = op;
            edge_expect = interp_fallthrough_pc(pc_before, op, in.mf, in.xf);
        }
        /* Env-gated diagnostic (SNESRECOMP_C2WATCH=1): log every interpreted
         * opcode in the menu-blit range $C2:FC40-$C2:FF00 with the live mode
         * bits and the instruction bytes AS THE RECOMP FETCHES THEM through
         * the runtime mapping (cpu_read8). Decisive for the C2 AOT: runtime
         * bytes vs static ROM at addr&0xFFFFF (SDD1 MMC) vs classic LoROM
         * ((bank-0xC0)<<15 | (pc16-0x8000)), and the real entry/mx. Capped
         * at 3000 entries; off by default, zero cost when off. Reads happen
         * outside the bus-timing window (pre-runOpcode), so no cycle effect. */
        static int s_c2w = -1;
        if (s_c2w < 0) s_c2w = getenv("SNESRECOMP_C2WATCH") ? 1 : 0;
        if (s_c2w) {
            static int s_c2w_n = 0;
            if (s_c2w_n < 3000 && pc_before >= 0xC2FC40u &&
                pc_before <= 0xC2FF00u) {
                s_c2w_n++;
                extern int snes_frame_counter;
                uint8_t _r4804 = 0xFF, _r4805 = 0xFF, _r4806 = 0xFF,
                        _r4807 = 0xFF;
                if (g_snes && g_snes->cart && g_snes->cart->sdd1) {
                    _r4804 = sdd1_read(g_snes->cart->sdd1, 0x4804);
                    _r4805 = sdd1_read(g_snes->cart->sdd1, 0x4805);
                    _r4806 = sdd1_read(g_snes->cart->sdd1, 0x4806);
                    _r4807 = sdd1_read(g_snes->cart->sdd1, 0x4807);
                }
                fprintf(stderr,
                        "[c2w] f=%d pc=$%06X m=%u x=%u e=%u db=$%02X "
                        "sp=$%04X a=$%04X b=%02X %02X %02X %02X "
                        "r4804=%02X r4805=%02X r4806=%02X r4807=%02X\n",
                        snes_frame_counter, (unsigned)pc_before,
                        in.mf, in.xf, in.e, in.db, in.sp, in.a, op,
                        (unsigned)cpu_read8(cpu, in.k,
                                            (uint16)(pc_before + 1)),
                        (unsigned)cpu_read8(cpu, in.k,
                                            (uint16)(pc_before + 2)),
                        (unsigned)cpu_read8(cpu, in.k,
                                            (uint16)(pc_before + 3)),
                        _r4804, _r4805, _r4806, _r4807);
            }
        }

        /* DIAGNOSTIC (SNESRECOMP_TRAP_BADPB=1): the interpreter must never
         * step into a program bank this cartridge does not have. For a LoROM
         * image the valid exec banks are $00-$3F, their $80-$BF mirrors, and
         * WRAM $7E/$7F; a PB in $40-$7D or $C0-$FF means a control transfer
         * handed us a corrupted target (e.g. an RTL that popped a garbage
         * return-frame bank byte). Trap the FIRST such step and dump the
         * recent ring — the transfer that produced it is the last few lines.
         * Env-gated so it costs nothing in normal runs. */
        {
            static int _tbp = -1;
            if (_tbp < 0) _tbp = getenv("SNESRECOMP_TRAP_BADPB") ? 1 : 0;
            if (_tbp) {
                uint8_t _pbnk = (uint8_t)((pc_before >> 16) & 0xFF);
                int _valid = (_pbnk <= 0x3F) ||
                             (_pbnk >= 0x80 && _pbnk <= 0xBF) ||
                             (_pbnk == 0x7E || _pbnk == 0x7F);
                if (!_valid) {
                    extern int snes_frame_counter;
                    fprintf(stderr,
                        "[trap-badpb] interp entered PB=$%02X at pc=$%06X "
                        "op=$%02X frame=%d sp=$%04X — corrupted control transfer\n",
                        _pbnk, (unsigned)pc_before, op, snes_frame_counter,
                        (unsigned)in.sp);
                    /* Step history at the trap: this run's entry path
                     * (`head`, always recorded; the 256-entry `ring` only
                     * fills under SNESRECOMP_ITRACE, so total=0 when
                     * untraced), then the always-on global ring, which
                     * spans runs and needs no arming. */
                    itrace_dump(entry_pc24, head, (int)(itn < 8 ? itn : 8),
                                ring, trace ? itn : 0);
                    interp_bridge_dump_recent(512, stderr);
                    fflush(stderr);
                    exit(43);
                }
            }
        }

        /* Subroutine calls: JSR abs (0x20, 3B), JSL (0x22, 4B),
         * JSR (abs,X) (0xFC, 3B). RTS (0x60) / RTL (0x6B) are returns. */
        const int is_call  = (op == 0x20 || op == 0x22 || op == 0xFC);
        const int call_len = (op == 0x22) ? 4 : 3;
        const int is_ret   = (op == 0x60 || op == 0x6B);

        /* Compiled resume: this instruction continues a frame a deadline
         * suspended (see AotResumeRec). It runs compiled from here, through
         * the call bounce below. */
        uint32_t target = 0;
        RecompReturn (*resume_fn)(CpuState *) = NULL;
        uint16_t resume_entry_s = 0;
        uint8_t resume_hrv = 0;
        if (compiled_resume && !s_oracle_interp_only) {
            /* Compiled code just handed this instruction back (a region-paced
             * fallback: unmodeled, MMIO, a pointer it cannot preview). Run it here
             * once; resuming at it again would hand it back again, forever. */
            const int resume_skip = aot_resume_take_handback(pc_before);
            if (s_aot_resume_n && !in.e && !resume_skip) {
                /* A suspended frame continues here (its record's S). */
                while (s_aot_resume_n && in.sp > s_aot_resume[s_aot_resume_n - 1].s)
                    s_aot_resume_n--;
                const AotResumeRec *r = s_aot_resume_n ? &s_aot_resume[s_aot_resume_n - 1] : NULL;
                if (r && in.sp == r->s) {
                    s_aot_resume_n--;
                    if (!r->pc || cpu_dispatch_pc_matches(r->pc, pc_before)) {
                        sync_interp_to_cpu(&in, cpu);
                        resume_fn = cpu_aot_resume_variant(cpu, pc_before, r->fn);
                        if (resume_fn) {
                            /* At a run's first step it is the first
                             * instruction: no IRQ before it, as above. */
                            s_irq_hold = !steps;
                            s_irq_hold_master = cpu->master_cycles;
                            target = pc_before;
                            resume_entry_s = r->entry_s;
                            resume_hrv = r->hrv;
                            s_native_resumes++;
                            goto aot_bounce;
                        }
                    }
                }
            }
        }
        const uint8_t coverage_mx = (uint8_t)((in.mf << 1) | in.xf);
        const uint8_t coverage_e = in.e;
        const uint16_t dp_before = in.dp;
        const uint16_t sp_before = in.sp;
        s_interp_bus_master=0;
        s_interp_bus_cycles=0;
        s_interp_idle_master=0;
        s_ncycles=0;
        s_last_insn.valid=false;
        s_interp_bus_timing_active=1;
        s_access_adr=0;
        /* Optional first-divergence observability: bus callbacks receive only
         * CpuState, while the live interpreter registers normally stay in the
         * local Interp816 struct until a bridge boundary.  Publish the pre-op
         * state so an address write-log can compare the exact store-site
         * registers against AOT.  Completely inert unless explicitly armed. */
        g_interp_wlog_pc24 = pc_before & 0xFFFFFFu;
        if (wlog_state_sync)
            sync_interp_to_cpu(&in, cpu);
        cpu->coprocessor_master_cycles = cpu->master_cycles;
        if (s_interp_pctrace && steps < 4)
            fprintf(stderr, "[pctrace] step=%ld pre-runOpcode pc=%06X\n",
                    steps, (unsigned)pc_before);
        if (g_interp_bridge_pc_hook)
            g_interp_bridge_pc_hook(pc_before & 0xFFFFFFu,
                                    in.mf ? 1 : 0, in.xf ? 1 : 0);
        if (s_idle_poll_count) s_idle_poll_now = bridge_is_idle_poll(pc_before);
        const Interp816 *running_before = s_interp_running;
        s_interp_running = &in;
        const uint8_t i_before = in.i;
        int _cyc = interp816_runOpcode(&in);   /* executes the opcode; pushes/pops frames */
        if (compiled_resume && is_ret)
            aot_resume_note_return(((uint32_t)in.k << 16) | in.pc, in.sp);
        s_interp_running = running_before;
        s_idle_poll_now = 0;
        if (s_interp_pctrace && steps < 4)
            fprintf(stderr, "[pctrace] step=%ld post-runOpcode cyc=%d pc=%02X:%04X\n",
                    steps, _cyc, in.k, in.pc);
        s_interp_bus_timing_active=0;
        if (dtrace && in.dp != dp_before) {
            extern int snes_frame_counter;
            fprintf(stderr,
                    "[interp_d] f=%d pc=$%06X op=$%02X D=$%04X->$%04X "
                    "S=$%04X->$%04X\n",
                    snes_frame_counter, (unsigned)pc_before, (unsigned)op,
                    (unsigned)dp_before, (unsigned)in.dp,
                    (unsigned)sp_before, (unsigned)in.sp);
        }

        /* Guest-time-anchored APU: advance the guest clock + SPC by this opcode's
         * cycles, so the SPC runs continuously during interpreted code (its IPL
         * reaches the $AABB handshake write before the CPU polls it). Mirrors the
         * ref oracle (master = cyc*8 slowROM approx, SPC at the true ratio). Keep
         * g_apu_last_sync_master current so a later AOT bounce's accurate-mode
         * catch-up delta excludes what we already advanced here. */
        if (_cyc <= 0) _cyc = 1;
        if (g_tier2_capture_active) {
            tier2_capture_instruction(pc_before, coverage_mx, coverage_e, (unsigned)_cyc);
            static unsigned checkpoint_opcodes;
            if (!(++checkpoint_opcodes & 16383u)) Tier2CoverageTick(snes_frame_counter);
        }
        {
            unsigned _internal = (unsigned)_cyc > s_interp_bus_cycles
                               ? (unsigned)_cyc - s_interp_bus_cycles : 0;
            uint64_t _master = s_interp_bus_master + (uint64_t)_internal * 6u;
            /* The beam walk below may place a line's HDMA in this instruction. */
            s_last_insn.valid = s_ncycles && s_ncycles <= kBridgeCycleMax &&
                s_cycles[s_ncycles - 1].end == _master;
            if (s_last_insn.valid) {
                s_last_insn.start = cpu->master_cycles;
                s_last_insn.next_pc = ((uint32_t)in.k << 16) | in.pc;
                s_last_insn.n = s_ncycles;
                memcpy(s_last_insn.cycles, s_cycles, s_ncycles * sizeof *s_cycles);
            }
            g_interp_bridge_steps++;
            cpu->cycles        += (uint64_t)_cyc;
            interp816_account(INTERP816_DOMAIN_SCPU, (uint64_t)_cyc);
            cpu->master_cycles += _master;
            if (irq_poll_sees_old_i(op))
                interp_bridge_irq_poll_sampled(cpu, i_before);
#if SNESRECOMP_TIMING_HORIZON
            /* Below the timing horizon: the block's stores, without its calls. */
            const bool _hz_ok = interp_hz_eligible(cpu, _master);
            if (_hz_ok && g_timing_horizon_mode == SNES_TIMING_HORIZON_ON) {
                interp_hz_advance(cpu, _master);
            } else
#endif
            {
#if SNESRECOMP_TIMING_HORIZON
            if (_hz_ok) interp_hz_expect(cpu, _master);
#endif
            /* DRAM refresh tax — shared watermark with the AOT tier's
             * WatchdogCheck charge; see common_cpu_infra.c. */
            snes_refresh_charge();
            cpu->coprocessor_master_cycles = cpu->master_cycles;
            if (g_snes) snes_sync_master_clock(g_snes, cpu->master_cycles);
            if (g_snes && g_snes->cart)
                cart_sync_coprocessors(g_snes->cart, cpu->master_cycles);
#ifdef SNES_COSIM
            /* Shared APU clock (common_rtl.h): the guest-time advance is a
             * per-side clock (master-cycle accounting differs between the
             * interp and compiled models), so under SNES_COSIM_APU_SHARED the
             * SPC is paced ONLY by the HW-touch estimate — identical on both
             * sides of an A/B pair. The opcode's own port access (if any)
             * paces via rtl_accumulate_apu_catchup like compiled code. */
            if (!cosim_apu_shared_clock())
#endif
            {
                /* Guest-time APU, batched (see bridge_apu_flush): accumulate;
                 * convert on APU-port access / ~4096 master / exits. */
                if (rtl_apu_extended_frame_timing() ||
                    !interp_bridge_use_absolute_apu_timeline(
                        rtl_apu_frame_timeline_active(),
                        g_snes && cart_has_sa1(g_snes->cart), false)) {
                    s_apu_pending_master += _master;
                    if (s_apu_pending_master >= bridge_bounce_flush_thresh()) bridge_apu_flush(cpu);
                }
            }
#if SNESRECOMP_TIMING_HORIZON
            if (g_timing_horizon_mode == SNES_TIMING_HORIZON_VERIFY) {
                if (_hz_ok) {
                    g_snes_hz.verify_fast++;
                    interp_hz_check(cpu, pc_before);
                } else {
                    g_snes_hz.verify_slow++;
                }
            }
            interp_hz_recompute(cpu);
#endif
            }
            idle_cost[steps & 63].master = _master;
            idle_cost[steps & 63].step = steps;
            idle_cost[steps & 63].cyc = (uint8_t)_cyc;
            idle_cost[steps & 63].open_bus = cpu->open_bus;
        }

        /* Env-gated per-instruction cycle watch (SNESRECOMP_CYC_WATCH="lo-hi"
         * hex pc24): log the LLE charge components for each interpreted
         * opcode in range, to diff against the AOT block charges and isolate
         * cycle-accounting mismatches (e.g. the C2 blit AOT drift). */
        static int s_cycw = -1;
        static unsigned long s_cycw_lo = 0, s_cycw_hi = 0;
        if (s_cycw < 0) {
            const char *_e = getenv("SNESRECOMP_CYC_WATCH");
            s_cycw = (_e && _e[0] &&
                      sscanf(_e, "%lx-%lx", &s_cycw_lo, &s_cycw_hi) == 2) ? 1 : 0;
        }
        if (s_cycw && pc_before >= s_cycw_lo && pc_before <= s_cycw_hi) {
            extern int snes_frame_counter;
            fprintf(stderr,
                    "[cyc] f=%d pc=$%06X op=$%02X cyc=%d bus_xfers=%u "
                    "bus_master=%llu internal=%u master_delta=%llu now=%llu\n",
                    snes_frame_counter, (unsigned)pc_before, (unsigned)op,
                    _cyc, s_interp_bus_cycles,
                    (unsigned long long)s_interp_bus_master,
                    (unsigned)((unsigned)_cyc > s_interp_bus_cycles
                                   ? (unsigned)_cyc - s_interp_bus_cycles : 0),
                    (unsigned long long)(s_interp_bus_master +
                        (uint64_t)((unsigned)_cyc > s_interp_bus_cycles
                                       ? (unsigned)_cyc - s_interp_bus_cycles
                                       : 0) * 6u),
                    (unsigned long long)cpu->master_cycles);
        }

        if (auto_quiescent &&
            (progress_write_epoch != g_interp_bridge_write_epoch ||
             progress_dynamic_epoch != s_interp_dynamic_progress_epoch)) {
            progress_write_epoch=g_interp_bridge_write_epoch;
            progress_dynamic_epoch=s_interp_dynamic_progress_epoch;
            /* Flush accumulated SPC time on every progress checkpoint so the
             * SPC700 keeps pace during boot handshakes (Star Ocean: SPC700
             * upload → poll $2140 for response).  Without this the SPC only
             * advances at port accesses and threshold crossings, which may
             * leave it frozen during long code sequences. */
            bridge_apu_flush(cpu);
            steps=0;
        }

        /* WAI: halt until the host delivers NMI/IRQ. Without this yield the
         * next opcode runs immediately (waiting is never consulted), so games
         * that STZ $4200 / install a temp NMI hook / STA $4200=$81 / WAI
         * restore the old hook before the custom NMI can run (Metal Warriors
         * LucasArts logo at $00:B7A3). Resume PC is the instruction after WAI.
         * Only yield from scheduler/quiescent runs — never from a host
         * interrupt handler (stop_on_rti), where nested delivery isn't set up. */
        if (in.waiting) {
            in.waiting = false;
            if (auto_quiescent || yield_pc || (stop_on_rti && s_lle_master_deadline)) {
                lle_resume_set(((uint32_t)in.k << 16) | in.pc, INTERP_RESUME_SITE_WAI, in.sp);
                s_lle_wai_yield = 1;
                sync_interp_to_cpu(&in, cpu);
                bridge_apu_flush(cpu);
                return 1;
            }
        }

        /* A host-invoked architectural interrupt handler is paired with the
         * real interrupt frame pushed by cpu_push_interrupt_frame(). Its RTI
         * is the host boundary, just as RTS/RTL crossing the entry watermark
         * is for an ordinary subroutine. The interpreter has already popped
         * P/PC/PB here; host control flow deliberately discards guest PC/PB.
         * Do not continue interpreting at the placeholder return address. */
        if (stop_on_rti && op == 0x40) {
            lle_resume_set(((uint32_t)in.k << 16) | in.pc, INTERP_RESUME_SITE_EXTERNAL, in.sp);
            sync_interp_to_cpu(&in, cpu);
            bridge_apu_flush(cpu);
            return 1;
        }

        /* Resolved-landing capture (Phase 2 manifest): the PC reached after
         * the FIRST opcode. When entered at an indirect JMP/JML (the
         * unresolved-IndirectGoto tier-down), this is the dynamically resolved
         * target — the actual entry to record, not the JMP site. For a direct
         * dispatch target the caller already knows the entry and ignores it. */
        if (steps == 0 && out_landing)
            *out_landing = ((uint32_t)in.k << 16) | in.pc;

        /* In-bridge goto-gap sighting: an indirect JMP/JML's dynamically
         * resolved landing with no compiled variant — task entry points and
         * jump-table targets a minimal cfg hasn't named yet. JMP arrivals are
         * never bounced (no return-frame contract), so without this record
         * they leave no trail at all. JMP (abs)=$6C, JMP (abs,X)=$7C,
         * JML [abs]=$DC. */
        if (op == 0x6C || op == 0x7C || op == 0xDC) {
            const uint32_t landing = ((uint32_t)in.k << 16) | in.pc;
            sync_interp_to_cpu(&in, cpu);   /* live (m,x) for the probe */
            if (!cpu_dispatch_has_entry(cpu, landing))
                tier2_record(pc_before, landing, tier2_entry_mx(cpu),
                             TIER2_KIND_GOTO_GAP, 2);
        }

        if (is_call) {
            /* The interp just pushed the real hardware return frame (return-1)
             * and set pc to the target. If the target has a compiled body for
             * the current (m,x), run it compiled. */
            sync_interp_to_cpu(&in, cpu);          /* expose (m,x) + frame to AOT */
            target = ((uint32_t)in.k << 16) | in.pc;
            /* Cooperative-scheduler (yield_pc) mode bounces too (fiber-free
             * rich-LLE, docs/LLE_SCHEDULER.md): a bounced body that reaches a
             * yield primitive no longer corrupts the paired-call stack — its
             * LLE-aware hle stub arms the yield unwind and the sentinel below
             * brings control back here, where we resume interpreting the real
             * coroutine switch. SNESRECOMP_LLE_BOUNCE=0 restores the
             * interpret-everything behavior (A/B differential lever). */
            const int bounce_ok =
                (!yield_pc || lle_yield_bounce_enabled()) &&
                !lle_bounce_target_excluded(target) && !s_oracle_interp_only &&
                !(s_oracle_exclude && s_oracle_exclude == interp_bridge_oracle_key(cpu, target)) &&
                oracle_allowed(interp_bridge_oracle_key(cpu, target));
            const int has_body  = cpu_dispatch_has_entry(cpu, target);
            if (has_body && g_interp_bridge_oracle_candidate)
                g_interp_bridge_oracle_candidate(interp_bridge_oracle_key(cpu, target));
            if (bounce_ok && has_body) {
                /* Paired-call ABI: the interp already pushed the return frame, so
                 * run the target with hrv=frame_size and let its RTS/RTL
                 * HOST-RETURN to us (frame popped, S restored to pre-call). We
                 * then resume interpreting at the return address. Using the
                 * dispatch ABI (cpu_dispatch_pc, hrv=0) instead would re-dispatch
                 * on the popped return addr — and over-pop whenever that addr is
                 * itself a registered function entry (e.g. $90:EB55 sub_90EB55
                 * right after HandleChargingBeamGfxAudio's JSR), the Samus-draw
                 * +2 leak. frame: JSL(0x22)=3, JSR/JSR(abs,X)=2.
                 * A compiled resume joins here with the frame's own size. */
              aot_bounce:;
                const uint8_t _fs = resume_fn ? resume_hrv : (op == 0x22) ? 3 : 2;
                uint16_t _sp_pre = in.sp;
                /* Compiled body paces its own APU (RtlApuRead/Write); un-suppress
                 * the per-touch catch-up for its duration, then restore the
                 * PRE-CALL value (not literal 1 — under the co-sim shared APU
                 * clock the flag is 0 for the whole bridge run and must stay 0). */
                /* Optimization (NOT the turbo-wedge fix — that is the raster-IRQ
                 * decoupling in the game main loop): bring the SPC roughly current
                 * for the compiled body without taking the APU lock on every
                 * bounce. Yield-mode rich-LLE bounces fire thousands of times per
                 * frame (scheduler tick → compiled task body → yield → repeat); an
                 * unconditional flush here is RtlApuLock + a real snes_catchupApu
                 * against the audio thread EVERY bounce — redundant lock traffic in
                 * the same contention class as the fixed per-opcode-lock crawl.
                 * Flush only once the interp has banked ~one output sample of
                 * pending SPC time (>= 4096 master, the same threshold the periodic
                 * batch flush at the accumulate site uses); below that the
                 * staleness the body sees is < 1 sample and its own first port
                 * touch (rtl_accumulate_apu_catchup) closes it. Interp APU-port
                 * accesses still flush unconditionally (bridge_bus_*), so the
                 * correctness-critical upload/handshake reads stay exact. The
                 * pending is a static that persists across the bounce, so no SPC
                 * time is dropped — only deferred to the next real flush. (No-op
                 * under SNES_COSIM_APU_SHARED: pending never accumulates there, so
                 * the co-sim gates are unaffected.) */
                if (s_apu_pending_master >= bridge_bounce_flush_thresh())
                    bridge_apu_flush(cpu);
                int _apu_drv = g_interp_apu_driving;
                g_interp_apu_driving = 0;
                int _saved_bounce_base = s_interp_bounce_recomp_base;
                int _saved_bounce_owner = s_interp_bounce_owner_depth;
                s_interp_bounce_recomp_base = g_recomp_stack_top;
                s_interp_bounce_owner_depth = s_interp_bridge_depth;
                g_interp_bridge_bounces++;
                if (g_interp_bridge_bounce_hook)
                    g_interp_bridge_bounce_hook(target & 0xFFFFFFu,
                                                cpu->m_flag ? 1 : 0,
                                                cpu->x_flag ? 1 : 0);
                s_lle_next_unwind_is_deadline = 0;
                interp_edge_note(pc_before, target, INTERP_EDGE_AOT_CALL, op,
                                 (uint16_t)_sp_pre);
                g_interp_wlog_pc24 = 0;
                if (g_interp_bridge_oracle_collect)
                    g_interp_bridge_oracle_collect(interp_bridge_oracle_key(cpu, target));
                if (!resume_fn && g_interp_bridge_oracle_call)
                    g_interp_bridge_oracle_call(cpu, target, _fs);
                cpu_trace_event(cpu, target, CPU_TR_AOT_ENTER, _fs, resume_fn != NULL);
                RecompReturn _air = resume_fn
                    ? cpu_dispatch_resume_paired(cpu, target, resume_entry_s, _fs, resume_fn)
                    : cpu_dispatch_pc_paired(cpu, target, _fs);
                if (s_apu_pending_master) {
                    snes_refresh_charge();
                    cpu_aot_instruction_boundary(cpu);
                }
                s_interp_bounce_owner_depth = _saved_bounce_owner;
                s_interp_bounce_recomp_base = _saved_bounce_base;
                g_interp_apu_driving = _apu_drv;
                /* The beam to the end of the compiled run, as the interpreter
                 * leaves it after each of its own instructions: a slice that
                 * ends here (a deadline) hands the host a current beam, which
                 * the host's beam-gated events (auto-joypad read) read. */
                if (g_snes) snes_sync_master_clock(g_snes, cpu->master_cycles);
                sync_cpu_to_interp(cpu, &in);
                if (_ibrw)
                    fprintf(stderr, "[ibr] call op=$%02X pc=$%06X -> $%06X "
                            "sp_pre=$%04X aot_ret=%d sp_post=$%04X\n",
                            op, (unsigned)pc_before, (unsigned)target,
                            (unsigned)_sp_pre, (int)_air, (unsigned)in.sp);
                /* Sequential code and inline arguments advance the 16-bit
                 * PC within the caller's program bank. */
                const uint32_t ret = resume_fn
                    ? aot_resume_return_pc(cpu, resume_entry_s, _fs, pc_before)
                    : (pc_before & 0xFF0000u) |
                      ((pc_before + (uint32_t)call_len +
                        (uint32_t)cpu_dispatch_inline_arg_bytes(target)) & 0xFFFFu);
                cpu_trace_event(cpu, s_lle_unwind_active ? s_lle_unwind_pc24 : ret,
                                CPU_TR_AOT_EXIT, _air != RECOMP_RETURN_NORMAL,
                                resume_fn != NULL);
                if (_air == RECOMP_RETURN_NORMAL)
                    aot_resume_note_return(ret, in.sp);
                edge_expect = ret;
                if (_air != RECOMP_RETURN_NORMAL) {
                    if (s_lle_unwind_active) {
                        if (s_lle_unwind_is_deadline) {
                            /* A deadline returns to the scheduler host, not
                             * the immediate bounce owner. Clearing it in a
                             * nested gap lets its compiled caller continue
                             * with inner guest frames still on the stack.
                             * Preserve the sentinel through every gap; only
                             * the frame that owns the deadline publishes the
                             * suspended PC (lle_deadline_unwind_end). */
                            lle_deadline_unwind_end(yield_pc, stop_on_rti, in.sp);
                            sync_interp_to_cpu(&in, cpu);
                            bridge_apu_flush(cpu);
                            return 1;
                        }
                        if (s_lle_unwind_owner_depth == s_interp_bridge_depth) {
                            static int s_yield_stack_diag = -1;   /* read once: every yield unwind passes here */
                            if (s_yield_stack_diag < 0)
                                /* SNESRECOMP_YIELD_STACK_DIAG (set): from frame 5390 on, log each consumed yield unwind ([yield_stack] bounce target, SP before/after, resume PC). */
                                s_yield_stack_diag = getenv("SNESRECOMP_YIELD_STACK_DIAG") != NULL;
                            if (s_yield_stack_diag &&
                                snes_frame_counter >= 5390) {
                                fprintf(stderr,
                                        "[yield_stack] frame=%d bounce=$%06X "
                                        "sp_pre=$%04X sp_unwind=$%04X "
                                        "resume=$%06X\n",
                                        snes_frame_counter, (unsigned)target,
                                        (unsigned)_sp_pre, (unsigned)in.sp,
                                        (unsigned)s_lle_unwind_pc24);
                            }
                            /* Fiber-free yield: the bounced body reached a
                             * yield primitive; its stub unwound the host
                             * stack to here. Consume the request and resume
                             * interpreting at the primitive's REAL ROM entry
                             * — cpu is exactly as the compiled callsite left
                             * it (JSR frame pushed for JSR-reached
                             * primitives), so the interpreted coroutine
                             * switch runs byte-exact. */
                            resume_ring_note(INTERP_RESUME_SITE_YIELD_UNWIND,
                                             INTERP_RESUME_KIND_UNWIND_CONSUME,
                                             pc_before, s_lle_unwind_pc24,
                                             cpu->S);
                            s_lle_unwind_active = 0;
                            s_lle_unwind_owner_depth = 0;
                            s_lle_unwind_is_deadline = 0;
                            sync_cpu_to_interp(cpu, &in);
                            /* A compiled non-local return may have consumed
                             * this finite interpreter owner's own call frame.
                             * Apply the same return-past-entry boundary as an
                             * interpreted RTS/RTL before following its popped
                             * PC. Scheduler/interrupt owners retain their
                             * existing continuation rules. */
                            if (!yield_pc && !stop_on_rti &&
                                (uint16_t)in.sp > s_enter) {
                                if (out_return_pc)
                                    *out_return_pc = s_lle_unwind_pc24;
                                sync_interp_to_cpu(&in, cpu);
                                bridge_apu_flush(cpu);
                                return 1;
                            }
                            in.k  = (uint8)((s_lle_unwind_pc24 >> 16) & 0xFF);
                            in.pc = (uint16)(s_lle_unwind_pc24 & 0xFFFF);
                            interp_edge_note(pc_before, s_lle_unwind_pc24,
                                             INTERP_EDGE_EXTERNAL, op, in.sp);
                            edge_expect = s_lle_unwind_pc24 & 0xFFFFFFu;
                            if (_ibrw)
                                fprintf(stderr, "[ibr] yield-unwind -> $%06X "
                                        "sp=$%04X yield_pc=$%06X sched=%d "
                                        "depth=%d\n",
                                        (unsigned)s_lle_unwind_pc24,
                                        (unsigned)in.sp,
                                        (unsigned)yield_pc,
                                        s_lle_sched_depth,
                                        s_interp_bridge_depth);
                            continue;
                        }
                        /* Nested non-scheduler frame during an active yield
                         * unwind: end this frame; the tier helper that owns
                         * it re-emits the sentinel into its compiled caller
                         * so the unwind keeps propagating. */
                        sync_interp_to_cpu(&in, cpu);
                        return 1;
                    }
                    /* SKIP_1 normally means the bounced AOT root's guest
                     * return frame was already consumed. When S remains at or
                     * below this interpreter's entry watermark, the
                     * interpreter is that root's caller: consume the single
                     * host-frame skip and resume at the post-call
                     * continuation. This is the mixed-tier equivalent of a
                     * generated caller receiving SKIP_1 and returning NORMAL
                     * after skipping its body.
                     *
                     * SKIP_2+, or even SKIP_1 after S crossed above this
                     * interpreter's watermark, belongs to an ancestor outside
                     * this interpreter frame. Preserve that non-local return
                     * instead of resuming at ret. */
                    const int _skip_crossed_owner =
                        interp_owner_crossed(in.sp);
                    if (_air != RECOMP_RETURN_SKIP_1 ||
                        _skip_crossed_owner) {
                        if (yield_pc) {
                            /* Nothing outside a scheduler frame can consume a
                             * multi-level skip: it IS the outermost guest
                             * program. Reporting the frame complete resumes
                             * the next one at a stale PC over a half-unwound
                             * stack. Bail contained instead, so the host sees
                             * a failed frame rather than a wrong one. */
                            static int s_ynlr_logged = 0;
                            if (s_ynlr_logged < 8) {
                                s_ynlr_logged++;
                                fprintf(stderr, "[interp_bridge] yield-mode NLR "
                                        "exit (non-unwind) _air=%d target=$%06X "
                                        "frame=%d site=$%06X sp_pre=$%04X "
                                        "sp=$%04X s_enter=$%04X - contained bail\n",
                                        (int)_air, (unsigned)target,
                                        snes_frame_counter, (unsigned)pc_before,
                                        (unsigned)_sp_pre, (unsigned)in.sp,
                                        (unsigned)s_enter);
                            }
                            sync_interp_to_cpu(&in, cpu);
                            bridge_apu_flush(cpu);
                            return 0;
                        }
                        sync_interp_to_cpu(&in, cpu);
                        /* A nested non-scheduler tier run belongs to a compiled
                         * caller. Preserve SKIP_N so that caller can unwind the
                         * host frame whose guest epilogue was already consumed.
                         * Top-level scheduler runs retain their contained boolean
                         * completion contract. */
                        if (!yield_pc && s_interp_bridge_depth > 1)
                            return (int)_air + 2;
                        return 1;
                    }
                }
                /* An RTS returns in the program bank in effect when it ran,
                 * which the callee may have changed by JML (in.k holds it
                 * from the sync above); an RTL's comes from its frame. */
                if (_fs == 3) in.k = (uint8)((ret >> 16) & 0xFF);
                in.pc = (uint16)(ret & 0xFFFF);
                edge_expect = ((uint32_t)in.k << 16) | in.pc;
                /* Resume-task mode: a successful bounce is forward progress
                 * (incl. a bounced yield that just slept a frame on its fiber);
                 * the cap should only catch interp-side wedges, not bound the
                 * resumed task's lifetime. */
                if (reset_cap_on_bounce) steps = 0;
            } else {
                /* No compiled variant for the live (m,x) → keep interpreting
                 * into the target (coverage-gap path). Recorded independent
                 * of bounce POLICY (a bounce-off harvest soak must still see
                 * gaps) but only for genuine gaps — never for targets that
                 * have a body and merely weren't bounced. */
                if (!has_body)
                    tier2_record(pc_before, target, tier2_entry_mx(cpu),
                                 TIER2_KIND_CALL_GAP, 2);
                if (_ibrw)
                    fprintf(stderr, "[ibr] call op=$%02X pc=$%06X -> $%06X "
                            "(interp into target) sp=$%04X\n",
                            op, (unsigned)pc_before, (unsigned)target, (unsigned)in.sp);
            }
            continue;
        }

        /* Host-invoked interrupt handlers (stop_on_rti) must NOT use the
         * RTS/RTL-past-s_enter watermark. Games commonly switch to a private
         * NMI/IRQ stack (TCS to a higher S) and JSR helpers there; the first
         * RTS on that stack would look like "returned past entry" and abort
         * the handler mid-flight — leaving re-entrancy guards stuck (Metal
         * Warriors: TSB $12=#$8000, never TRB) and DMA queues unserviced.
         * Interrupt runs exit only on the architectural RTI below. */
        if (is_ret && !yield_pc && !stop_on_rti) {
            if (_ibrw)
                fprintf(stderr, "[ibr] ret  op=$%02X pc=$%06X sp=$%04X "
                        "(s_enter=$%04X exit=%d)\n",
                        op, (unsigned)pc_before, (unsigned)in.sp,
                        (unsigned)s_enter, (int)((uint16_t)in.sp > s_enter));
            if ((uint16_t)in.sp > s_enter) {
                /* The interpreted routine returned past its entry depth. */
                if (out_return_pc)
                    *out_return_pc = ((uint32_t)in.k << 16) | in.pc;
                sync_interp_to_cpu(&in, cpu);
                bridge_apu_flush(cpu);
                return 1;
            }
        }
    }

    /* Step cap hit — contained bail. Sync so observable state is consistent;
     * the caller treats a 0 return as "gap not cleanly resolved". */
    {
        static int s_cap_reports;
        if (s_cap_reports < 32) {
            const uint32_t last_pc = ((uint32_t)in.k << 16) | in.pc;
            s_cap_reports++;
            fprintf(stderr,
                    "[interp_cap] entry=$%06X last=$%06X op=$%02X "
                    "m=%u x=%u db=$%02X sp=$%04X a=$%04X flag=$%02X\n",
                    (unsigned)entry_pc24, (unsigned)last_pc,
                    bridge_bus_read(cpu, last_pc), in.mf, in.xf, in.db,
                    in.sp, in.a,
                    yield_pc ? bridge_bus_read(cpu, yield_flag_addr) : 0);
            fprintf(stderr,                    "[interp_cap] head:");
            for (int hi = 0; hi < 8 && hi < itn; hi++)
                fprintf(stderr, " $%06X/%02X", (unsigned)head[hi].pc,
                        head[hi].op);
            fputc('\n', stderr);
            /* The step ring holds only the spin by now; the folded edge
             * ring still holds the transfers that led into it. */
            fprintf(stderr, "[interp_cap] edges:");
            for (uint64_t ei = g_interp_edges_n > 8 ? g_interp_edges_n - 8 : 0;
                 ei < g_interp_edges_n; ei++) {
                const InterpEdge *e =
                    &g_interp_edges[ei & (INTERP_EDGE_RING_LEN - 1)];
                fprintf(stderr, " $%06X>$%06X(%s x%u)",
                        (unsigned)e->from_pc24, (unsigned)e->to_pc24,
                        interp_bridge_edge_kind_name(e->kind),
                        (unsigned)e->count);
            }
            fputc('\n', stderr);

        }
    }
idle_replay_step_cap:
    if (trace) {
        itrace_dump(entry_pc24, head, (int)(itn < 8 ? itn : 8), ring, itn);
        interp_bridge_dump_recent_edges(64, stderr);
        interp_bridge_dump_resume_ring(32, stderr);
    }
    /* Save the current PC so the frame driver can resume from where the
     * interpreter left off, rather than restarting at the RESET vector.
     * Without this, a step-cap bail during a vblank-poll or SPC-handshake
     * loop causes the game to re-enter boot code every frame, stalling
     * at $C8F425/$C085CD forever.
     *
     * CRITICAL: skip this for interrupt handlers (stop_on_rti). If an NMI
     * or IRQ handler hits the step cap mid-execution, saving its PC as the
     * resume point causes the main bridge to resume INSIDE the handler on
     * the next frame — creating an infinite loop of NMI→step-cap→NMI.
     * Interrupt handlers must complete (RTI) or be discarded entirely;
     * the caller (so_rtl.c) saves/restores the CPU stack to handle bail. */
    if (!stop_on_rti)
        lle_resume_set(((uint32_t)in.k << 16) | in.pc, INTERP_RESUME_SITE_STEP_CAP, in.sp);
    sync_interp_to_cpu(&in, cpu);
    bridge_apu_flush(cpu);
    /* Post-sync diagnostic: decode the instruction at step-cap PC */
    {
        static uint32_t s_last_diag_pc;
        uint32_t pc24 = ((uint32_t)in.k << 16) | in.pc;
        if (pc24 != s_last_diag_pc) {
            s_last_diag_pc = pc24;
            uint8_t op = bridge_bus_read(cpu, pc24);
            fprintf(stderr, "[diag] PC=$%06X op=$%02X m=%u x=%u db=$%02X a=$%04X x16=$%04X y16=$%04X sp=$%04X\n",
                    (unsigned)pc24, (unsigned)op, (unsigned)in.mf, (unsigned)in.xf,
                    (unsigned)in.db, (unsigned)in.a, (unsigned)in.x, (unsigned)in.y, (unsigned)in.sp);
            if (op == 0xCD) { /* CMP abs */
                uint8_t lo = bridge_bus_read(cpu, pc24 + 1);
                uint8_t hi8 = bridge_bus_read(cpu, pc24 + 2);
                uint16_t addr16 = (uint16_t)lo | ((uint16_t)hi8 << 8);
                uint8_t memval = cpu_read8(cpu, in.db, addr16);
                fprintf(stderr, "  -> CMP $%04X mem=$%02X\n",
                        (unsigned)addr16, (unsigned)memval);
            }
        }
    }
#ifdef SNESRECOMP_INTERP_PROFILE
    { extern uint64_t g_interp_total_steps;
      g_interp_total_steps += (uint64_t)(steps > 0 ? steps : 0); }
#endif
    return 0;
}


/* ── interpreter attribution scope ────────────────────────────────────────
 *
 * Every bridge run pushes a synthesized name (interp@$XXXXXX, the entry PC)
 * onto the recomp call stack and installs it as g_last_recomp_func for the
 * run's duration. The debug server's write rings (VramTraceEntry.func/stack,
 * OamWriteEntry.func) copy those at write time, so without this an
 * interpreted write is attributed to the stale enclosing AOT frame — or, in
 * a whole-program-LLE port, to nothing at all. The entry PC is the useful
 * identity: it is the exact guest continuation being interpreted, which may
 * be inside a function. This scope is not a compiled return target. Nested
 * calls that bounce to compiled
 * bodies push their own names over this one, so only still-interpreted
 * depth stays attributed to the bridge entry.
 *
 * Names are interned in a fixed open-addressed table: RecompStackPush keeps
 * the pointer, not a copy, so it must outlive the run. When a name has no
 * room a shared static name is returned rather than evicting — attribution
 * degrades to "some interpreted code", never to a dangling pointer.
 *
 * The table does fill: a frame driver that ends slices mid-routine enters
 * the interpreter at whatever instruction the slice stopped on, so the
 * distinct entry pcs grow with play (FFMQ filled all 4096 slots in about
 * 500 frames). Probing is therefore bounded. An unbounded probe walked the
 * whole full table on every entry at a new pc, about 5% of FFMQ's host time.
 * Insertion and lookup share the bound, so every interned name stays
 * findable.
 */
extern const char *g_last_recomp_func; /* common_cpu_infra.c */

#define INTERP_SCOPE_BITS 12u
#define INTERP_SCOPE_NAMES (1u << INTERP_SCOPE_BITS)
#define INTERP_SCOPE_PROBES 16u
static char s_interp_scope_names[INTERP_SCOPE_NAMES][20];
static uint32_t s_interp_scope_pc[INTERP_SCOPE_NAMES];
static uint8_t s_interp_scope_used[INTERP_SCOPE_NAMES];

static const char *interp_scope_name(uint32_t pc24) {
    pc24 &= 0xFFFFFFu;
    /* Top bits of the product: its low bits depend only on the pc's low bits,
     * so every bank's copy of an offset would share a home slot. */
    uint32_t h = (pc24 * 2654435761u) >> (32u - INTERP_SCOPE_BITS);
    for (uint32_t probe = 0; probe < INTERP_SCOPE_PROBES; probe++) {
        uint32_t slot = (h + probe) & (INTERP_SCOPE_NAMES - 1u);
        if (!s_interp_scope_used[slot]) {
            s_interp_scope_used[slot] = 1;
            s_interp_scope_pc[slot] = pc24;
            snprintf(s_interp_scope_names[slot],
                     sizeof(s_interp_scope_names[slot]),
                     "interp@$%06X", (unsigned)pc24);
            return s_interp_scope_names[slot];
        }
        if (s_interp_scope_pc[slot] == pc24)
            return s_interp_scope_names[slot];
    }
    return "interp@(table full)";
}

/* Wrapper: mark the interp tier as APU-driving for the whole run (nesting-safe
 * save/restore) so rtl_accumulate_apu_catchup skips the per-touch synthetic
 * estimate — the core advances the SPC per opcode instead. */
static int interp_bridge_run_ex2(CpuState *cpu, uint32_t entry_pc24,
                                 uint16_t s_exit, uint32_t *out_landing,
                                 uint32_t *out_return_pc,
                                 uint32_t yield_pc, uint16_t yield_flag_addr,
                                 uint8_t yield_flag_value,
                                 int reset_cap_on_bounce,
                                 const uint32_t *stop_pcs, int n_stop,
                                 int stop_on_rti) {
    snes_timing_horizon_invalidate();
    g_cpu_aot_master_credit_hook = bridge_aot_credit_master;
    g_cpu_aot_instruction_boundary_hook = bridge_aot_boundary_hook;
    int _saved = g_interp_apu_driving;
#ifdef SNES_COSIM
    /* Shared APU clock: leave the flag clear so interpreted HW touches pace
     * the SPC through the same per-touch path compiled code uses. */
    if (!cosim_apu_shared_clock())
#endif
    g_interp_apu_driving = 1;
    if (yield_pc) s_lle_sched_depth++;
    const int _saved_irq_owner_depth = s_lle_irq_owner_depth;
    if (stop_on_rti && !yield_pc && s_interp_bridge_depth == 0 && s_lle_master_deadline)
        s_lle_irq_owner_depth = 1;
    const uint32_t _saved_sched_yield_pc    = s_sched_yield_pc;
    const uint16_t _saved_sched_flag_addr   = s_sched_yield_flag_addr;
    const uint8_t  _saved_sched_flag_value  = s_sched_yield_flag_value;
    if (yield_pc && yield_pc != 0xFFFFFFFEu) {
        s_sched_yield_pc         = yield_pc;
        s_sched_yield_flag_addr  = yield_flag_addr;
        s_sched_yield_flag_value = yield_flag_value;
    }
    const uint16_t _saved_owner_exit_s = s_interp_owner_exit_s;
    const int _saved_owner_exit_valid = s_interp_owner_exit_valid;
    const int _saved_owner_is_scheduler = s_interp_owner_is_scheduler;
    s_interp_owner_exit_s = s_exit;
    s_interp_owner_exit_valid = 1;
    s_interp_owner_is_scheduler = yield_pc != 0;
    s_interp_bridge_depth++;
    /* Attribution scope (see interp_scope_name above). Saved/restored rather
     * than assumed clean: a bounce chain re-enters this wrapper with an AOT
     * name installed, and that name must come back on our exit. */
    const char *_saved_func = g_last_recomp_func;
    const char *_scope_name = interp_scope_name(entry_pc24);
    g_last_recomp_func = _scope_name;
    RecompStackPushInterpreter(_scope_name);
    int _r = _interp_run_core(cpu, entry_pc24, s_exit, out_landing,
                              out_return_pc, yield_pc,
                              yield_flag_addr, yield_flag_value,
                              reset_cap_on_bounce, stop_pcs, n_stop,
                              stop_on_rti);
    g_interp_wlog_pc24 = 0;  /* control returns to compiled code */
    RecompStackPop();
    g_last_recomp_func = _saved_func;
    s_interp_bridge_depth--;
    s_lle_irq_owner_depth = _saved_irq_owner_depth;
    s_interp_owner_exit_s = _saved_owner_exit_s;
    s_interp_owner_exit_valid = _saved_owner_exit_valid;
    s_interp_owner_is_scheduler = _saved_owner_is_scheduler;
    s_sched_yield_pc         = _saved_sched_yield_pc;
    s_sched_yield_flag_addr  = _saved_sched_flag_addr;
    s_sched_yield_flag_value = _saved_sched_flag_value;
    if (yield_pc) {
        s_lle_sched_depth--;
        /* A pending yield unwind must have been consumed by this frame's
         * bounce site; anything still armed here would mis-fire on a later
         * unrelated non-NORMAL return. Contained: clear + log. */
        if (s_lle_unwind_active) {
            s_lle_unwind_active = 0;
            s_lle_unwind_owner_depth = 0;
            s_lle_unwind_is_deadline = 0;
            s_lle_next_unwind_is_deadline = 0;
            fprintf(stderr, "[interp_bridge] stale LLE yield unwind cleared "
                    "at scheduler exit (pc=$%06X)\n",
                    (unsigned)s_lle_unwind_pc24);
        }
    }
    g_interp_apu_driving = _saved;
    return _r;
}

/* Public entry: exit watermark = the current stack depth (the routine is
 * entered balanced at cpu->S). */
int interp_bridge_run(CpuState *cpu, uint32_t entry_pc24) {
    return interp_bridge_run_ex2(cpu, entry_pc24, cpu->S, NULL, NULL,
                                 0, 0, 0, 0, NULL, 0, 0);
}

/* Save-state task resume: interpret a suspended task from its recorded yield
 * return address (an arbitrary mid-function guest PC) with a caller-supplied
 * base-stack watermark. Calls bounce to compiled bodies via the paired ABI —
 * including the yield HLEs, which suspend the hosting fiber exactly like the
 * compiled path. Returns 1 when the task's top-level RTS unwinds past
 * task_base_s (task finished), 0 on a step-cap wedge bail. The cap resets on
 * every successful bounce, so it bounds interp-side wedges, not task life. */
int interp_bridge_resume_task(CpuState *cpu, uint32_t resume_pc24,
                              uint16_t task_base_s,
                              const uint32_t *stop_pcs, int n_stop) {
    return interp_bridge_run_ex2(cpu, resume_pc24, task_base_s, NULL, NULL,
                                 0, 0, 0, 1, stop_pcs, n_stop, 0);
}

/* Faithful LLE of an infinite cooperative-scheduler loop: run the real guest
 * scheduler under interp816 from entry_pc24, dispatching its tasks (which bounce
 * to compiled bodies via the paired ABI), and yield after one frame's slot walk
 * — when the loop reaches yield_pc (its vblank-wait spin) with the flag at
 * flag_addr cleared. Replaces a hand-written C scheduler HLE with the actual
 * ROM code. Returns 1 on clean yield, 0 on step-cap bail. */
int interp_bridge_run_scheduler(CpuState *cpu, uint32_t entry_pc24,
                                uint32_t yield_pc, uint16_t flag_addr) {
    return interp_bridge_run_loop(cpu, entry_pc24, yield_pc, flag_addr, 0);
}

int interp_bridge_run_loop(CpuState *cpu, uint32_t entry_pc24,
                           uint32_t yield_pc, uint16_t flag_addr,
                           uint8_t flag_value) {
    return interp_bridge_run_ex2(cpu, entry_pc24, cpu->S, NULL, NULL, yield_pc,
                                 flag_addr, flag_value, 0, NULL, 0, 0);
}

#ifdef SNESRECOMP_INTERP_PROFILE
extern uint64_t bridgeq_prof_calls;
extern double bridgeq_prof_ms;
#endif
int interp_bridge_run_until_quiescent(CpuState *cpu, uint32_t entry_pc24) {
#ifdef SNESRECOMP_INTERP_PROFILE
    { clock_t _t0 = clock();
      bridgeq_prof_calls++;
      int _r = interp_bridge_run_ex2(cpu, entry_pc24, cpu->S, NULL, NULL,
                                     0xFFFFFFFEu, 0, 0, 0, NULL, 0, 0);
      bridgeq_prof_ms += 1000.0 * ((double)(clock() - _t0)) / CLOCKS_PER_SEC;
      return _r; }
#endif
    return interp_bridge_run_ex2(cpu, entry_pc24, cpu->S, NULL, NULL,
                                 0xFFFFFFFEu, 0, 0, 0, NULL, 0, 0);
}

int interp_bridge_run_interrupt(CpuState *cpu, uint32_t entry_pc24) {
    /* Always-on per-frame tally. This is the single choke point every host
     * runs an architectural interrupt handler through, so counting here
     * cannot miss a delivery the way a per-host hook would. */
    ppudma_note_interrupt(g_snes && g_snes->inNmi);
    return interp_bridge_run_ex2(cpu, entry_pc24, cpu->S, NULL, NULL,
                                 0, 0, 0, 0, NULL, 0, 1);
}

/* ── tier-down entry (called from generated indirect-dispatch defaults) ───── */

extern int snes_frame_counter;

static long s_tier_hits = 0;
long interp_tier_hit_count(void) { return s_tier_hits; }

/* Aggregate tier-2 coverage stats for the interp_stats TCP command. */
void interp_tier2_stats(int *sites, unsigned long long *clean,
                        unsigned long long *bail);

/* Count each coverage-gap tier-down. The value is exposed through structured
 * coverage manifests and tests; runtime execution does not print per-hit
 * diagnostics. */
static void interp_tier_note(uint32_t target_pc24) {
    (void)target_pc24;
    ++s_tier_hits;
#if SNESRECOMP_QA_STOP_ON_MISS
    fprintf(stderr, "[execution_mode] qa-stop: uncompiled target $%06X\n",
            (unsigned)target_pc24);
    exit(2);
#endif
}

/* Optional bounded coverage observations. Completion is evidence about this
 * invocation, never proof that an address is a function or safe to compile.
 * Counters are cumulative within an identity-bound capture session. */
typedef struct {
    uint32_t site_pc24;
    uint32_t target_pc24;
    uint8_t  mx;    /* ((m_flag&1)<<1)|(x_flag&1): 0=M0X0 1=M0X1 2=M1X0 3=M1X1 */
    uint8_t  kind;  /* TIER2_KIND_* */
    uint64_t clean_hits; /* completed bounded invocations only */
    uint64_t observed_hits, yielded_hits, pending_hits, sequence;
    unsigned journaled_outcomes;
    const char *fallback_reason;
    uint64_t bail_hits;
    int32_t  first_frame;
    int32_t  last_frame;
} Tier2CovSite;
static Tier2CovSite *g_tier2_cov;
static int          g_tier2_cov_count;
static int          g_tier2_cov_capacity;
static uint64_t     g_tier2_cov_overflow;
static uint64_t     g_tier2_journal_failures;
static uint32_t *g_tier2_lookup; /* 2x maximum tuple count, allocated only when enabled */
static void tier2_emit_row(FILE *f, const Tier2CovSite *s);
static void tier2_journal_row(Tier2CovSite *s);
static int tier2_outcome(int ok) {
    return (s_lle_unwind_active || s_lle_wai_yield) ? 3 : (ok ? 1 : 0);
}

void interp_tier2_stats(int *sites, unsigned long long *clean,
                        unsigned long long *bail) {
    unsigned long long c = 0, b = 0;
    for (int i = 0; i < g_tier2_cov_count; i++) {
        c += g_tier2_cov[i].clean_hits;
        b += g_tier2_cov[i].bail_hits;
    }
    if (sites) *sites = g_tier2_cov_count;
    if (clean) *clean = c;
    if (bail)  *bail  = b;
}

static const char *tier2_mx_str(uint8_t mx);
static const char *tier2_kind_str(uint8_t k);

/* ── RAM-resident routine discovery (static-coverage burn-down) ────────────
 * A tier-2 target in a RAM bank ($7E/$7F) is code the game built/copied into
 * RAM at runtime — it is not in ROM, so the static analyzer never sees it and
 * it can only run via the interpreter. We snapshot every such routine here so
 * an offline pass can declare it per-game and AOT-compile the *actual bytes*
 * (faithful literal recompilation of RAM code, guarded by a runtime byte-match;
 * NOT a semantic HLE reimplementation). Deduped by entry PC.
 *
 * Faithfulness gate: on the first sightings we re-hash the live bytes; any
 * change flags the routine `nondeterministic` — meaning a snapshot is NOT safe
 * to hardcode and it must stay on the interpreter. A deterministic routine
 * (e.g. SMW OAMResetRoutine, an unrolled OAM clear built from constants) is
 * safe to promote. Always-on and bounded; an overflow counter never lies. */
#define RAM_ROUTINE_MAX      64
#define RAM_ROUTINE_SNAP     512   /* bytes captured from the entry PC */
#define RAM_ROUTINE_VERIFY   64    /* first N sightings, then every 256 hits */
typedef struct {
    uint32_t entry_pc24;
    uint32_t first_caller;      /* site of the first dispatch we saw */
    uint8_t  mx;                /* entry (m,x) at first sighting */
    uint8_t  nondeterministic;  /* live bytes changed between sightings */
    uint16_t likely_len;        /* entry..first RTL/RTS/RTI (<=SNAP); 0 = none */
    uint32_t hash;              /* FNV-1a over [entry, likely_len) */
    uint64_t hits;
    int32_t  first_frame;
    uint8_t  snap[RAM_ROUTINE_SNAP];
} RamRoutine;
static RamRoutine g_ram_routines[RAM_ROUTINE_MAX];
static int        g_ram_routine_count;
static uint64_t   g_ram_routine_overflow;

static uint32_t ram_routine_hash(const uint8_t *b, uint32_t n) {
    uint32_t h = 2166136261u;
    for (uint32_t i = 0; i < n; i++) { h ^= b[i]; h *= 16777619u; }
    return h;
}

/* Preserve the full bounded snapshot. Offline decoding, with its entry mode,
 * establishes extent; a return-shaped operand must never truncate code. */
static void ram_routine_snapshot(uint32_t entry, uint8_t *snap,
                                 uint16_t *likely_len) {
    extern CpuState g_cpu;
    uint8_t  bank = (uint8_t)((entry >> 16) & 0xFF);
    uint16_t addr = (uint16_t)(entry & 0xFFFF);
    uint16_t term = 0; /* extent deliberately unknown until decoded offline */
    for (uint32_t i = 0; i < RAM_ROUTINE_SNAP; i++) {
        uint8_t v = cpu_read8(&g_cpu, bank, (uint16_t)(addr + i));
        snap[i] = v;
        /* Return opcode bytes in operands are not instruction boundaries. */
    }
    *likely_len = term;
}

/* Record a RAM-bank dispatch target. No-op for ROM targets. Called from the
 * tier-2 recorder chokepoint so it dedups with the gap table. */
static void ram_routine_note(uint32_t target, uint32_t site, uint8_t mx) {
    extern int snes_frame_counter;
    uint8_t bank = (uint8_t)(target >> 16);
    /* A numeric target above $7E:0000 is not necessarily RAM: SA-1 LoROM
     * maps ordinary cartridge ROM into $C0-$FF. Only the dedicated $7E/$7F
     * WRAM banks satisfy this recorder's contract. */
    if (bank != 0x7E && bank != 0x7F) return;
    int i;
    for (i = 0; i < g_ram_routine_count; i++)
        if (g_ram_routines[i].entry_pc24 == target && g_ram_routines[i].mx == mx) break;
    if (i == g_ram_routine_count) {
        if (i >= RAM_ROUTINE_MAX) { g_ram_routine_overflow++; return; }
        g_ram_routine_count++;
        RamRoutine *r = &g_ram_routines[i];
        r->entry_pc24       = target;
        r->first_caller     = site;
        r->mx               = mx;
        r->nondeterministic = 0;
        r->hits             = 0;
        r->first_frame      = snes_frame_counter;
        ram_routine_snapshot(target, r->snap, &r->likely_len);
        r->hash = ram_routine_hash(r->snap,
                    r->likely_len ? r->likely_len : RAM_ROUTINE_SNAP);
    } else {
        RamRoutine *r = &g_ram_routines[i];
        /* Bounded determinism re-check: enough to catch a routine that varies,
         * without re-hashing 512 bytes on every hit of a hot path. */
        if (!r->nondeterministic && (r->hits < RAM_ROUTINE_VERIFY || !(r->hits & 255u))) {
            uint8_t  cur[RAM_ROUTINE_SNAP];
            uint16_t ll;
            ram_routine_snapshot(target, cur, &ll);
            uint32_t h = ram_routine_hash(cur, ll ? ll : RAM_ROUTINE_SNAP);
            if (h != r->hash || ll != r->likely_len) r->nondeterministic = 1;
        }
    }
    g_ram_routines[i].hits++;
}

extern const char *rtl_game_title(void);

/* Find or add a tuple and journal its first sighting. outcome is -1 when the
 * target has not run yet, 0 for a contained bail, and 1 for a clean return. */
static int tier2_discover(uint32_t site, uint32_t target, uint8_t mx,
                          uint8_t kind, int outcome) {
    if (!tier2_capture_enabled()) return -1;
    /* Preserve guest addresses. Mapper-aware aliases are an offline view. */
    if (!g_tier2_lookup) {
        g_tier2_lookup = (uint32_t *)calloc(131072, sizeof(uint32_t));
        if (!g_tier2_lookup) { g_tier2_cov_overflow++; return -1; }
    }
    uint32_t h = (site ^ (target * 2654435761u) ^
                  ((uint32_t)mx << 8) ^ kind) & 131071u;
    int i;
    for (;;) {
        if (!g_tier2_lookup[h]) { i = g_tier2_cov_count; break; }
        i = (int)g_tier2_lookup[h] - 1;
        if (g_tier2_cov[i].site_pc24 == site &&
            g_tier2_cov[i].target_pc24 == target &&
            g_tier2_cov[i].mx == mx && g_tier2_cov[i].kind == kind) break;
        h = (h + 1) & 131071u;
    }
    {
        if (i == g_tier2_cov_count) {
            if (i == g_tier2_cov_capacity) {
                if (g_tier2_cov_capacity >= 65536) { g_tier2_cov_overflow++; return -1; }
                int next = g_tier2_cov_capacity ? g_tier2_cov_capacity * 2 : 256;
                Tier2CovSite *grown = (Tier2CovSite *)realloc(
                    g_tier2_cov, (size_t)next * sizeof(*g_tier2_cov));
                if (!grown) { g_tier2_cov_overflow++; return -1; }
                g_tier2_cov = grown;
                g_tier2_cov_capacity = next;
            }
            g_tier2_cov_count++;
            memset(&g_tier2_cov[i], 0, sizeof g_tier2_cov[i]);
            g_tier2_cov[i].site_pc24   = site;
            g_tier2_cov[i].target_pc24 = target;
            g_tier2_cov[i].mx          = mx;
            g_tier2_cov[i].kind        = kind;
            g_tier2_cov[i].fallback_reason = tier2_capture_entry_reason(target, mx);
            g_tier2_cov[i].clean_hits  = 0;
            g_tier2_cov[i].bail_hits   = 0;
            g_tier2_cov[i].first_frame = snes_frame_counter;
            g_tier2_cov[i].last_frame  = snes_frame_counter;

        }
        g_tier2_lookup[h] = (uint32_t)(i + 1);
    }
    if (outcome < 0) {
        g_tier2_cov[i].pending_hits++;
        g_tier2_cov[i].sequence = tier2_capture_next_sequence();
        if (!(g_tier2_cov[i].journaled_outcomes & 1u)) {
            g_tier2_cov[i].journaled_outcomes |= 1u;
            tier2_journal_row(&g_tier2_cov[i]);
        }
    }
    return i;
}

/* Gap tuples remain in a growable structured set for manifest consumers. The
 * first sighting is buffered before target execution. Periodic flush bounds
 * crash loss without putting file I/O on every transfer. */
static void tier2_record(uint32_t site, uint32_t target, uint8_t mx,
                         uint8_t kind, int clean) {
    int i = tier2_discover(site, target, mx, kind, clean ? 1 : 0);
    if (i < 0) return;
    Tier2CovSite *row = &g_tier2_cov[i];
    if (clean == 2) row->observed_hits++;
    else {
        if (row->pending_hits) row->pending_hits--;
        if (clean == 3) row->yielded_hits++;
        else if (clean) row->clean_hits++;
        else row->bail_hits++;
    }
    row->sequence = tier2_capture_next_sequence();
    g_tier2_cov[i].last_frame = snes_frame_counter;
    /* RAM-bank targets are runtime-built code the static pass can't see; snapshot
     * them for the offline AOT-declaration pass. No-op for ROM targets. */
    ram_routine_note(target, site, mx);
    unsigned flag = 1u << (clean + 1);
    if (!(row->journaled_outcomes & flag)) {
        row->journaled_outcomes |= flag;
        tier2_journal_row(row);
    }
}

#ifdef SNESRECOMP_TIER2_TEST
void Tier2CoverageTestRecord(uint32_t site, uint32_t target, uint8_t mx,
                             uint8_t kind, int clean) {
    tier2_record(site, target, mx, kind, clean);
}
#endif

static uint8_t tier2_entry_mx(const CpuState *cpu) {
    return (uint8_t)(((cpu->emulation & 1) << 2) | ((cpu->m_flag & 1) << 1) | (cpu->x_flag & 1));
}

static int interp_run_propagated_return(int result, RecompReturn *out) {
    if (result <= 1) return 0;
    if (out) *out = (RecompReturn)(result - 2);
    return 1;
}

RecompReturn interp_tier_dispatch(CpuState *cpu, uint32_t target_pc24) {
    interp_tier_note(target_pc24);
    const uint8_t mx = tier2_entry_mx(cpu);
    tier2_discover(target_pc24 & 0xFFFFFF, target_pc24 & 0xFFFFFF, mx,
                   TIER2_KIND_DISPATCH, -1);
    /* Interpret the routine the static pass couldn't resolve. It shares cpu's
     * stack, so its RTS/RTL pops the inherited caller frame and the bridge
     * exits past entry; control then unwinds to the dispatcher's caller, same
     * as an AOT tail-dispatch would. (Bail -> still NORMAL: contained, the
     * caller continues; a wedged gap is a bug to surface, not to hang on.) */
    int ok = interp_bridge_run(cpu, target_pc24 & 0xFFFFFF);
    /* No site PC at this absolute-indirect default entry; record site==target
     * so the worklist still names the discovered entry. */
    tier2_record(target_pc24 & 0xFFFFFF, target_pc24 & 0xFFFFFF, mx,
                 TIER2_KIND_DISPATCH, tier2_outcome(ok));
    if (s_lle_unwind_active)   /* yield unwound through this nested frame */
        return (RecompReturn)RECOMP_RETURN_LLE_UNWIND_BASE;
    RecompReturn propagated;
    if (interp_run_propagated_return(ok, &propagated))
        return propagated;
    return RECOMP_RETURN_NORMAL;
}

RecompReturn interp_tier_dispatch_interrupt(CpuState *cpu,
                                            uint32_t target_pc24) {
    cpu_interrupt_context_enter();
    interp_tier_note(target_pc24);
    const uint8_t mx = tier2_entry_mx(cpu);
    tier2_discover(target_pc24 & 0xFFFFFF, target_pc24 & 0xFFFFFF, mx,
                   TIER2_KIND_DISPATCH, -1);
    int ok = interp_bridge_run_ex2(
        cpu, target_pc24 & 0xFFFFFF, cpu->S, NULL, NULL,
        0, 0, 0, 0, NULL, 0, 1);
    tier2_record(target_pc24 & 0xFFFFFF, target_pc24 & 0xFFFFFF, mx,
                 TIER2_KIND_DISPATCH, tier2_outcome(ok));
    RecompReturn result = s_lle_unwind_active
        ? (RecompReturn)RECOMP_RETURN_LLE_UNWIND_BASE
        : RECOMP_RETURN_NORMAL;
    (void)interp_run_propagated_return(ok, &result);
    cpu_interrupt_context_leave();
    return result;
}

RecompReturn interp_tier_dispatch_tail(CpuState *cpu, uint32_t target_pc24,
                                       uint32_t site_pc24, uint16_t entry_s,
                                       uint8_t hrv) {
    return interp_tier_dispatch_tail_ex(cpu, target_pc24, site_pc24,
                                       entry_s, hrv, false);
}

RecompReturn interp_tier_dispatch_tail_ex(CpuState *cpu, uint32_t target_pc24,
    uint32_t site_pc24, uint16_t entry_s, uint8_t hrv, bool from_indirect) {
    /* This tail transfer abandons every compiled guest frame beneath the AOT
     * root that the active interpreter bounced into.  Starting a new nested
     * interpreter here leaves those host frames live; if the guest continuation
     * loops back through another compiled call (DKC2's sprite dispatcher is one
     * example), each iteration recursively nests another AOT/LLE pair until the
     * host stack overflows.  Use the existing arbitrary-depth control-transfer
     * sentinel to unwind to the owning interpreter and resume there at the tail
     * target.  The guest S/register state is untouched, and ordinary top-level
     * AOT tail fallbacks retain the balanced nested-interpreter path below. */
    aot_resume_note_handback(target_pc24, site_pc24);
    if (s_interp_bounce_owner_depth > 0) {
        aot_resume_capture_tail(cpu, target_pc24, entry_s, hrv);
        return interp_bridge_lle_yield_unwind(cpu, target_pc24);
    }
    /* A subroutine called inside NMI/IRQ still returns with RTS/RTL. Let an
     * owning interpreter resume first; a nested interrupt interpreter would
     * consume its continuation and RTI before returning to a live AOT caller.
     * Only a tail with no paired subroutine return frame is an interrupt root. */
    if (cpu_interrupt_context_active() && hrv == 0)
        return interp_tier_dispatch_interrupt(cpu, target_pc24);
    return interp_tier_dispatch_balanced(cpu, target_pc24, site_pc24,
                                            entry_s, hrv, from_indirect);
}

/* Upgrade of an unresolved tail-dispatch site (one that would otherwise call
 * cpu_unresolved_abandon_balanced): run the target instead of dropping it. On
 * a clean return the routine's RTS/RTL has balanced the stack; on a bail fall
 * back to the stack-safe abandon so we are never worse than the drop path. */
RecompReturn interp_tier_dispatch_balanced(CpuState *cpu, uint32_t target_pc24,
    uint32_t site_pc24, uint16_t entry_s, uint8_t hrv, bool from_indirect) {
    interp_tier_note(target_pc24);
    const uint8_t mx = tier2_entry_mx(cpu);
    const uint8_t kind = from_indirect ? TIER2_KIND_INDIRECT_GOTO
                                      : TIER2_KIND_DISPATCH;
    /* Capture the live guest jump PC, not the canonical generated mirror. */
    if (from_indirect) site_pc24 = target_pc24;
    if (kind == TIER2_KIND_DISPATCH)
        tier2_discover(site_pc24 & 0xFFFFFF, target_pc24 & 0xFFFFFF, mx,
                       kind, -1);
    uint32_t landing = target_pc24 & 0xFFFFFF;
    /* Write-log scope: capture the interp's write sequence for a targeted node
     * so it can be first-divergence-diffed against the AOT body. Gated to the
     * function under investigation; a leaf runs exactly its own writes here. */
    static int wlog_target_init = 0;
    static uint32_t wlog_target_pc24 = 0xBB8CB5u;
    if (!wlog_target_init) {
        /* SNESRECOMP_WLOG_INTERP_TARGET=<hex pc24>: interpreted function whose writes go to the SNESRECOMP_WLOG write log (default BB8CB5). */
        const char *wlog_target_env = getenv("SNESRECOMP_WLOG_INTERP_TARGET");
        if (wlog_target_env && *wlog_target_env)
            wlog_target_pc24 = (uint32_t)strtoul(
                wlog_target_env, NULL, 16) & 0xFFFFFFu;
        wlog_target_init = 1;
    }
    const int wlog_this = (
        (target_pc24 & 0xFFFFFFu) == wlog_target_pc24);
    if (wlog_this) wlog_scope_enter("interp:scoped_target");
    /* Unwind watermark is the enclosing function's entry_s (NOT the current S:
     * a PEA+JMP idiom may have pushed a return below entry). Exit when the
     * function RTS/RTLs past entry_s. */
    int ok = interp_bridge_run_ex2(cpu, target_pc24 & 0xFFFFFF, entry_s,
                                   &landing, NULL, 0, 0, 0, 0, NULL, 0, 0);
    if (wlog_this) wlog_scope_exit();
    /* For an indirect goto the recorded target is where the JMP actually
     * resolved (the dynamically computed entry); for a dispatch default the
     * passed target already IS the entry. */
    uint32_t rec_target = (kind == TIER2_KIND_INDIRECT_GOTO)
                          ? (landing & 0xFFFFFF) : (target_pc24 & 0xFFFFFF);
    tier2_record(site_pc24 & 0xFFFFFF, rec_target, mx, kind, tier2_outcome(ok));
    if (s_lle_unwind_active)   /* yield unwound through this nested frame */
        return (RecompReturn)RECOMP_RETURN_LLE_UNWIND_BASE;
    RecompReturn propagated;
    if (interp_run_propagated_return(ok, &propagated))
        return propagated;
    if (ok) {
        /* A shared suffix may perform a guest non-local return (for example,
         * PLA; PLA; RTS) after an AOT function tails into LLE past its static
         * ownership boundary.  The interpreter has then consumed not only
         * this function's return frame, but one or more compiled ancestors'
         * frames as well.  Resuming the immediate C caller would execute code
         * that the guest already returned past.
         *
         * The generated RTS path resolves the same condition from its
         * pre-RTS S.  A completed interpreter run exposes post-RTS S instead,
         * so use the post-return resolver to translate that architectural
         * stack position into the existing SKIP_N host-unwind contract.  A
         * normal tail return cannot match an ancestor's post-return S and
         * remains NORMAL. */
        const uint16_t expected_post_s = (uint16_t)(entry_s + hrv);
        if (cpu->S != expected_post_s) {
            int skip = cpu_resolve_post_return_skip(cpu->S);
            if (skip > 0)
                return (RecompReturn)skip;
        }
        return RECOMP_RETURN_NORMAL;
    }
    return cpu_unresolved_abandon_balanced(cpu, site_pc24, entry_s, hrv);
}

/* The routine whose RTS/RTL tiered down to interp_tier_dispatch_popped_return.
 * Generated code pops its host frame immediately before that call
 * (RecompStackPop), which leaves the frame record intact at
 * g_recomp_yield_popped_top. Its entry S is the routine's own frame boundary
 * (inherited for a tail-entered frame). The caller's miss_restore_s is that
 * entry S plus the width of the computed RTS/RTL; a record that does not
 * match one of those two widths belongs to another frame and is not used.
 * Returns 1 only for an internal computed return (post-pop S at or below the
 * entry S); a genuine inherited tail frame keeps the current-S boundary. */
static int popped_return_routine_entry(const CpuState *cpu,
                                       uint16_t miss_restore_s,
                                       uint16_t *entry_s) {
    const int slot = g_recomp_yield_popped_top;
    uint16_t e; uint8_t h; int t;
    if (slot < 0 || slot != g_recomp_stack_top || !cpu_entry_frame(slot, &e, &h, &t))
        return 0;
    const uint16_t width = (uint16_t)(miss_restore_s - e);
    if (width != 2u && width != 3u)
        return 0;
    if ((uint16_t)(e - cpu->S) >= 0x8000u)
        return 0;
    *entry_s = e;
    return 1;
}

RecompReturn interp_tier_dispatch_popped_return(CpuState *cpu,
                                                uint32_t target_pc24,
                                                uint32_t site_pc24,
                                                uint16_t miss_restore_s) {
    target_pc24 &= 0xFFFFFFu;
    site_pc24 &= 0xFFFFFFu;
    interp_tier_note(target_pc24);
    const uint8_t mx = tier2_entry_mx(cpu);
    tier2_discover(site_pc24, target_pc24, mx, TIER2_KIND_DISPATCH, -1);

    /* A real tail target inherits the next guest frame: stop after a return
     * crosses its current S. An internal computed return (the post-pop S is
     * still at or below the enclosing routine's entry S) is different.
     * PHK/PEA/PEA/JML can first return through a small RTL trampoline, then
     * execute a local suffix and its final RTS; stopping at that first RTL
     * would skip the suffix and resume the C caller with the enclosing return
     * frame still on the guest stack. Keep running until a return leaves S
     * above the routine's own entry S, whatever width that return pops: a
     * JSR-entered routine may jump through RTL and still end in RTS. The entry
     * S is the routine's live frame record; miss_restore_s only adds the width
     * of the computed RTS/RTL, so it cannot name the routine's own frame. */
    uint16_t target_entry_s = cpu->S;
    uint16_t routine_entry_s;
    if (popped_return_routine_entry(cpu, miss_restore_s, &routine_entry_s))
        target_entry_s = routine_entry_s;
    uint32_t landing = target_pc24;
    int ok = interp_bridge_run_ex2(cpu, target_pc24, target_entry_s, &landing,
                                   NULL, 0, 0, 0, 0, NULL, 0, 0);
    tier2_record(site_pc24, target_pc24, mx, TIER2_KIND_DISPATCH, tier2_outcome(ok));
    if (s_lle_unwind_active)
        return (RecompReturn)RECOMP_RETURN_LLE_UNWIND_BASE;
    RecompReturn propagated;
    if (interp_run_propagated_return(ok, &propagated))
        return propagated;
    if (!ok)
        cpu->S = miss_restore_s;
    return RECOMP_RETURN_NORMAL;
}

RecompReturn interp_tier_dispatch_rewritten_return(CpuState *cpu,
                                                    uint32_t target_pc24,
                                                    uint32_t site_pc24) {
    target_pc24 &= 0xFFFFFFu;
    site_pc24 &= 0xFFFFFFu;

    /* A paired AOT body bounced from an LLE interpreter frame has no compiled
     * guest caller to skip.  If that body deliberately rewrites and pops its
     * return frame (inline arguments are the common case), hand the rewritten
     * continuation back to the already-active interpreter.  The existing LLE
     * unwind sentinel crosses any compiled frames nested inside the bounce;
     * the owning scheduler bridge consumes it and resumes byte interpretation
     * at target_pc24 with the post-return S/register state intact.
     *
     * Interpreting the continuation in a new nested tier frame would run until
     * the interpreted caller itself returned, then manufacture SKIP_N for a
     * host caller that does not exist.  In Super Metroid that abandoned the
     * live scheduler after SpawnHardcodedPlm skipped its four inline bytes and
     * immediately corrupted S.  This branch is context/ABI based, not tied to
     * that function or address. */
    if (interp_bridge_has_direct_paired_bounce()) {
        /* If S crossed above this interpreter's entry watermark, the rewrite
         * landed in a compiled ancestor. Let the nested tier below consume
         * that ancestor continuation and return the matching SKIP_N. */
        const int crossed_into_compiled_ancestor =
            s_interp_bounce_recomp_base > 0 &&
            interp_owner_crossed(cpu->S);
        if (!crossed_into_compiled_ancestor) {
            aot_resume_note_return(target_pc24, cpu->S);
            return interp_bridge_lle_yield_unwind(cpu, target_pc24);
        }
    }

    interp_tier_note(target_pc24);
    const uint8_t mx = tier2_entry_mx(cpu);
    tier2_discover(site_pc24, target_pc24, mx, TIER2_KIND_DISPATCH, -1);
    const uint16_t post_pop_s = cpu->S;
    uint32_t landing = target_pc24;
    int ok = interp_bridge_run_ex2(cpu, target_pc24, post_pop_s, &landing,
                                   NULL, 0, 0, 0, 0, NULL, 0, 0);
    tier2_record(site_pc24, target_pc24, mx, TIER2_KIND_DISPATCH, tier2_outcome(ok));
    if (s_lle_unwind_active)
        return (RecompReturn)RECOMP_RETURN_LLE_UNWIND_BASE;
    RecompReturn propagated;
    if (interp_run_propagated_return(ok, &propagated))
        return propagated;
    if (!ok) {
        cpu->S = post_pop_s;
        return RECOMP_RETURN_NORMAL;
    }

    /* Starting at an internal return PC means the interpreter ran inside the
     * paired host caller.  It exits only after an RTS/RTL moves S above the
     * entry watermark, so at least that immediate caller has already returned
     * in guest control flow.  Propagate SKIP_N instead of resuming its C body
     * and executing the epilogue twice.  The stack model normally identifies
     * the exact (possibly deeper) ancestor; SKIP_1 is the conservative minimum
     * for this dedicated rewritten-return path. */
    int skip = cpu_resolve_post_return_skip(cpu->S);
    if (skip < 1) skip = 1;
    return (RecompReturn)skip;
}

/* Interpreter-tier fallback for a runtime-pointer JSR (abs,X) call whose
 * loaded target has no AOT body for the live (m,x). cpu_dispatch_call_pc has
 * ALREADY pushed the 2-byte JSR return frame, so:
 *   - watermark = current S (post-push): the target's own RTS pops that
 *     frame and lifts S strictly above the watermark, exiting the bridge.
 *   - post_call = S + frame_size: balanced S after the frame is consumed.
 * On a normal clean return the target's RTS already left S == post_call. A
 * clean return past post_call is a guest non-local return (for example, a
 * 16-bit PLA followed by RTL consumes this JSR frame and an outer JSL frame);
 * translate that post-return S into the existing SKIP_N host-unwind contract.
 * On a bail (step cap) restore post_call ourselves so the unconsumed frame is
 * discarded and the caller still falls through balanced. Recorded in the
 * tier-2 gap manifest (kind=dispatch) for the worklist. */
RecompReturn interp_tier_run_call_frame(CpuState *cpu, uint32_t target_pc24,
                                        uint32_t source_pc24,
                                        uint8_t frame_size,
                                        uint32_t *return_pc24) {
    target_pc24 &= 0xFFFFFF;
    source_pc24 &= 0xFFFFFF;
    interp_tier_note(target_pc24);
    const uint8_t mx = tier2_entry_mx(cpu);
    tier2_discover(source_pc24, target_pc24, mx, TIER2_KIND_DISPATCH, -1);
    const uint16_t watermark = cpu->S;
    const uint16_t post_call = (uint16_t)(cpu->S + frame_size);
    uint32_t landing = target_pc24;
    int ok = interp_bridge_run_ex2(cpu, target_pc24, watermark, &landing,
                                   return_pc24, 0, 0, 0, 0, NULL, 0, 0);
    tier2_record(source_pc24, target_pc24, mx, TIER2_KIND_DISPATCH, tier2_outcome(ok));
    if (s_lle_unwind_active)   /* yield unwound through this nested frame */
        return (RecompReturn)RECOMP_RETURN_LLE_UNWIND_BASE;
    RecompReturn propagated;
    if (interp_run_propagated_return(ok, &propagated))
        return propagated;
    if (!ok) {
        cpu->S = post_call;  /* bail: discard the unconsumed JSR frame */
        return RECOMP_RETURN_NORMAL;
    }
    if (cpu->S != post_call) {
        int skip = cpu_resolve_post_return_skip(cpu->S);
        if (skip < 1) skip = 1;
        return (RecompReturn)skip;
    }
    return RECOMP_RETURN_NORMAL;
}

/* hle_func max_master:N (cpu_state.h). The same stops a nested run takes
 * (the nested-gap rule in _interp_run_core), seen from just before one would
 * start: true when one of them comes within `clocks`. An early answer only
 * costs speed (the ROM runs, exactly); a late one would let the helper run
 * through the stop.
 *
 * A master deadline that is not an event is not one of them: the exact beam
 * driver ends every slice at the line's DRAM refresh point, where nothing
 * happens to the CPU but the 40-clock stall, which the refresh watermark
 * charges just the same once the helper's clocks cross it. Crossing it inside
 * the helper leaves the clock, and the next stop, where the ROM bytes would. */
int interp_bridge_hle_deadline_within(const CpuState *cpu, uint32_t clocks) {
    if (!cpu || !g_snes || !s_irq_next_latch || s_interp_bridge_depth < 1 ||
        !(s_lle_sched_depth > 0 || s_lle_irq_owner_depth > 0) || s_lle_unwind_active)
        return 0;
    const uint64_t end = cpu->master_cycles + clocks;
    const uint64_t stop = s_lle_event_deadline > s_lle_master_deadline
                              ? s_lle_event_deadline : s_lle_master_deadline;
    if (stop && end >= stop)
        return 1;
    if (cpu->_flag_I)
        return 0;
    if (g_snes->inIrq ||
        (g_snes->cart && g_snes->cart->superfx && g_snes->cart->superfx->irq_pending) ||
        (g_snes->cart && g_snes->cart->cx4 && cx4_irq_pending(g_snes->cart->cx4)) ||
        (g_snes->cart && g_snes->cart->sa1 && sa1_cpu_irq_pending(g_snes->cart->sa1)))
        return 1;
    const uint64_t latch = s_irq_next_latch();
    return latch != 0 && end >= latch;
}

/* The ROM bytes of an hle_func routine, from its stub: a nested run from the
 * routine's entry with its return frame on the stack. The run starts at the
 * hle PC, so the interpreter runs the bytes there rather than the helper. */
RecompReturn interp_tier_run_hle_rom(CpuState *cpu, uint32_t pc24) {
    pc24 &= 0xFFFFFFu;
    const uint16_t entry_s = cpu->S;
    uint32_t landing = pc24;
    const int ok = interp_bridge_run_ex2(cpu, pc24, entry_s, &landing,
                                         NULL, 0, 0, 0, 0, NULL, 0, 0);
    if (s_lle_unwind_active)   /* it stopped at a deadline, or code under it yielded */
        return (RecompReturn)RECOMP_RETURN_LLE_UNWIND_BASE;
    RecompReturn propagated;
    if (interp_run_propagated_return(ok, &propagated))
        return propagated;
    if (!ok) {
        /* A routine short enough for max_master never reaches the step cap:
         * there is no frame size here to rebalance S with, so stop. */
        fprintf(stderr, "[interp_bridge] hle_func $%06X: the ROM run for max_master hit the "
                "step cap\n", (unsigned)pc24);
        abort();
    }
    const uint16_t popped = (uint16_t)(cpu->S - entry_s);
    if (popped == 2 || popped == 3)
        return RECOMP_RETURN_NORMAL;
    int skip = cpu_resolve_post_return_skip(cpu->S);
    if (skip < 1) skip = 1;
    return (RecompReturn)skip;
}

RecompReturn interp_tier_run_call(CpuState *cpu, uint32_t target_pc24,
                                  uint32_t source_pc24) {
    return interp_tier_run_call_frame(cpu, target_pc24, source_pc24, 2, NULL);
}

/* Phase-4 bank-miss tier-down (opt-in). The generated stub for an untranslated
 * cross-ROM-bank function calls this instead of the no-op trap; we run the
 * real bytes at addr_pc24 (site == target == the function entry). On a bail
 * fall back to the same stack-safe abandon the no-op stub used, so it is never
 * worse than the drop path. Recorded distinctly as kind=bank_miss. */
RecompReturn interp_tier_dispatch_bank_miss(CpuState *cpu, uint32_t addr_pc24,
                                             uint16_t entry_s, uint8_t hrv) {
    addr_pc24 &= 0xFFFFFF;
    interp_tier_note(addr_pc24);
    const uint8_t mx = tier2_entry_mx(cpu);
    tier2_discover(addr_pc24, addr_pc24, mx, TIER2_KIND_BANK_MISS, -1);
    uint32_t landing = addr_pc24;
    int ok = interp_bridge_run_ex2(cpu, addr_pc24, entry_s, &landing, NULL,
                                   0, 0, 0, 0, NULL, 0, 0);
    tier2_record(addr_pc24, addr_pc24, mx, TIER2_KIND_BANK_MISS, tier2_outcome(ok));
    if (s_lle_unwind_active)   /* yield unwound through this nested frame */
        return (RecompReturn)RECOMP_RETURN_LLE_UNWIND_BASE;
    RecompReturn propagated;
    if (interp_run_propagated_return(ok, &propagated))
        return propagated;
    if (ok)
        return RECOMP_RETURN_NORMAL;
    return cpu_unresolved_abandon_balanced(cpu, addr_pc24, entry_s, hrv);
}

/* ── manifest serializers ──────────────────────────────────────────────────*/

static const char *tier2_mx_str(uint8_t mx) {
    switch (mx & 3) {
        case 0:  return "M0X0";
        case 1:  return "M0X1";
        case 2:  return "M1X0";
        default: return "M1X1";
    }
}
static const char *tier2_kind_str(uint8_t k) {
    switch (k) {
        case TIER2_KIND_INDIRECT_GOTO: return "indirect_goto";
        case TIER2_KIND_BANK_MISS:     return "bank_miss";
        case TIER2_KIND_CALL_GAP:      return "call_gap";
        case TIER2_KIND_GOTO_GAP:      return "goto_gap";
        default:                       return "indirect_dispatch";
    }
}

static int tier2_verbose(void) {
    static int checked;
    static int verbose;
    if (!checked) {
        /* SNESRECOMP_TIER2_VERBOSE=1: print the path of the per-run tier-2 coverage manifest when it is written. */
        const char *value = getenv("SNESRECOMP_TIER2_VERBOSE");
        verbose = value && *value && *value != '0';
        checked = 1;
    }
    return verbose;
}

/* Each row is a cumulative snapshot. Sequence orders journal/checkpoint copies. */
static void tier2_emit_row(FILE *f, const Tier2CovSite *s) {
    fprintf(f, "{\"site_pc24\":\"0x%06X\",\"target_pc24\":\"0x%06X\","
        "\"entry_mx\":\"%s\",\"emulation\":%u,\"site_kind\":\"%s\","
        "\"fallback_reason\":\"%s\","
        "\"observed_hits\":%llu,\"completed_hits\":%llu,\"yielded_hits\":%llu,"
        "\"pending_hits\":%llu,\"bail_hits\":%llu,\"sequence\":%llu,"
        "\"first_frame\":%d,\"last_frame\":%d}",
        s->site_pc24, s->target_pc24, tier2_mx_str(s->mx), (s->mx >> 2) & 1,
        tier2_kind_str(s->kind), s->fallback_reason, (unsigned long long)s->observed_hits,
        (unsigned long long)s->clean_hits, (unsigned long long)s->yielded_hits,
        (unsigned long long)s->pending_hits, (unsigned long long)s->bail_hits,
        (unsigned long long)s->sequence, s->first_frame, s->last_frame);
}
static void tier2_journal_row(Tier2CovSite *s) {
    FILE *f = tier2_capture_journal(rtl_game_title());
    if (!f) { g_tier2_journal_failures++; return; }
    tier2_capture_write_header(f, rtl_game_title(), 1);
    fputs("\"row\":", f);
    tier2_emit_row(f, s);
    fputs("}\n", f);
    if (ferror(f)) g_tier2_journal_failures++;
}
static void tier2_emit_discoveries(FILE *f, const char *indent) {
    for (int i = 0; i < g_tier2_cov_count; ++i) {
        fprintf(f, "%s%s", i ? ",\n" : "\n", indent);
        tier2_emit_row(f, &g_tier2_cov[i]);
    }
}

void InterpExecutionShareGet(InterpExecutionShare *out) {
    extern CpuState g_cpu;
    extern int snes_frame_counter;
    /* The S-CPU's own terms only. The SA-1 core runs the same interpreter but
     * on its own clock; it is reported separately and never enters the
     * S-CPU's share. */
    InterpExecutionObserveCpu();
    out->interp_insns = interp816_domain_insns(INTERP816_DOMAIN_SCPU);
    out->interp_cycles = interp816_domain_cycles(INTERP816_DOMAIN_SCPU);
    out->scpu_replayed_cycles = s_scpu_replayed_cycles;
    out->sa1_interp_insns = interp816_domain_insns(INTERP816_DOMAIN_SA1);
    out->sa1_interp_cycles = interp816_domain_cycles(INTERP816_DOMAIN_SA1);
    out->native_resumes = s_native_resumes;
    out->cpu_cycles = g_cpu.cycles;
    out->master_cycles = g_cpu.master_cycles;
    out->frame = snes_frame_counter;
    out->physical_cpu_cycles = s_scpu_physical_cycles;
    out->clock_rebases = s_scpu_clock_rebases;
    out->untracked_clock_rebases = s_scpu_untracked_rebases;
    /* Physical interpreter/replay work survives restored guest clocks. Derive
     * native modeled cycles from that same accumulated S-CPU clock domain. */
    const uint64_t not_native = out->interp_cycles + out->scpu_replayed_cycles;
    out->native_cycles = out->physical_cpu_cycles > not_native
        ? out->physical_cpu_cycles - not_native : 0;
    out->accounted_cpu_cycles = out->native_cycles + not_native;
    out->cycle_rounding_excess = not_native > out->physical_cpu_cycles
        ? not_native - out->physical_cpu_cycles : 0;
    const double scale = out->accounted_cpu_cycles
        ? 100.0 / (double)out->accounted_cpu_cycles : 0.0;
    out->interp_cycle_pct = (double)out->interp_cycles * scale;
    out->aot_cycle_pct = (double)out->native_cycles * scale;
    out->idle_cycle_pct = (double)out->scpu_replayed_cycles * scale;
}

void InterpExecutionShareDumpJson(FILE *f) {
    InterpExecutionShare s;
    InterpExecutionShareGet(&s);
    fprintf(f, "  \"execution_share\": {\"frame\": %d, \"interp_insns\": %llu, "
               "\"interp_cycles\": %llu, \"cpu_cycles\": %llu, "
               "\"master_cycles\": %llu, \"interp_cycle_pct\": %.4f, "
               "\"aot_cycle_pct\": %.4f, \"native_cycles\": %llu, "
               "\"scpu_idle_replayed_cycles\": %llu, "
               "\"sa1_interp_insns\": %llu, \"sa1_interp_cycles\": %llu, "
               "\"native_resumes\": %llu},\n",
            s.frame, (unsigned long long)s.interp_insns,
            (unsigned long long)s.interp_cycles,
            (unsigned long long)s.cpu_cycles,
            (unsigned long long)s.master_cycles,
            s.interp_cycle_pct, s.aot_cycle_pct,
            (unsigned long long)s.native_cycles,
            (unsigned long long)s.scpu_replayed_cycles,
            (unsigned long long)s.sa1_interp_insns,
            (unsigned long long)s.sa1_interp_cycles,
            (unsigned long long)s.native_resumes);
    fprintf(f, "  \"execution_physical\": {\"cpu_cycles\": %llu, \"accounted_cycles\": %llu, "
        "\"guest_position_cycles\": %llu, \"idle_cycle_pct\": %.4f, "
        "\"rounding_excess\": %llu, \"clock_rebases\": %llu, \"untracked_clock_rebases\": %llu},\n",
        (unsigned long long)s.physical_cpu_cycles, (unsigned long long)s.accounted_cpu_cycles,
        (unsigned long long)s.cpu_cycles, s.idle_cycle_pct, (unsigned long long)s.cycle_rounding_excess,
        (unsigned long long)s.clock_rebases, (unsigned long long)s.untracked_clock_rebases);
}

void Tier2CoverageDumpJson(FILE *f) {
    fprintf(f, "  \"tier2_coverage\": {\n"
               "    \"total_tier_hits\": %ld,\n"
               "    \"distinct_sites\": %d,\n"
               "    \"overflowed_tuples\": %llu,\n"
               "    \"journal_write_failures\": %llu,\n"
               "    \"discoveries\": [",
            interp_tier_hit_count(), g_tier2_cov_count,
            (unsigned long long)g_tier2_cov_overflow,
            (unsigned long long)(g_tier2_journal_failures + tier2_capture_journal_failed()));
    tier2_emit_discoveries(f, "      ");
    fprintf(f, "\n    ]\n  },\n");
}

/* Emit the discovered RAM-resident routines (runtime-built/copied code the
 * static analyzer can't see). `bytes` is the hex-encoded snapshot up to the
 * likely terminator; the offline pass decodes it, confirms determinism, and
 * declares it per-game for AOT. */
static void ram_routines_emit(FILE *f, const char *indent) {
    for (int i = 0; i < g_ram_routine_count; i++) {
        RamRoutine *r = &g_ram_routines[i];
        uint32_t n = r->likely_len ? r->likely_len : RAM_ROUTINE_SNAP;
        fprintf(f,
            "%s%s{\"entry_pc24\":\"0x%06X\",\"likely_len\":%u,"
            "\"terminated\":%s,\"hash\":\"0x%08X\",\"hits\":%llu,"
            "\"first_frame\":%d,\"first_caller\":\"0x%06X\",\"entry_mx\":\"%s\","
            "\"emulation\":%u,\"nondeterministic\":%s,\"bytes\":\"",
            (i ? ",\n" : "\n"), indent,
            r->entry_pc24, (unsigned)n, r->likely_len ? "true" : "false",
            r->hash, (unsigned long long)r->hits, r->first_frame,
            r->first_caller, tier2_mx_str(r->mx),
            (r->mx >> 2) & 1, r->nondeterministic ? "true" : "false");
        for (uint32_t b = 0; b < n; b++) fprintf(f, "%02X", r->snap[b]);
        fprintf(f, "\"}");
    }
}

void Tier2CoverageWriteManifest(const char *path, const char *rom_title) {
    if (!tier2_capture_enabled() || !path || !*path) return;
    char temp[1100];
    if (snprintf(temp, sizeof temp, "%s.tmp", path) >= (int)sizeof temp) return;
    FILE *f = fopen(temp, "w");
    if (!f) {
        fprintf(stderr, "[coverage] cannot write checkpoint: %s\n", temp);
        return;
    }
    tier2_capture_next_sequence();
    tier2_capture_write_header(f, rom_title, 0);
    fprintf(f, "\"total_tier_hits\":%ld,\"distinct_sites\":%d,"
        "\"overflowed_tuples\":%llu,\"journal_write_failures\":%llu,\"discoveries\":[",
        interp_tier_hit_count(), g_tier2_cov_count,
        (unsigned long long)g_tier2_cov_overflow,
        (unsigned long long)(g_tier2_journal_failures + tier2_capture_journal_failed()));
    tier2_emit_discoveries(f, "  ");
    fprintf(f, "],\"ram_routines_overflow\":%llu,\"ram_routines\":[",
            (unsigned long long)g_ram_routine_overflow);
    ram_routines_emit(f, "  ");
    fputs("],", f);
    tier2_capture_write_costs(f);
    fputs("\"checkpoint_complete\":true}\n", f);
    int failed = ferror(f);
    if (fclose(f)) failed = 1;
    if (failed || !tier2_capture_replace(temp, path))
        fprintf(stderr, "[coverage] checkpoint failed; previous export retained: %s\n", path);
    tier2_capture_flush();
}

/* Wall-clock checkpoint every five seconds and journal flush every second.
 * Also called by the interpreter so a stalled guest still exports evidence. */
void Tier2CoverageTick(int frame) {
    (void)frame;
    static time_t flushed, checkpointed;
    if (!g_tier2_capture_active) return;
    time_t now = time(NULL);
    if (!checkpointed) checkpointed = now;
    if (now != flushed) { tier2_capture_flush(); flushed = now; }
    if (now - checkpointed >= 5) {
        Tier2CoverageWriteDefaultManifest(rtl_game_title());
        checkpointed = now;
    }
}

void Tier2CoverageReset(void) {
    if (tier2_capture_has_identity()) Tier2CoverageWriteDefaultManifest(rtl_game_title());
    free(g_tier2_cov);
    free(g_tier2_lookup); g_tier2_lookup = NULL;
    g_tier2_cov = NULL;
    g_tier2_cov_count = g_tier2_cov_capacity = 0;
    g_tier2_cov_overflow = g_tier2_journal_failures = 0;
    g_ram_routine_count = 0;
    g_ram_routine_overflow = 0;
    s_tier_hits = 0;
}

void Tier2CoverageWriteDefaultManifest(const char *rom_title) {
    if (!tier2_capture_enabled() || !tier2_capture_has_identity()) return;
    const char *path = tier2_capture_manifest_path(rom_title);
    Tier2CoverageWriteManifest(path, rom_title);
    if (tier2_verbose())
        fprintf(stderr, "[tier2] per-run coverage manifest: %s\n", path);
}


/* Host state run-ahead puts back after undoing its speculation
 * (interp_bridge.h). The skip and capture flags travel with the records: they
 * decide how the next resume treats the same frames, and the rollback load
 * leaves them as the discarded speculation set them. */
typedef struct BridgeSpeculationKeep {
    AotResumeRec resumes[AOT_RESUME_RECS];
    int resume_n, captured;
    uint32_t resume_skip;
    uint64_t domain_cycles[INTERP816_DOMAIN_COUNT], domain_insns[INTERP816_DOMAIN_COUNT];
    uint64_t replayed_cycles, native_resumes;
    /* The physical S-CPU clock counters (InterpExecutionObserveCpu): the
     * rollback load observes the speculative cycles; they go back with the
     * interpreted and replayed counts they are compared against. */
    uint64_t physical_cycles, cycle_origin, clock_rebases, untracked_rebases;
} BridgeSpeculationKeep;
_Static_assert(sizeof(BridgeSpeculationKeep) <= INTERP_BRIDGE_SPECULATION_KEEP_BYTES,
               "INTERP_BRIDGE_SPECULATION_KEEP_BYTES too small");

void interp_bridge_speculation_keep(void *out) {
    BridgeSpeculationKeep k;
    memset(&k, 0, sizeof k);
    memcpy(k.resumes, s_aot_resume, sizeof(k.resumes[0]) * (size_t)s_aot_resume_n);
    k.resume_n = s_aot_resume_n; k.captured = s_aot_captured; k.resume_skip = s_aot_resume_skip;
    for (int d = 0; d < INTERP816_DOMAIN_COUNT; d++) {
        k.domain_cycles[d] = interp816_domain_cycles((Interp816Domain)d);
        k.domain_insns[d] = interp816_domain_insns((Interp816Domain)d);
    }
    k.replayed_cycles = s_scpu_replayed_cycles; k.native_resumes = s_native_resumes;
    k.physical_cycles = s_scpu_physical_cycles; k.cycle_origin = s_scpu_cycle_origin;
    k.clock_rebases = s_scpu_clock_rebases; k.untracked_rebases = s_scpu_untracked_rebases;
    memcpy(out, &k, sizeof k);
}

void interp_bridge_speculation_restore(const void *in) {
    BridgeSpeculationKeep k;
    memcpy(&k, in, sizeof k);
    if (k.resume_n < 0 || k.resume_n > AOT_RESUME_RECS) return;
    memcpy(s_aot_resume, k.resumes, sizeof(k.resumes[0]) * (size_t)k.resume_n);
    s_aot_resume_n = k.resume_n; s_aot_captured = k.captured; s_aot_resume_skip = k.resume_skip;
    for (int d = 0; d < INTERP816_DOMAIN_COUNT; d++)
        interp816_domain_set((Interp816Domain)d, k.domain_cycles[d], k.domain_insns[d]);
    s_scpu_replayed_cycles = k.replayed_cycles; s_native_resumes = k.native_resumes;
    s_scpu_physical_cycles = k.physical_cycles; s_scpu_cycle_origin = k.cycle_origin;
    s_scpu_clock_rebases = k.clock_rebases; s_scpu_untracked_rebases = k.untracked_rebases;
}

/* ── Oracle support: bridge state and one speculative call ────────────────
 * The oracle (snes/aot_oracle.c) keeps the machine with RtlOracleSave; this
 * keeps the bridge's own control state, which the rollback residue does not
 * carry: compiled-resume records, unwind requests, deadlines, the IRQ latch
 * source and pre-opcode redirects. */
void interp_bridge_oracle_interp_only(int on) { s_oracle_interp_only = on; }
void interp_bridge_oracle_exclude(uint32_t key) { s_oracle_exclude = key; }
void interp_bridge_oracle_allow(const uint32_t *keys, unsigned n, int on) {
    s_oracle_allow = keys;
    s_oracle_allow_n = n;
    s_oracle_allow_on = on;
}
int interp_bridge_oracle_paused(void) { return s_aot_resume_n; }

typedef struct OracleBridgeKeep {
    AotResumeRec resumes[AOT_RESUME_RECS];
    int resume_n, captured, unwind_active, unwind_owner, unwind_is_deadline, next_is_deadline;
    int redirect_valid, redirect_return, apu_driving;
    uint32_t resume_skip, unwind_pc, redirect_pc, wlog_pc;
    uint64_t deadline, event_deadline;
    uint64_t (*latch)(void);
} OracleBridgeKeep;

void *interp_bridge_oracle_keep(void) {
    OracleBridgeKeep *k = malloc(sizeof *k);
    if (!k) return NULL;
    memcpy(k->resumes, s_aot_resume, sizeof k->resumes);
    k->resume_n = s_aot_resume_n; k->resume_skip = s_aot_resume_skip; k->captured = s_aot_captured;
    k->unwind_active = s_lle_unwind_active; k->unwind_owner = s_lle_unwind_owner_depth;
    k->unwind_is_deadline = s_lle_unwind_is_deadline; k->next_is_deadline = s_lle_next_unwind_is_deadline;
    k->unwind_pc = s_lle_unwind_pc24;
    k->redirect_valid = s_pre_opcode_redirect_valid; k->redirect_return = s_pre_opcode_redirect_is_return;
    k->redirect_pc = s_pre_opcode_redirect_pc24; k->wlog_pc = g_interp_wlog_pc24;
    k->apu_driving = g_interp_apu_driving;
    k->deadline = s_lle_master_deadline; k->event_deadline = s_lle_event_deadline;
    k->latch = s_irq_next_latch;
    return k;
}

void interp_bridge_oracle_restore(const void *keep) {
    const OracleBridgeKeep *k = keep;
    if (!k) return;
    memcpy(s_aot_resume, k->resumes, sizeof k->resumes);
    s_aot_resume_n = k->resume_n; s_aot_resume_skip = k->resume_skip; s_aot_captured = k->captured;
    s_lle_unwind_active = k->unwind_active; s_lle_unwind_owner_depth = k->unwind_owner;
    s_lle_unwind_is_deadline = k->unwind_is_deadline; s_lle_next_unwind_is_deadline = k->next_is_deadline;
    s_lle_unwind_pc24 = k->unwind_pc;
    s_pre_opcode_redirect_valid = k->redirect_valid; s_pre_opcode_redirect_is_return = k->redirect_return;
    s_pre_opcode_redirect_pc24 = k->redirect_pc; g_interp_wlog_pc24 = k->wlog_pc;
    g_interp_apu_driving = k->apu_driving;
    s_lle_master_deadline = k->deadline; s_lle_event_deadline = k->event_deadline;
    s_irq_next_latch = k->latch;
    snes_timing_horizon_invalidate();
}

/* Run one call to its return, interpreted alone or through its compiled
 * body, with no H/V IRQ unwind. The compiled run gets `budget` master clocks
 * as its deadline, so a call that waits for an interrupt cannot run forever;
 * the interpreted run is bounded by the step cap. The caller keeps and
 * restores the machine and this bridge state around it. Returns 1 when the
 * call returned normally. */
int interp_bridge_oracle_run_call(CpuState *cpu, uint32_t target, uint8_t frame_size,
                                  int interpreted, uint64_t budget) {
    s_lle_master_deadline = interpreted ? 0 : cpu->master_cycles + budget;
    s_lle_event_deadline = 0;
    s_irq_next_latch = 0;
    snes_timing_horizon_invalidate();
    if (interpreted) {
        /* 1: every instruction interpreted. 2: the target interpreted, its
         * calls bounce into compiled bodies as usual (filtered by the allow
         * list, if one is set). */
        s_oracle_interp_only = interpreted == 1;
        const int ok = interp_bridge_run(cpu, target);
        s_oracle_interp_only = 0;
        return ok;
    }
    const RecompReturn air = cpu_dispatch_pc_paired(cpu, target, frame_size);
    if (s_apu_pending_master) {
        snes_refresh_charge();
        cpu_aot_instruction_boundary(cpu);
    }
    return air == RECOMP_RETURN_NORMAL && !s_lle_unwind_active;
}
