/*
 * interp_bridge Phase-1 contract harness (no game / no ROM).
 *
 * Proves the interp<->AOT bridge mechanics deterministically with fakes:
 *   - cpu_read8/cpu_write8  -> a flat RAM (the bus the bridge routes through);
 *   - cpu_dispatch_pc / cpu_dispatch_has_entry -> ONE known "compiled" entry
 *     whose fake body mutates A and pops its return frame (modelling a real
 *     AOT function's RTS: pop frame, dispatch-miss on return addr, S restored).
 *
 * Scenarios:
 *   S1: interp routine that JSRs into the compiled entry -> the bounce runs the
 *       compiled body, state syncs, stack stays balanced, resume at return addr.
 *   S2: pure interp routine (no call) -> exits balanced, no bounce.
 *   S3: interp routine that JSRs a NON-compiled target -> interpreted through,
 *       its RTS returns to caller level (no premature exit), final RTS exits.
 *   S13: runtime-call fallback executing M=0 PLA; RTL consumes its inner JSR
 *        and an outer JSL, propagating SKIP_1 to the compiled caller.
 *
 * Build/run: tests/interp816/run.sh (WSL gcc). Validation only.
 */
#if defined(__APPLE__) && !defined(_XOPEN_SOURCE)
#define _XOPEN_SOURCE 700
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <ucontext.h>
#endif
#include "interp_bridge.h"   /* -> cpu_state.h (types, inline frame helpers) */
#include "cpu_plain_rom_read.h"
#ifndef SNESRECOMP_INTERP_FUSED_ROM_READ
#define SNESRECOMP_INTERP_FUSED_ROM_READ 0
#endif
#include "tier2_capture.h"
#include "snes.h"            /* Snes storage for the bridge's APU clock hook */
#include "apu.h"
#include "sa1.h"
#include "interp816.h"
#include "snes_cycles.h"

CpuState g_cpu;
uint8 g_cpu_dma_pending;
void (*g_cpu_aot_master_credit_hook)(CpuState *cpu, uint64 clocks);
void (*g_cpu_aot_instruction_boundary_hook)(CpuState *cpu);
/* Region-paced I/O window (cpu_state.c): the bridge's _begin/_end set and
 * charge these; S_IO below opens it from a fake compiled body. The credit
 * relay is cpu_state.c's: inside the window clocks wait for its end. */
const CpuAotIoBus *g_cpu_aot_io;
uint64 g_cpu_aot_io_deferred;
void cpu_add_aot_master_cycles(CpuState *cpu, uint64 clocks) {
    if (g_cpu_aot_io) { g_cpu_aot_io_deferred += clocks; return; }
    cpu->master_cycles += clocks;
    if (g_cpu_aot_master_credit_hook) g_cpu_aot_master_credit_hook(cpu, clocks);
}

/* This fixture supplies the CPU runtime surface itself. Keep the nullable
 * boundary relay identical to cpu_state.c so the real bridge callback still
 * runs, without linking the unrelated production bus/dispatcher. */
void cpu_aot_instruction_boundary(CpuState *cpu) {
    if (g_cpu_aot_instruction_boundary_hook)
        g_cpu_aot_instruction_boundary_hook(cpu);
}

#define MEMSZ 0x1000000u
static uint8_t *RAM;
static int      g_aot_called;
static int      g_aot_rewrites_return;
static int      g_aot_nested_rewrite;
static int      g_aot_interp_nlr;
static int      g_aot_double_rewrite;
static int      g_aot_crosses_interp_owner;
static int      g_aot_skips_interp_owner;
static int      g_aot_deadline_unwind;
static int      g_aot_paced_boundary;
static int      g_aot_poll_i;
static int      g_aot_nested_deadline;
static int      g_after_nested_deadline;
static int      g_aot_gap_walks_into_wait;
static int      g_aot_runs_interrupt, g_aot_interrupt_rc;
static int      g_owner_target_result;
static int      g_aot_tail_chain_probe;
static int      g_aot_skips_root;
static int      g_tail_chain_direct;
static int      g_paired_return_probe;
static uint8_t  g_paired_inline_bytes;
static uint32_t g_paired_target, g_paired_popped_pc;
static int      g_nested_chain_direct;
#define FAKE_AOT 0x008100u
#define FAKE_AOT_2 0x008200u
/* S_IO: a compiled body that runs one region-paced I/O instruction (its
 * bytes would sit here) on the bridge's bus, as generated code does. */
#define FAKE_IO 0x00A000u
static int      g_io_case = -1, g_io_opened, g_io_driving_in, g_io_driving_restored;
static uint64_t g_io_charge, g_io_writes, g_io_reads[3];
extern void interp_bridge_test_read_epochs(uint64_t out[3]);
/* What the device side sees at a probed address: the lead the bridge reports
 * for this access (interp_bridge_access_lead) and whether it drives the APU. */
extern uint32_t interp_bridge_access_lead(uint16_t adr, uint32_t fallback);
extern int g_interp_apu_driving;
extern uint64_t g_interp_bridge_write_epoch;
static uint16_t g_probe_adr;
static uint32_t g_probe_lead[2];
static int      g_probe_driving[2], g_probe_n;
static void probe_access(uint16_t addr) {
    if (!g_probe_adr || g_probe_n >= 2 ||
        (addr != g_probe_adr && addr != (uint16_t)(g_probe_adr + 1))) return;
    g_probe_lead[g_probe_n] = interp_bridge_access_lead(addr, 0xFFFFFFFFu);
    g_probe_driving[g_probe_n++] = g_interp_apu_driving;
}

/* ── fakes the bridge links against (cpu_state.c provides these in prod) ── */
/* The Phase-2 manifest recorder stamps the live frame counter on each
 * discovery; the bridge references it as extern. */
int snes_frame_counter = 0;
const char *rtl_game_title(void) { return "bridge_test"; }
static Snes g_test_snes;
static uint64_t g_test_irq_master;
/* The host's H/V IRQ prediction (beam_frame_driver.c in the real runner):
 * the master clock at which the next comparator match latches, 0 = none. */
static uint64_t g_test_irq_latch, g_test_irq_relatch;
static int g_test_irq_raise;
static uint64_t test_next_irq_latch(void) { return g_test_irq_latch; }
Snes *g_snes = &g_test_snes;
uint64_t g_apu_last_sync_master;
int g_interp_apu_driving;
static bool g_frame_timeline, g_extended_frames;
static unsigned g_absolute_syncs, g_relative_syncs;
bool rtl_apu_frame_timeline_active(void) { return g_frame_timeline; }
bool rtl_apu_extended_frame_timing(void) { return g_extended_frames; }
void rtl_sync_apu_to_cpu_locked(void) { ++g_absolute_syncs; }
bool sa1_cpu_irq_pending(const Sa1 *sa1) { (void)sa1; return false; }
int g_recomp_stack_top;
uint16_t g_cpu_entry_s[64];
uint8 g_memsel;
void debug_on_block_enter(uint32_t pc, uint32_t a, uint32_t x, uint32_t y) {
    (void)pc; (void)a; (void)x; (void)y;
}
void RtlApuLock(void) {}
void RtlApuUnlock(void) {}
/* This focused bridge harness does not enter isolated guest scopes. */
void RtlGuestScopeCheckpoint(void) {}
/* CPU call-control isolation has its own production test. This bridge fixture
 * permits only the explicit native-fiber scenario below to cross that seam. */
static int g_allow_native_suspend;
void cpu_with_host_context(CpuState *cpu, void (*host)(void *), void *argument) {
    if (!g_allow_native_suspend) {
        fprintf(stderr, "unexpected native coroutine switch in bridge fixture\n");
        abort();
    }
    const int top = g_recomp_stack_top;
    const uint8_t hrv = cpu->host_return_valid;
    g_recomp_stack_top = 0;
    cpu->host_return_valid = 0;
    host(argument);
    g_recomp_stack_top = top;
    cpu->host_return_valid = hrv;
}

/* Per-frame NMI/IRQ tally (ppu_dma_trace.c in the real runner). */
void ppudma_note_interrupt(int is_nmi) { (void)is_nmi; }
uint32_t cpu_region_speed(uint32_t addr24) {
    return (uint32_t)snes_region_speed(addr24, g_memsel);
}
/* Compiled resume (cpu_state.c, common_cpu_infra.c): off (no entries, no
 * live frame) except in S8r, which models one resumable compiled frame, and
 * in the frameless build (-DBRIDGE_TEST_FRAMELESS=1, run with --frameless),
 * where one variant resumes at FRAMELESS_PC. */
#ifndef BRIDGE_TEST_FRAMELESS
#define BRIDGE_TEST_FRAMELESS 0
#endif
#ifndef SNESRECOMP_AOT_FRAMELESS   /* the build option, as interp_bridge.c sees it */
#define SNESRECOMP_AOT_FRAMELESS 0
#endif
const unsigned g_aot_resume_count = BRIDGE_TEST_FRAMELESS;
static unsigned g_test_resume_count;
unsigned cpu_aot_resume_count(void) { return g_aot_resume_count + g_test_resume_count; }
int cpu_dispatch_pc_matches(uint32 a, uint32 b) {
    a &= 0xFFFFFFu; b &= 0xFFFFFFu;
    return a == b || ((a ^ b) == 0x800000u &&
                     (a & 0x7F0000u) < 0x400000u && (a & 0xFFFFu) >= 0x8000u);
}
int g_recomp_yield_popped_top;
/* S8r's frame: suspended at S8R_PC in the variant s8r_variant, one recomp
 * slot above the bounce, entered by the JSL at $8000 (S8R_ENTRY_S). */
#define S8R_PC 0x008103u
#define S8R_ENTRY_S 0x01FCu
static int g_s8r_frame, g_s8r_first_poll_fired;
static RecompReturn s8r_variant(CpuState *cpu);
/* Frameless entry: the variant that resumes at FRAMELESS_PC is an RTS there.
 * Under hrv 0 generated code pops the frame and, in a direct bounce, hands
 * the popped PC to the owning interpreter (interp_tier_dispatch_rewritten_return).
 * With g_frameless_normal it is a PHP; RTS instead, a computed return that pops
 * the pushed P byte and the low return byte: the RTS's pop starts at entry_s,
 * cpu_dispatch_pc_from misses on the popped PC and restores S = entry_s + 2,
 * returning NORMAL; the scheduler must go on at that popped PC. */
#define FRAMELESS_PC 0x008501u
static int g_frameless_calls, g_frameless_normal;
static uint16_t g_frameless_entry_s, g_frameless_s;
static uint8_t g_frameless_hrv;
static RecompReturn frameless_rts(CpuState *cpu) {
    if (g_frameless_normal) {
        cpu_write8(cpu, 0, cpu->S, 0x0F); cpu->S--;          /* PHP (P = $0F) */
        cpu->S = (uint16_t)(cpu->S + 2);                      /* RTS pop */
        cpu->S = (uint16_t)(g_frameless_entry_s + 2u);        /* dispatch-miss restore */
        return RECOMP_RETURN_NORMAL;
    }
    const uint16_t lo = cpu_read8(cpu, 0, ++cpu->S);
    const uint16_t hi = cpu_read8(cpu, 0, ++cpu->S);
    const uint32_t rpc = ((uint32_t)cpu->PB << 16) | (uint16_t)((lo | hi << 8) + 1u);
    return interp_tier_dispatch_rewritten_return(cpu, rpc, FRAMELESS_PC);
}
RecompReturn (*cpu_aot_resume_fn(CpuState *cpu, uint32 pc24))(CpuState *) {
    (void)cpu;
    return BRIDGE_TEST_FRAMELESS && !cpu->emulation && (pc24 & 0x7FFFFF) == FRAMELESS_PC ? frameless_rts : NULL;
}
int cpu_aot_resume_maybe(uint32 pc24) {
    return BRIDGE_TEST_FRAMELESS && (pc24 & 0x7FFFFF) == FRAMELESS_PC;
}
RecompReturn (*cpu_aot_resume_variant(CpuState *cpu, uint32 pc24,
                                      RecompReturn (*fn)(CpuState *)))(CpuState *) {
    (void)cpu;
    return g_test_resume_count && fn == s8r_variant && (pc24 & 0xFFFFFFu) == S8R_PC ? fn : NULL;
}
RecompReturn cpu_dispatch_resume_paired(CpuState *cpu, uint32 pc24, uint16 entry_s, uint8 hrv,
                                        RecompReturn (*fn)(CpuState *)) {
    if (BRIDGE_TEST_FRAMELESS && fn == frameless_rts && pc24 == FRAMELESS_PC) {
        ++g_frameless_calls;
        g_frameless_entry_s = entry_s; g_frameless_hrv = hrv; g_frameless_s = cpu->S;
    } else if (fn != s8r_variant || (pc24 & 0xFFFFFFu) != S8R_PC || entry_s != S8R_ENTRY_S || hrv != 3)
        abort();   /* only S8r's frame and the frameless RTS resume */
    cpu->host_return_valid = hrv;
    return fn(cpu);
}
/* Frame records as common_cpu_infra.c keeps them: seeded at push, kept intact
 * by a pop, so the frame that just left is still readable at
 * g_recomp_yield_popped_top until the next push. */
static uint8_t g_entry_frame_valid[64], g_entry_frame_hrv[64];
int cpu_entry_frame(int slot, uint16_t *entry_s, uint8_t *hrv, int *tail) {
    if (g_s8r_frame && slot == g_recomp_stack_top) {
        *entry_s = S8R_ENTRY_S; *hrv = 3; *tail = 0; return 1;
    }
    if (slot < 0 || slot >= 64 || !g_entry_frame_valid[slot]) return 0;
    *entry_s = g_cpu_entry_s[slot]; *hrv = g_entry_frame_hrv[slot]; *tail = 0;
    return 1;
}
RecompReturn (*cpu_entry_frame_fn(int slot))(CpuState *) {
    return g_s8r_frame && slot == g_recomp_stack_top ? s8r_variant : NULL;
}
/* As common_cpu_infra.h declares it; that header cannot be included here (its g_fail is this file's). */
typedef struct CpuTailcallContextSave { uint8_t valid; uint16_t entry_s; uint8_t hrv; } CpuTailcallContextSave;
void cpu_tailcall_context_save(CpuTailcallContextSave *out) { if (out) memset(out, 0, sizeof *out); }
uint8_t sdd1_read(Sdd1 *sdd1, uint16_t addr) {
    (void)sdd1;
    (void)addr;
    return 0;
}

/* Attribution-scope stubs (common_cpu_infra.c in the real runner). The test
 * doubles record what the bridge pushed so the interp scope is testable: the
 * write rings copy g_last_recomp_func / the stack at write time, and if the
 * bridge stops installing its interp@$ name, interpreted writes silently
 * re-attribute to the stale enclosing AOT frame. */
const char *g_last_recomp_func = "(none)";
static const char *g_push_log[16];
static int g_push_count = 0;
static int g_interp_push_count = 0;
static int g_push_depth = 0;
static int g_pop_underflow = 0;
/* Model the real push/pop on g_recomp_stack_top too (common_cpu_infra.c
 * seeds g_cpu_entry_s[slot] = S at push). The bridge keys its "did this
 * rewritten return cross into a compiled ancestor" decision on
 * s_interp_bounce_recomp_base = g_recomp_stack_top at bounce time; with a
 * stub that never advanced the top, that whole branch was untestable and
 * S8d below could not fail. */
static CpuState g_c;
/* DRAM refresh tax (common_cpu_infra.c in the real runner). The model is
 * the clocks a compiled block charged without settling before it handed
 * over: the first charge call pays them, later calls are no-ops. */
static uint64_t g_refresh_owed;
/* S30 arms a scanline refresh model like the runtime's beam rule: a 40-clock
 * stall at each point FF_REFRESH_PHASE clocks into a 1364-clock line, charged
 * for every point crossed since the last charge. */
#define FF_REFRESH_PHASE 538u
static int g_test_refresh_lines;
static uint64_t g_test_refresh_upto, g_test_refresh_stalls;
static uint64_t test_next_refresh(uint64_t t) {
    const uint64_t k = t < FF_REFRESH_PHASE ? 0 : (t - FF_REFRESH_PHASE) / 1364u + 1u;
    return k * 1364u + FF_REFRESH_PHASE;
}
void snes_refresh_charge(void) {
    g_c.master_cycles += g_refresh_owed;
    g_refresh_owed = 0;
    if (!g_test_refresh_lines) return;
    uint64_t m = g_c.master_cycles;
    if (!g_test_refresh_upto || m < g_test_refresh_upto) { g_test_refresh_upto = m; return; }
    for (uint64_t next = test_next_refresh(g_test_refresh_upto); next <= m;
         next = test_next_refresh(next)) {
        m += 40u;
        g_test_refresh_stalls++;
    }
    g_c.master_cycles = m;
    g_test_refresh_upto = m;
}
static void redirect_to_return(CpuState *cpu, uint32_t pc) {
    (void)cpu; (void)pc;
    interp_bridge_pre_opcode_redirect(0x008500);
}
void RecompStackPush(const char *name) {
    if (g_push_count < 16) g_push_log[g_push_count] = name;
    g_push_count++;
    g_push_depth++;
    g_recomp_yield_popped_top = -1;
    if (g_recomp_stack_top < 64) {
        g_cpu_entry_s[g_recomp_stack_top] = g_c.S;
        g_entry_frame_hrv[g_recomp_stack_top] = g_c.host_return_valid;
        g_entry_frame_valid[g_recomp_stack_top] = 1;
        g_recomp_stack_top++;
    }
}
void RecompStackPushInterpreter(const char *name) {
    ++g_interp_push_count;
    RecompStackPush(name);
}
void RecompStackPop(void) {
    if (g_push_depth <= 0) g_pop_underflow = 1;
    g_push_depth--;
    if (g_recomp_stack_top > 0) g_recomp_stack_top--;
    g_recomp_yield_popped_top = g_recomp_stack_top;
}
/* A generated RTS/RTL pops its own host frame, then tiers down through
 * interp_tier_dispatch_popped_return: model the record it leaves behind. */
static void model_popped_routine_frame(uint16_t entry_s, uint8_t hrv) {
    const int slot = g_recomp_stack_top;
    g_cpu_entry_s[slot] = entry_s;
    g_entry_frame_hrv[slot] = hrv;
    g_entry_frame_valid[slot] = 1;
    g_recomp_yield_popped_top = slot;
}
void snes_catchupApu(Snes *snes) { (void)snes; ++g_relative_syncs; }
static uint64_t g_test_stall_at = UINT64_MAX;
static uint32_t g_test_stall_clocks;
/* When set, the stall also stores 1 to this low-WRAM byte (an HDMA write). */
static uint32_t g_test_stall_store;
/* The stall after it (zero clocks), if any. */
static uint64_t g_test_stall_then = UINT64_MAX;
uint64_t snes_next_beam_point(const Snes *snes) { (void)snes; return g_test_stall_at; }
uint64_t snes_next_beam_stall(const Snes *snes) { return snes_next_beam_point(snes); }
static uint64_t g_noted_clock;
static void note_clock(CpuState *cpu, uint32_t pc) {
    (void)pc;
    g_noted_clock = cpu->master_cycles;
}
/* DRAM refresh at the beam (snes.c): one refresh point, or none. */
static uint64_t g_test_refresh_point = UINT64_MAX;
bool snes_refresh_at_beam(void) { return g_test_refresh_point != UINT64_MAX; }
uint64_t snes_next_refresh(const Snes *snes, uint64_t after) {
    (void)snes; return g_test_refresh_point > after ? g_test_refresh_point : UINT64_MAX;
}
/* S32: on the first sync after an instruction, ask the bridge where a line's
 * HDMA requested at each of these clocks would take the bus. */
bool (*g_snes_hdma_edge_hook)(uint64_t trigger, uint64_t *start, uint32_t *preempted);
static int g_hdma_probe_n = -1;
static uint64_t g_hdma_probe_at[8], g_hdma_probe_start[8];
static uint32_t g_hdma_probe_cc[8];
static bool g_hdma_probe_ok[8];
static uint64_t g_hdma_probe_clock;  /* the sync the probes ran at */
void snes_sync_master_clock(Snes *snes, uint64_t master_clock) {
    if (g_hdma_probe_n > 0 && g_snes_hdma_edge_hook) {
        g_hdma_probe_clock = master_clock;
        for (int k = 0; k < g_hdma_probe_n; k++)
            g_hdma_probe_ok[k] = g_snes_hdma_edge_hook(g_hdma_probe_at[k], &g_hdma_probe_start[k],
                                                       &g_hdma_probe_cc[k]);
        g_hdma_probe_n = 0;
    }
    if (master_clock >= g_test_stall_at) {
        g_c.master_cycles += g_test_stall_clocks;
        master_clock = g_c.master_cycles;
        if (g_test_stall_store) RAM[g_test_stall_store] = 1;
        g_test_stall_store = 0;
        g_test_stall_at = g_test_stall_then;
        g_test_stall_then = UINT64_MAX;
        g_test_stall_clocks = 0;
    }
    if (g_test_irq_master && master_clock >= g_test_irq_master)
        snes->inIrq = true;
    snes->beamMasterLast = master_clock;
}
/* The beam's IRQ prediction (snes.c) for this fixture's model, where the IRQ
 * latches at the first sync at or past g_test_irq_master: the match is the
 * clock before it (the walk latches one clock past the match). */
bool snes_next_irq_master(const Snes *snes, uint64_t now, uint64_t *out) {
    if (!(snes->hIrqEnabled || snes->vIrqEnabled) || !g_test_irq_master ||
        g_test_irq_master <= now)
        return false;
    *out = g_test_irq_master - 1u;
    return true;
}
/* This fixture has no DMA producers; parked CPU waits observe the same IRQ
 * deadline as an ordinary beam synchronization. */
void snes_sync_master_clock_parked(Snes *snes, uint64_t master_clock) {
    snes_sync_master_clock(snes, master_clock);
}
void cart_sync_coprocessors(Cart *cart, uint64_t master_clock) {
    (void)cart; (void)master_clock;
}
/* A plain LoROM cart over the flat RAM: $8000-$FFFF of every non-WRAM bank is
 * ROM. The stable-poll detector asks the cart which reads are ROM. */
static Cart g_test_cart;
uint8_t *cart_getRomPtr(Cart *cart, uint8_t bank, uint16_t adr) {
    if (bank == 0x7E || bank == 0x7F) return NULL;
    if (cart && cart->type == CART_SUPERFX) return NULL;   /* the product's cart_getRomPtr has no Super FX case */
    /* HiROM: the full 64K of banks $40-$7D/$C0-$FF are ROM. */
    if (adr < 0x8000 && !(cart && cart->type == CART_HIROM && (bank & 0x40))) return NULL;
    return &RAM[((uint32_t)bank << 16) | adr];
}
/* cpu_state.c isn't linked here; the bridge's constructor installs its
 * step-ring dump into this hook, so provide the slot. */
void (*g_interp_recent_dump_hook)(int n, FILE *out) = 0;
uint8 cpu_read8(CpuState *cpu, uint8 bank, uint16 addr) {
    (void)cpu; probe_access(addr); return RAM[(((uint32)bank << 16) | addr) & 0xFFFFFF];
}
/* Model the claimed immutable read through this harness's flat-memory bus.
 * The actual cpu_state implementation/latches have their own bus test. */
static uint32_t g_plain_rom_low_claim = 0xFFFFFFFFu;  /* last claim below $8000 */
bool cpu_read8_plain_rom(CpuState *cpu, uint8 bank, uint16 addr, uint8 *out) {
    if ((addr < 0x8000 && (bank & 0x7F) < 0x40) || !g_snes || !g_snes->cart ||
        (g_snes->cart->type != CART_LOROM && g_snes->cart->type != CART_HIROM) ||
        !cart_getRomPtr(g_snes->cart, bank, addr)) return false;
    if (addr < 0x8000) g_plain_rom_low_claim = ((uint32_t)bank << 16) | addr;
    *out = cpu_read8(cpu, bank, addr);
    return true;
}
/* Write-site attribution probe (S16): what the bridge published as the
 * executing opcode's PC when this store reached the bus. */
extern uint32_t g_interp_wlog_pc24;
static uint32_t g_write_site_pc24 = 0xFFFFFFFFu;
static uint32_t g_aot_saw_site_pc24 = 0xFFFFFFFFu;
/* snes.c's slot for the bridge's DMA edge (not linked here), and what the
 * bridge reported for the last $420B write (S31). */
bool (*g_snes_dma_edge_hook)(uint16_t adr, SnesDmaEdge *edge);
static SnesDmaEdge g_dma_edge;
static int g_dma_edge_ok = -1;
void cpu_write8(CpuState *cpu, uint8 bank, uint16 addr, uint8 v) {
    (void)cpu; probe_access(addr); RAM[(((uint32)bank << 16) | addr) & 0xFFFFFF] = v;
    if (bank == 0 && addr == 0x0420) g_write_site_pc24 = g_interp_wlog_pc24;
    if ((bank & 0x7F) < 0x40 && addr == 0x420B && g_snes_dma_edge_hook)
        g_dma_edge_ok = g_snes_dma_edge_hook(0x420B, &g_dma_edge);
}
uint16 cpu_read16(CpuState *cpu, uint8 bank, uint16 addr) {
    uint8 lo = cpu_read8(cpu, bank, addr);
    uint8 hi = cpu_read8(cpu, bank, (uint16)(addr + 1));
    return (uint16)(lo | ((uint16)hi << 8));
}
void cpu_write16(CpuState *cpu, uint8 bank, uint16 addr, uint16 v) {
    cpu_write8(cpu, bank, addr, (uint8)v);
    cpu_write8(cpu, bank, (uint16)(addr + 1), (uint8)(v >> 8));
}
/* This harness records bus cycles in RAM. Its MDMAEN write observer checks
 * the bridge's real edge data; the DMA device itself is not linked here. */
void cpu_guest_write8(CpuState *cpu, uint8 bank, uint16 addr, uint8 v) {
    cpu_write8(cpu, bank, addr, v);
}
void cpu_guest_write16(CpuState *cpu, uint8 bank, uint16 addr, uint16 v) {
    cpu_write16(cpu, bank, addr, v);
}
void wlog_scope_enter(const char *tag) { (void)tag; }
void wlog_scope_exit(void) {}
int cpu_take_tailcall_return_context(uint16_t *entry_s, uint8_t *hrv) {
    (void)entry_s; (void)hrv; return 0;
}
void cpu_interrupt_context_enter(void) {}
void cpu_interrupt_context_leave(void) {}
int cpu_interrupt_context_active(void) { return 0; }
uint8 cpu_dispatch_inline_arg_bytes(uint32 pc24) {
    return g_paired_return_probe && pc24 == g_paired_target ? g_paired_inline_bytes : 0;
}
int cpu_dispatch_has_entry(CpuState *cpu, uint32 pc24) {
    (void)cpu;
    pc24 &= 0xFFFFFF;
    if (g_io_case >= 0) return pc24 == FAKE_IO;
    if (g_paired_return_probe) return pc24 == g_paired_target;
    return pc24 == FAKE_AOT ||
           ((g_aot_double_rewrite || g_aot_crosses_interp_owner || g_aot_nested_deadline) &&
            pc24 == FAKE_AOT_2);
}
static int g_abandon_called;
static int g_post_return_skip;
int cpu_resolve_post_return_skip(uint16_t post_s) {
    (void)post_s; return g_post_return_skip;
}
RecompReturn cpu_unresolved_abandon_balanced(CpuState *cpu, uint32 site_pc24,
                                             uint16 entry_s, uint8 hrv) {
    (void)site_pc24; g_abandon_called++;
    cpu->S = (uint16)(entry_s + hrv);
    return RECOMP_RETURN_NORMAL;
}
RecompReturn cpu_dispatch_pc(CpuState *cpu, uint32 pc24, uint16 miss_restore) {
    if ((pc24 & 0xFFFFFF) == FAKE_AOT) {
        g_aot_called++;
        g_aot_saw_site_pc24 = g_interp_wlog_pc24;
        cpu->A = (uint16)(cpu->A + 0x0100);     /* observable "compiled" work */
        cpu->S = (uint16)(cpu->S + 2);          /* models RTS popping its frame */
        return RECOMP_RETURN_NORMAL;
    }
    cpu->S = miss_restore;
    return RECOMP_RETURN_NORMAL;
}
/* S8r's frame resumed at S8R_PC: region-paced code reports the boundary and
 * polls before each instruction. */
static RecompReturn s8r_variant(CpuState *cpu) {
    cpu_aot_instruction_boundary(cpu);
    if (interp_bridge_lle_master_deadline_reached(cpu)) {
        g_s8r_first_poll_fired = 1;
        return interp_bridge_lle_yield_unwind(cpu, S8R_PC);
    }
    cpu->master_cycles += 12;   /* the instruction at S8R_PC */
    cpu->A = 0x0103;
    cpu_aot_instruction_boundary(cpu);
    if (interp_bridge_lle_master_deadline_reached(cpu))
        return interp_bridge_lle_yield_unwind(cpu, S8R_PC + 1);
    abort();   /* the IRQ is due: the poll after the instruction takes it */
}
/* S_IO cases: LDA $2140 (m=1), STA $2100 (m=1), STA $2116 (m=0, a claimed word). */
static const struct { uint8_t op; uint16_t adr; int write, word; } k_io_cases[] = {
    {0xAD, 0x2140, 0, 0}, {0x8D, 0x2100, 1, 0}, {0x8D, 0x2116, 1, 1},
};
/* What region-paced emission does for one such instruction: open the window,
 * precharge fetch (+ internal clocks, none for these), access the bus through
 * the paced helpers (here g_cpu_aot_io directly), close it. */
static void fake_compiled_io(CpuState *cpu) {
    const uint32_t fetch = cpu_region_speed(FAKE_IO) + cpu_region_speed(FAKE_IO + 1) +
                           cpu_region_speed(FAKE_IO + 2);
    const uint64_t before = cpu->master_cycles;
    const int driving = g_interp_apu_driving;
    g_io_opened = interp_bridge_aot_io_begin(cpu, fetch, 3);
    if (!g_io_opened) return;
    g_io_driving_in = g_interp_apu_driving;
    cpu_add_aot_master_cycles(cpu, fetch);
    const uint64_t writes = g_interp_bridge_write_epoch;
    uint64_t reads[3], after[3];
    interp_bridge_test_read_epochs(reads);
    const uint16_t adr = k_io_cases[g_io_case].adr;
    if (!k_io_cases[g_io_case].write) cpu->A = g_cpu_aot_io->read8(cpu, 0, adr);
    else if (k_io_cases[g_io_case].word) g_cpu_aot_io->write16(cpu, 0, adr, cpu->A);
    else g_cpu_aot_io->write8(cpu, 0, adr, (uint8_t)cpu->A);
    g_io_writes = g_interp_bridge_write_epoch - writes;
    interp_bridge_test_read_epochs(after);
    for (int i = 0; i < 3; i++) g_io_reads[i] = after[i] - reads[i];
    interp_bridge_aot_io_end(cpu);
    g_io_charge = cpu->master_cycles - before;
    g_io_driving_restored = g_interp_apu_driving == driving && !g_cpu_aot_io;
}
RecompReturn cpu_dispatch_pc_paired(CpuState *cpu, uint32 pc24,
                                    uint8 frame_size) {
    cpu->host_return_valid = frame_size;
    if (g_io_case >= 0 && (pc24 & 0xFFFFFF) == FAKE_IO) {
        ++g_aot_called;
        fake_compiled_io(cpu);
        cpu->S = (uint16)(cpu->S + frame_size);   /* its RTS */
        return RECOMP_RETURN_NORMAL;
    }
    if (g_paired_return_probe && pc24 == g_paired_target) {
        ++g_aot_called;
        uint16_t lo = cpu_read8(cpu, 0, ++cpu->S);
        uint16_t hi = cpu_read8(cpu, 0, ++cpu->S);
        if (frame_size == 3) cpu->PB = cpu_read8(cpu, 0, ++cpu->S);
        g_paired_popped_pc = ((uint32_t)cpu->PB << 16) |
            (uint16_t)((lo | (hi << 8)) + 1u + g_paired_inline_bytes);
        /* Only bound the bridge run after this real guest-frame pop.
         * The arbitrary charge is not a hardware timing assertion. */
        cpu->master_cycles += 64;
        return RECOMP_RETURN_NORMAL;
    }
    if (g_aot_nested_deadline && pc24 == FAKE_AOT) {
        RecompReturn result = interp_tier_dispatch_balanced(
            cpu, 0x008300, FAKE_AOT, cpu->S, frame_size, false);
        if (result != RECOMP_RETURN_NORMAL) return result;
        /* This continuation must never run after the inner deadline. */
        ++g_after_nested_deadline;
        cpu->A = 0xdead;
        if (interp_bridge_lle_master_deadline_reached(cpu))
            return interp_bridge_lle_yield_unwind(cpu, 0x008104);
        return result;
    }
    if (g_aot_nested_deadline && pc24 == FAKE_AOT_2) {
        cpu->master_cycles = 200;
        if (interp_bridge_lle_master_deadline_reached(cpu))
            return interp_bridge_lle_yield_unwind(cpu, FAKE_AOT_2);
    }
    if (g_aot_skips_interp_owner && (pc24 & 0xFFFFFF) == FAKE_AOT) {
        /* Model interpreter outer -> interpreter inner -> compiled root ->
         * compiled child. The child manually discards the generated child and
         * root frames, then its RTS consumes the interpreted inner frame and
         * lands at the outer continuation. No generated ancestor owns that
         * PC, so the active interpreter must resume it directly. */
        g_aot_called++;
        const int base = g_recomp_stack_top;
        g_recomp_stack_top += 2;
        g_cpu_entry_s[base] = cpu->S;
        cpu->S = (uint16)(cpu->S - 2);       /* root JSRs compiled child */
        g_cpu_entry_s[base + 1] = cpu->S;
        const uint16 ret_s = (uint16)(cpu->S + 4); /* expose inner's frame */
        cpu->S = (uint16)(ret_s +
            (g_aot_skips_interp_owner == 3 ? 3 : 2)); /* final RTS/RTL */
        g_owner_target_result =
            interp_bridge_return_targets_owner(ret_s, cpu->S);
        g_recomp_stack_top = base;
        if (g_owner_target_result)
            return interp_bridge_lle_yield_unwind(cpu, 0x008003);
        return RECOMP_RETURN_NORMAL;
    }
    if (g_aot_runs_interrupt && (pc24 & 0xFFFFFF) == FAKE_AOT) {
        g_aot_called++;
        cpu_push_interrupt_frame_at(cpu, 0x008100);
        g_aot_interrupt_rc = interp_bridge_run_interrupt(cpu, 0x008300);
        cpu->S = (uint16)(cpu->S + frame_size);
        return RECOMP_RETURN_NORMAL;
    }
    if (g_aot_gap_walks_into_wait && (pc24 & 0xFFFFFF) == FAKE_AOT) {
        /* An unresolved dispatch inside the compiled body opens a NESTED gap
         * frame (yield_pc == 0), and the interpreted routine it lands in walks
         * into the program's cooperative wait primitive. */
        g_aot_called++;
        return interp_tier_dispatch_balanced(cpu, 0x008300, 0x008000,
                                             cpu->S, frame_size, false);
    }
    if (g_aot_deadline_unwind && (pc24 & 0xFFFFFF) == FAKE_AOT) {
        g_aot_called++;
        if (g_aot_paced_boundary == 2) {
            /* A boundary reported earlier, then clocks without one. */
            cpu->master_cycles = 150;
            cpu_aot_instruction_boundary(cpu);
        }
        cpu->master_cycles = 200;
        /* The body reprograms the comparator, or the IRQ line rises or is
         * acknowledged ($4211), before its next instruction boundary. */
        if (g_test_irq_relatch) g_test_irq_latch = g_test_irq_relatch;
        if (g_test_irq_raise) g_test_snes.inIrq = g_test_irq_raise == 1;
        /* Generated code records the I its block's last instruction polled
         * with (emit_function: CLI/SEI/REP/SEP/PLP ending a block). */
        if (g_aot_poll_i) interp_bridge_irq_poll_sampled(cpu, (uint8)(g_aot_poll_i - 1));
        /* Region-paced emission reports the boundary right before its
         * deadline poll; aggregate emission polls without one. */
        if (g_aot_paced_boundary == 1) cpu_aot_instruction_boundary(cpu);
        if (interp_bridge_lle_master_deadline_reached(cpu))
            return interp_bridge_lle_yield_unwind(cpu, 0x008100);
        cpu->A = 0x0100;
        cpu->S = (uint16)(cpu->S + frame_size);
        return RECOMP_RETURN_NORMAL;
    }
    if (g_s8r_frame && (pc24 & 0xFFFFFF) == FAKE_AOT) {
        /* S8r: the compiled root's first instruction, then an IRQ deadline at
         * the boundary before S8R_PC suspends it (its slot just popped). */
        g_aot_called++;
        cpu->master_cycles = 200;
        cpu_aot_instruction_boundary(cpu);
        g_recomp_yield_popped_top = g_recomp_stack_top;
        if (interp_bridge_lle_master_deadline_reached(cpu))
            return interp_bridge_lle_yield_unwind(cpu, S8R_PC);
        abort();
    }
    if (g_aot_skips_root && (pc24 & 0xFFFFFF) == FAKE_AOT) {
        /* Model a compiled root whose nested helper consumes the root's guest
         * JSL frame and returns SKIP_1 through the root host frame. The owning
         * interpreter must consume that one skip and continue after its JSL. */
        g_aot_called++;
        cpu->S = (uint16)(cpu->S + frame_size);
        return RECOMP_RETURN_SKIP_1;
    }
    if (g_aot_double_rewrite && (pc24 & 0xFFFFFF) == FAKE_AOT) {
        /* Computed-RTS dispatcher shape: a synthetic handler address is
         * pushed and immediately popped, so the interpreted caller's real
         * JSR frame remains on the guest stack.  Continue at the selected
         * handler through the rewritten-return bridge. */
        g_aot_called++;
        return interp_tier_dispatch_rewritten_return(cpu, 0x008300, 0x0081FE);
    }
    if (g_aot_double_rewrite && (pc24 & 0xFFFFFF) == FAKE_AOT_2) {
        /* Later in that interpreted handler, a second AOT helper performs
         * PLA; PLA; RTS: consume its own JSR frame plus the dispatcher's
         * preserved caller frame, then resume the interpreted grandparent. */
        g_aot_called++;
        cpu->S = (uint16)(cpu->S + 4);
        return interp_tier_dispatch_rewritten_return(cpu, 0x008003, 0x0082FE);
    }
    if (g_aot_tail_chain_probe && (pc24 & 0xFFFFFF) == FAKE_AOT) {
        const int base = g_recomp_stack_top;
        g_recomp_stack_top += 3;
        g_cpu_entry_s[base] = 0x01FA;
        g_cpu_entry_s[base + 1] = 0x01FA;
        g_cpu_entry_s[base + 2] = 0x01FA;
        g_tail_chain_direct = interp_bridge_has_direct_paired_bounce();
        g_cpu_entry_s[base + 1] = 0x01F8; /* materialized nested JSR */
        g_nested_chain_direct = interp_bridge_has_direct_paired_bounce();
        g_recomp_stack_top = base;
        cpu->S = (uint16)(cpu->S + frame_size);
        return RECOMP_RETURN_NORMAL;
    }
    if (g_aot_interp_nlr && (pc24 & 0xFFFFFF) == FAKE_AOT) {
        /* Model PLA; PLA; RTS in a direct AOT bounce: consume the AOT JSR
         * frame plus its interpreted caller's JSR frame, then continue in
         * the interpreted grandparent at $8003. */
        g_aot_called++;
        cpu->S = (uint16)(cpu->S + 4);
        return interp_tier_dispatch_rewritten_return(cpu, 0x008003, 0x0081FE);
    }
    if (g_aot_nested_rewrite && (pc24 & 0xFFFFFF) == FAKE_AOT) {
        /* Model bridge -> compiled root -> compiled parent -> rewritten-return
         * callee.  The rewritten landing is the parent's PLB/PLP/RTL epilogue;
         * interpreting it consumes only that parent's guest frame.  SKIP_1
         * then removes the matching host parent and the compiled root resumes,
         * eventually returning normally to the bridge. */
        g_aot_called++;
        g_recomp_stack_top++;                 /* paired AOT root */
        g_cpu_entry_s[g_recomp_stack_top - 1] = cpu->S;

        cpu_write8(cpu, 0, cpu->S, 0x00); cpu->S--; /* parent JSL bank */
        cpu_write8(cpu, 0, cpu->S, 0x81); cpu->S--; /* return high */
        cpu_write8(cpu, 0, cpu->S, 0x7F); cpu->S--; /* return low ($8180) */
        cpu_write8(cpu, 0, cpu->S, cpu->P); cpu->S--;  /* parent PHP */
        cpu_write8(cpu, 0, cpu->S, cpu->DB); cpu->S--; /* parent PHB */
        g_recomp_stack_top += 2;              /* parent + rewrite callee */
        g_cpu_entry_s[g_recomp_stack_top - 2] = (uint16)(cpu->S + 2);
        g_cpu_entry_s[g_recomp_stack_top - 1] = cpu->S;

        RecompReturn r = interp_tier_dispatch_rewritten_return(
            cpu, 0x008200, 0x0081FE);
        g_recomp_stack_top -= 2;
        if (r != RECOMP_RETURN_SKIP_1) {
            g_recomp_stack_top--;
            return r;
        }

        cpu->A = (uint16)(cpu->A + 0x0100);  /* root continued after parent */
        cpu->S = (uint16)(cpu->S + frame_size); /* root returns to bridge */
        g_recomp_stack_top--;
        return RECOMP_RETURN_NORMAL;
    }
    if (g_aot_crosses_interp_owner &&
        (pc24 & 0xFFFFFF) == FAKE_AOT) {
        /* Compiled root calls an untranslated routine, creating a nested
         * interpreter below the root's live host frame. */
        g_aot_called++;
        g_recomp_stack_top++;
        g_cpu_entry_s[g_recomp_stack_top - 1] = cpu->S;
        cpu_write8(cpu, 0, cpu->S, 0x81); cpu->S--;
        cpu_write8(cpu, 0, cpu->S, 0x7F); cpu->S--;
        RecompReturn r = interp_tier_run_call_frame(
            cpu, 0x008400, 0x0081F0, 2, NULL);
        g_recomp_stack_top--;
        if (r == RECOMP_RETURN_SKIP_1)
            return RECOMP_RETURN_NORMAL;
        return r;
    }
    if (g_aot_crosses_interp_owner &&
        (pc24 & 0xFFFFFF) == FAKE_AOT_2) {
        /* Consume this call frame and the nested interpreter owner's frame,
         * leaving the rewritten continuation in the compiled root. */
        g_aot_called++;
        g_recomp_stack_top++;
        g_cpu_entry_s[g_recomp_stack_top - 1] = cpu->S;
        cpu->S = (uint16)(cpu->S + frame_size + 2);
        RecompReturn r = interp_tier_dispatch_rewritten_return(
            cpu, 0x008200, 0x0082FE);
        g_recomp_stack_top--;
        return r;
    }
    if (g_aot_rewrites_return && (pc24 & 0xFFFFFF) == FAKE_AOT) {
        g_aot_called++;
        g_recomp_stack_top++;
        cpu->S = (uint16)(cpu->S + frame_size); /* rewritten RTS/RTL popped it */
        RecompReturn r = interp_tier_dispatch_rewritten_return(
            cpu, 0x008200, 0x0081FE);
        g_recomp_stack_top--;
        return r;
    }
    return cpu_dispatch_pc(cpu, pc24, cpu->S);
}

static int g_fail = 0, g_check = 0;
#define CHECK(cond, ...) do { g_check++; if (!(cond)) { \
    g_fail++; printf("    FAIL: "); printf(__VA_ARGS__); printf("\n"); } } while (0)

static void init_cpu(void) {
    memset(&g_c, 0, sizeof g_c);
    g_c.S = 0x01FF; g_c.emulation = 1; g_c.m_flag = 1; g_c.x_flag = 1;
    g_c._flag_I = 1; g_c.ram = RAM; cpu_mirrors_to_p(&g_c);
}
static void load(uint32 pc24, const uint8_t *code, int len) {
    memcpy(&RAM[pc24 & 0xFFFFFF], code, (size_t)len);
}

static unsigned hook_order,hook_a,hook_b,hook_c,hook_dest;
static void observe_a(CpuState *cpu,uint32_t pc) {
    (void)pc;++hook_a;hook_order=hook_order*10+1;cpu->X=0x23;
}
static void redirect_b(CpuState *cpu,uint32_t pc) {
    (void)cpu;(void)pc;++hook_b;hook_order=hook_order*10+2;
    interp_bridge_pre_opcode_redirect(0x008010);
}
static void forbidden_c(CpuState *cpu,uint32_t pc) {(void)cpu;(void)pc;++hook_c;}
static unsigned mutable_order;
static void mutable_late(CpuState *cpu,uint32_t pc) {
    (void)cpu;(void)pc;mutable_order=mutable_order*10+3;
}
static void mutable_add_late(CpuState *cpu,uint32_t pc) {
    (void)cpu;mutable_order=mutable_order*10+2;
    interp_bridge_add_pre_opcode_hook(pc,mutable_late);
}
static void mutable_remove_self(CpuState *cpu,uint32_t pc) {
    (void)cpu;mutable_order=mutable_order*10+1;
    interp_bridge_remove_pre_opcode_hook(pc,mutable_remove_self);
}
/* S17: a "device" that answers on the 10th time the loop head is reached. */
static unsigned g_poll_visits;
static uint32_t g_poll_answer_addr;
static uint8_t g_poll_answer_value;
static void poll_device(CpuState *cpu, uint32_t pc) {
    (void)cpu; (void)pc;
    if (++g_poll_visits == 10)
        RAM[g_poll_answer_addr & 0xFFFFFF] = g_poll_answer_value;
}
/* Run `code` at $8000 as a cooperative-scheduler task whose RTS lands in the
 * scheduler's own wait at $8100 (LDA $20; BNE self, flag value 0). */
static int run_poll_task(const uint8_t *code, int len) {
    static const uint8_t scheduler_wait[] = {0xAD,0x20,0x00, 0xD0,0xFB};
    load(0x8000, code, len);
    load(0x8100, scheduler_wait, sizeof scheduler_wait);
    cpu_write8(&g_c, 0, g_c.S, 0x80); g_c.S--;
    cpu_write8(&g_c, 0, g_c.S, 0xFF); g_c.S--;
    return interp_bridge_run_loop(&g_c, 0x008000, 0x008100, 0x0020, 0);
}
static int resume_ring_has(uint64_t since, int site, int kind) {
    InterpResumeEvent e;
    for (uint64_t q = since; q < interp_bridge_resume_total(); q++)
        if (interp_bridge_resume_get(q, &e) && e.site == site && e.kind == kind)
            return 1;
    return 0;
}
static void observe_dest(CpuState *cpu,uint32_t pc) {(void)cpu;(void)pc;++hook_dest;}
/* S18: interpreted opcodes, counted through the bridge's per-opcode hook. */
static unsigned g_s18_steps;
static void s18_count(uint32_t pc24, int m, int x) {(void)pc24;(void)m;(void)x;++g_s18_steps;}

/* S18: one whole-program run of `code` at $00:8900 to a master deadline
 * 50000 master clocks out. `declare`: 0 clears every idle poll, S18_KEEP
 * leaves the table as it is, any other value is the one poll declared. What
 * is recorded is everything a replay must reproduce: guest clocks, the exit
 * and its PC, registers, open bus, APU flushes and memory. */
#define S18_KEEP 0xFFFFFFFFu
static uint64_t g_s18_span = 50000;   /* master clocks to the deadline */
typedef struct {
    int rc, site; uint64_t master, cycles; uint32_t resume;
    uint16_t a, x, y, s; uint8_t p, open_bus;
    unsigned syncs, interpreted; uint32_t ram_sum;
    uint64_t scpu_interp, scpu_replayed;   /* counter deltas */
} S18Run;
/* A second interpreter core, as a coprocessor owns one: NOPs from flat memory.
 * Like sa1.c it reports each opcode's cycles under its own domain. */
static uint8_t g_cop_mem[0x10000];
static uint8_t cop_read(void *m, uint32_t a) { (void)m; return g_cop_mem[a & 0xFFFF]; }
static void cop_write(void *m, uint32_t a, uint8_t v) { (void)m; g_cop_mem[a & 0xFFFF] = v; }
static void cop_run(unsigned n) {
    Interp816 *c = interp816_init(NULL, cop_read, cop_write);
    memset(g_cop_mem, 0xEA, sizeof g_cop_mem);
    c->pc = 0x1000; c->k = 0;
    for (unsigned i = 0; i < n; i++)
        interp816_account(INTERP816_DOMAIN_SA1, (uint64_t)interp816_runOpcode(c));
    interp816_free(c);
}
static S18Run s18_run(const uint8_t *code, int len, uint32_t declare, int i_flag) {
    S18Run r; memset(&r, 0, sizeof r);
    memset(RAM, 0, MEMSZ); init_cpu();
    g_c.emulation = 0; g_c._flag_I = (uint8)(i_flag ? 1 : 0);
    cpu_mirrors_to_p(&g_c);
    load(0x8900, code, len);
    RAM[0x2140] = 0xAA;                       /* an APU port that reads non-zero */
    interp_bridge_reset_dynamic_cache();
    if (declare != S18_KEEP) {
        interp_bridge_clear_idle_polls();
        if (declare) interp_bridge_set_idle_poll(declare);
    }
    g_c.master_cycles = 1000;
    interp_bridge_set_master_deadline(1000 + g_s18_span);
    const unsigned syncs0 = g_relative_syncs;
    const uint64_t ev0 = interp_bridge_resume_total();
    InterpExecutionShare sh0, sh1;
    InterpExecutionShareGet(&sh0);
    g_s18_steps = 0;
    g_interp_bridge_pc_hook = s18_count;
    r.rc = interp_bridge_run_until_quiescent(&g_c, 0x008900);
    g_interp_bridge_pc_hook = NULL;
    interp_bridge_set_master_deadline(0);
    cpu_mirrors_to_p(&g_c);
    r.master = g_c.master_cycles; r.cycles = g_c.cycles;
    InterpExecutionShareGet(&sh1);
    r.scpu_interp = sh1.interp_cycles - sh0.interp_cycles;
    r.scpu_replayed = sh1.scpu_replayed_cycles - sh0.scpu_replayed_cycles;
    r.resume = interp_bridge_lle_resume_pc();
    r.site = -1;
    { InterpResumeEvent e;
      const uint64_t n = interp_bridge_resume_total();
      if (n > ev0 && interp_bridge_resume_get(n - 1, &e)) r.site = e.site; }
    r.a = g_c.A; r.x = g_c.X; r.y = g_c.Y; r.s = g_c.S; r.p = g_c.P;
    r.open_bus = g_c.open_bus;
    r.syncs = g_relative_syncs - syncs0; r.interpreted = g_s18_steps;
    for (uint32_t i = 0; i < 0x2000; i++) r.ram_sum = r.ram_sum * 31u + RAM[i];
    for (uint32_t i = 0; i < 0x20000; i++) r.ram_sum = r.ram_sum * 31u + RAM[0x7E0000 + i];
    return r;
}
/* S18: a hook that replaces the NOP at $00:8906 (redirects past it). */
static void s18_redirect_past_nop(CpuState *cpu, uint32_t pc) {
    (void)cpu; (void)pc;
    interp_bridge_pre_opcode_redirect(0x008907);
}
static int s18_same(const S18Run *a, const S18Run *b) {
    return a->rc == b->rc && a->site == b->site && a->master == b->master &&
           a->cycles == b->cycles && a->resume == b->resume && a->a == b->a &&
           a->x == b->x && a->y == b->y && a->s == b->s && a->p == b->p &&
           a->open_bus == b->open_bus && a->syncs == b->syncs &&
           a->ram_sum == b->ram_sum;
}
static void s18_print(const char *what, const S18Run *r) {
    printf("    %s: rc=%d site=%d master=%llu cycles=%llu resume=$%06X A=%04X "
           "S=%04X P=%02X flushes=%u interpreted=%u\n", what, r->rc, r->site,
           (unsigned long long)r->master, (unsigned long long)r->cycles,
           (unsigned)r->resume, r->a, r->s, r->p, r->syncs, r->interpreted);
}

/* S19: one whole-program run of `code` at $00:8A00 to a master deadline, the
 * interpreted opcodes counted through the per-opcode hook. The count is where
 * the quiescent detector fired (or the deadline stopped the run): it pins the
 * detector's match and repeat semantics, step for step. */
static unsigned g_s19_steps;
static void s19_count(uint32_t pc24, int m, int x) {(void)pc24;(void)m;(void)x;++g_s19_steps;}
typedef struct { int rc, site; unsigned steps; uint32_t resume; uint16_t a; } S19Run;
static S19Run s19_run(const uint8_t *code, int len, int x16) {
    S19Run r; memset(&r, 0, sizeof r);
    memset(RAM, 0, MEMSZ); init_cpu();
    g_c.emulation = 0; g_c.x_flag = x16 ? 0 : 1; cpu_mirrors_to_p(&g_c);
    load(0x8A00, code, len);
    interp_bridge_reset_dynamic_cache();
    g_c.master_cycles = 1000;
    interp_bridge_set_master_deadline(1000 + 400000);
    const uint64_t ev0 = interp_bridge_resume_total();
    g_s19_steps = 0;
    g_interp_bridge_pc_hook = s19_count;
    r.rc = interp_bridge_run_until_quiescent(&g_c, 0x008A00);
    g_interp_bridge_pc_hook = NULL;
    interp_bridge_set_master_deadline(0);
    r.steps = g_s19_steps;
    r.resume = interp_bridge_lle_resume_pc();
    r.a = g_c.A;
    r.site = -1;
    { InterpResumeEvent e;
      const uint64_t n = interp_bridge_resume_total();
      if (n > ev0 && interp_bridge_resume_get(n - 1, &e)) r.site = e.site; }
    return r;
}

/* Interrupt poll timing: the 65816 polls at the start of each instruction's
 * last cycle, and CLI, SEI, REP, SEP and PLP write I after that poll (bsnes
 * wdc65816/instructions-other.cpp:94-118,214-220). RTI pulls P before its
 * last cycle (instructions-pc.cpp:105-119). One whole-program run of `code`
 * at $00:8900, native mode; `raise_at` raises the IRQ line as the
 * instruction there starts (so the poll after it sees the line), 0 = the
 * line is up from the start. Returns the resume PC and the exit site. */
static uint32_t g_irq_raise_at;
static void irq_raise_hook(uint32_t pc24, int m, int x) {
    (void)m; (void)x;
    if (g_irq_raise_at && (pc24 & 0xFFFFFFu) == g_irq_raise_at) g_test_snes.inIrq = true;
}
static uint32_t irq_poll_run(const uint8_t *code, int len, int i_flag,
                             uint32_t raise_at, uint8_t pulled_p, int *site) {
    memset(RAM, 0, MEMSZ); init_cpu();
    g_c.emulation = 0; g_c._flag_I = (uint8)(i_flag ? 1 : 0);
    cpu_mirrors_to_p(&g_c);
    load(0x8900, code, len);
    /* PLP/RTI pull P from $0200; RTI then returns to $00:8A00 (NOPs). */
    RAM[0x0200] = pulled_p; RAM[0x0201] = 0x00; RAM[0x0202] = 0x8A; RAM[0x0203] = 0x00;
    memset(&RAM[0x8A00], 0xEA, 16);
    interp_bridge_reset_dynamic_cache();
    interp_bridge_clear_idle_polls();
    interp_bridge_irq_poll_reset();
    g_test_snes.inIrq = raise_at == 0;
    g_irq_raise_at = raise_at;
    g_c.master_cycles = 1000;
    interp_bridge_set_master_deadline(1000 + 50000);
    const uint64_t ev0 = interp_bridge_resume_total();
    g_interp_bridge_pc_hook = irq_raise_hook;
    (void)interp_bridge_run_until_quiescent(&g_c, 0x008900);
    g_interp_bridge_pc_hook = NULL;
    interp_bridge_set_master_deadline(0);
    g_irq_raise_at = 0;
    g_test_snes.inIrq = false;
    *site = -1;
    { InterpResumeEvent e;
      const uint64_t n = interp_bridge_resume_total();
      if (n > ev0 && interp_bridge_resume_get(n - 1, &e)) *site = e.site; }
    return interp_bridge_lle_resume_pc();
}
static void irq_poll_timing_cases(void) {
    static const struct {
        const char *what;
        uint8_t code[8]; int len, i_flag; uint32_t raise_at; uint8_t pulled_p;
        uint32_t resume;   /* the IRQ is taken here (site irq_pending) */
    } cases[] = {
        /* NOP / x / NOP / NOP / BRA -2 */
        {"I clear: taken after the next instruction",
         {0xEA,0xEA,0xEA,0x80,0xFE}, 5, 0, 0, 0, 0x008901},
        {"CLI: taken one instruction later",
         {0xEA,0x58,0xEA,0xEA,0x80,0xFE}, 6, 1, 0, 0, 0x008903},
        {"REP #$04: taken one instruction later",
         {0xEA,0xC2,0x04,0xEA,0xEA,0x80,0xFE}, 7, 1, 0, 0, 0x008904},
        {"PLP clearing I: taken one instruction later",
         {0xEA,0x28,0xEA,0xEA,0x80,0xFE}, 6, 1, 0, 0x30, 0x008903},
        {"SEI: an IRQ raised during it is still taken after it",
         {0xEA,0x78,0xEA,0xEA,0x80,0xFE}, 6, 0, 0x008901, 0, 0x008902},
        {"SEP #$04: an IRQ raised during it is still taken after it",
         {0xEA,0xE2,0x04,0xEA,0xEA,0x80,0xFE}, 7, 0, 0x008901, 0, 0x008903},
        {"PLP setting I: an IRQ raised during it is still taken after it",
         {0xEA,0x28,0xEA,0xEA,0x80,0xFE}, 6, 0, 0x008901, 0x34, 0x008902},
        {"RTI restoring I clear: taken right after it",
         {0xEA,0x40}, 2, 1, 0, 0x30, 0x008A00},
    };
    printf("IRQ poll timing (CLI/SEI/REP/SEP/PLP poll before writing I)\n");
    for (unsigned k = 0; k < sizeof cases / sizeof cases[0]; k++) {
        int site;
        const uint32_t resume = irq_poll_run(cases[k].code, cases[k].len, cases[k].i_flag,
                                             cases[k].raise_at, cases[k].pulled_p, &site);
        CHECK(resume == cases[k].resume && site == INTERP_RESUME_SITE_IRQ_PENDING,
              "%s: resume=$%06X site=%d exp $%06X site=%d", cases[k].what,
              (unsigned)resume, site, (unsigned)cases[k].resume,
              (int)INTERP_RESUME_SITE_IRQ_PENDING);
    }
    /* SEI with the line still low at its poll: masked, no IRQ. */
    { static const uint8_t code[] = {0xEA,0x78,0xEA,0xEA,0x80,0xFE};
      int site;
      (void)irq_poll_run(code, sizeof code, 0, 0x008902, 0, &site);
      CHECK(site != INTERP_RESUME_SITE_IRQ_PENDING,
            "SEI, line raised after it: site=%d exp not irq_pending", site); }
    /* A frame driver reads the same poll after the run: after CLI, I set. */
    { static const uint8_t code[] = {0x58,0xEA};
      memset(RAM, 0, MEMSZ); init_cpu();
      g_c.emulation = 0; g_c._flag_I = 1; cpu_mirrors_to_p(&g_c);
      load(0x8900, code, sizeof code);
      interp_bridge_reset_dynamic_cache();
      interp_bridge_irq_poll_reset();
      g_c.master_cycles = 1000;
      /* The deadline stops the run at the boundary right after CLI. */
      interp_bridge_set_master_deadline(1001);
      g_interp_bridge_pc_hook = NULL;
      (void)interp_bridge_run_until_quiescent(&g_c, 0x008900);
      interp_bridge_set_master_deadline(0);
      CHECK(interp_bridge_lle_resume_pc() == 0x008901 && !g_c._flag_I &&
            interp_bridge_irq_poll_i(&g_c) == 1,
            "after CLI: resume=$%06X I=%d poll I=%d exp $008901 0 1",
            (unsigned)interp_bridge_lle_resume_pc(), g_c._flag_I,
            interp_bridge_irq_poll_i(&g_c));
      /* An interrupt entry polls with I set itself and drops the record. */
      interp_bridge_irq_poll_reset();
      CHECK(interp_bridge_irq_poll_i(&g_c) == 0, "after reset: poll I=%d exp live 0",
            interp_bridge_irq_poll_i(&g_c));
      /* Any later instruction moves the cycle count on: the record is stale. */
      interp_bridge_irq_poll_sampled(&g_c, 1);
      g_c.cycles += 2;
      CHECK(interp_bridge_irq_poll_i(&g_c) == 0, "stale record: poll I=%d exp live 0",
            interp_bridge_irq_poll_i(&g_c));
      interp_bridge_irq_poll_reset(); }
}
static uint8_t *g_cart_rom_saved;

/* S30: idle-loop fast-forward (docs/IDLE_POLL.md, "Table loops"). Each case
 * runs a loop whole-program to a master deadline twice: spinning (no table)
 * and with a table entry for it. Everything a skip must reproduce is
 * recorded: exit, resume PC and site, master clock (the IRQ entry clock for an
 * IRQ exit), cycles, registers, open bus, refresh stalls, APU flushes and the
 * APU time they carried, memory. */
static IdleLoopStep g_ff_steps[8];
static IdleLoopEntry g_ff_entry;
static IdleLoopTable g_ff_table = { &g_ff_entry, 1, g_ff_steps };
static uint32_t ff_hash(const uint8_t *p, unsigned n) {
    uint32_t h = 0x811C9DC5u;
    for (unsigned i = 0; i < n; i++) h = (h ^ p[i]) * 0x01000193u;
    return h;
}
/* The entry the recompiler emits for `code` at $00:8900 (tests/v2/
 * test_idle_loops.py checks the scanner produces these steps). */
static void ff_entry(const uint8_t *code, unsigned len, uint8_t mx,
                     const IdleLoopStep *steps, unsigned n) {
    memcpy(g_ff_steps, steps, n * sizeof *steps);
    g_ff_entry.rom_offset = 0x008900u;
    g_ff_entry.hash = ff_hash(code, len);
    g_ff_entry.first_step = 0;
    g_ff_entry.mx = mx;
    g_ff_entry.len = (uint8_t)len;
    g_ff_entry.n_steps = (uint8_t)n;
}
typedef struct {
    int rc, site; uint64_t master, cycles; uint32_t resume;
    uint16_t a, x, y, s; uint8_t p, open_bus;
    unsigned flushes, interpreted; uint64_t stalls; double apu;
    uint32_t ram_sum; uint64_t skipped, mismatches;
} FfRun;
static struct { int i, m, x; uint16_t d, xr, sp; uint64_t span, irq_at, hdma_at, hdma_stall;
                uint16_t start; uint32_t hdma_store; uint64_t hdma_then; } g_ff;
static FfRun ff_run(const uint8_t *code, int len, int table) {
    FfRun r; memset(&r, 0, sizeof r);
    memset(RAM, 0, MEMSZ); init_cpu();
    g_c.emulation = 0; g_c._flag_I = (uint8)g_ff.i;
    g_c.m_flag = (uint8)g_ff.m; g_c.x_flag = (uint8)g_ff.x;
    g_c.D = g_ff.d; g_c.X = g_ff.xr;
    if (g_ff.sp) g_c.S = g_ff.sp;
    cpu_mirrors_to_p(&g_c);
    load(0x8900, code, len);
    RAM[0x2140] = 0xAA;                       /* an APU port that reads non-zero */
    RAM[0x7E2000] = 0;
    interp_bridge_reset_dynamic_cache();
    interp_bridge_select_idle_loops(table ? &g_ff_table : NULL);
    g_c.master_cycles = 1000;
    g_test_snes.beamMasterLast = 1000;
    g_test_snes.inIrq = false;
    g_test_snes.apuCatchupCycles = 0;
    g_test_irq_master = g_ff.irq_at;
    g_test_stall_at = g_ff.hdma_at ? g_ff.hdma_at : UINT64_MAX;
    g_test_stall_clocks = (uint32_t)g_ff.hdma_stall;
    g_test_refresh_upto = 0; g_test_refresh_stalls = 0;
    interp_bridge_set_master_deadline(1000 + g_ff.span);
    InterpIdleFfStats st0, st1;
    interp_bridge_idle_ff_stats(&st0);
    const unsigned syncs0 = g_relative_syncs;
    const uint64_t ev0 = interp_bridge_resume_total();
    g_test_stall_store = g_ff.hdma_store;
    g_test_stall_then = g_ff.hdma_then ? g_ff.hdma_then : UINT64_MAX;
    g_s18_steps = 0;
    g_interp_bridge_pc_hook = s18_count;
    r.rc = interp_bridge_run_until_quiescent(&g_c, 0x008900u + g_ff.start);
    g_interp_bridge_pc_hook = NULL;
    interp_bridge_set_master_deadline(0);
    interp_bridge_select_idle_loops(NULL);
    interp_bridge_idle_ff_stats(&st1);
    cpu_mirrors_to_p(&g_c);
    r.master = g_c.master_cycles; r.cycles = g_c.cycles;
    r.resume = interp_bridge_lle_resume_pc();
    r.site = -1;
    { InterpResumeEvent e;
      const uint64_t n = interp_bridge_resume_total();
      if (n > ev0 && interp_bridge_resume_get(n - 1, &e)) r.site = e.site; }
    r.a = g_c.A; r.x = g_c.X; r.y = g_c.Y; r.s = g_c.S; r.p = g_c.P;
    r.open_bus = g_c.open_bus;
    r.flushes = g_relative_syncs - syncs0; r.interpreted = g_s18_steps;
    r.stalls = g_test_refresh_stalls; r.apu = g_test_snes.apuCatchupCycles;
    for (uint32_t i = 0; i < 0x2000; i++) r.ram_sum = r.ram_sum * 31u + RAM[i];
    for (uint32_t i = 0; i < 0x20000; i++) r.ram_sum = r.ram_sum * 31u + RAM[0x7E0000 + i];
    r.skipped = st1.iterations - st0.iterations;
    r.mismatches = st1.model_mismatches - st0.model_mismatches;
    g_test_irq_master = 0; g_test_stall_at = UINT64_MAX; g_test_snes.inIrq = false;
    g_test_stall_store = 0; g_test_stall_then = UINT64_MAX;
    return r;
}
static int ff_same(const FfRun *a, const FfRun *b) {
    return a->rc == b->rc && a->site == b->site && a->master == b->master &&
           a->cycles == b->cycles && a->resume == b->resume && a->a == b->a &&
           a->x == b->x && a->y == b->y && a->s == b->s && a->p == b->p &&
           a->open_bus == b->open_bus && a->flushes == b->flushes &&
           a->stalls == b->stalls && a->apu == b->apu && a->ram_sum == b->ram_sum;
}
static void ff_print(const char *what, const FfRun *r) {
    printf("    %s: rc=%d site=%d master=%llu cycles=%llu resume=$%06X A=%04X "
           "P=%02X flushes=%u stalls=%llu apu=%.6f interpreted=%u skipped=%llu\n",
           what, r->rc, r->site, (unsigned long long)r->master,
           (unsigned long long)r->cycles, (unsigned)r->resume, r->a, r->p,
           r->flushes, (unsigned long long)r->stalls, r->apu, r->interpreted,
           (unsigned long long)r->skipped);
}
/* Spinning and fast-forwarded must be identical; `skips` says whether the
 * table run must have skipped (1, or 2 for any skip), must not have (0), or
 * either (-1). */
static void ff_case(const char *what, const uint8_t *code, int len, int skips) {
    const FfRun spin = ff_run(code, len, 0);
    const FfRun ff = ff_run(code, len, 1);
    const int same = ff_same(&spin, &ff);
    if (!same) { ff_print("spin", &spin); ff_print("ff", &ff); }
    CHECK(same, "%s: fast-forward differs from spinning", what);
    CHECK(spin.skipped == 0 && ff.mismatches == 0,
          "%s: spinning skipped %llu, table model mismatches %llu", what,
          (unsigned long long)spin.skipped, (unsigned long long)ff.mismatches);
    if (skips < 0) {
    } else if (skips == 2)
        CHECK(ff.skipped > 0, "%s: exp some skips", what);
    else if (skips)
        CHECK(ff.skipped > 0 && ff.interpreted * 4 < spin.interpreted,
              "%s: skipped %llu iterations, interpreted %u of %u", what,
              (unsigned long long)ff.skipped, ff.interpreted, spin.interpreted);
    else
        CHECK(ff.skipped == 0 && ff.interpreted == spin.interpreted,
              "%s: exp no skip, skipped %llu", what, (unsigned long long)ff.skipped);
}

static void idle_loop_ff_cases(void) {
    static const uint8_t wait_dp[] = {0xA5,0x10, 0xF0,0xFC};          /* LDA $10 / BEQ */
    static const IdleLoopStep wait_dp_steps[] = {
        { 0, 0xA5, 2, 3, IDLE_STEP_DP, 1, SNES_MODE_DP, 0x10 },
        { 2, 0xF0, 2, 3, IDLE_STEP_CLOSING, 0, 255, 0 },
    };
    g_cart_rom_saved = g_test_cart.rom;
    g_test_cart.rom = RAM;
    g_test_refresh_lines = 1;
    memset(&g_ff, 0, sizeof g_ff);
    g_ff.i = 1; g_ff.m = 1; g_ff.x = 1;

    printf("[S30] idle-loop fast-forward: same as spinning to each deadline\n");
    ff_entry(wait_dp, sizeof wait_dp, 3, wait_dp_steps, 2);
    { static const uint64_t spans[] = {700, 5000, 12345, 20011, 50000, 50003, 151564};
      for (unsigned k = 0; k < sizeof spans / sizeof *spans; k++) {
          char what[64]; snprintf(what, sizeof what, "deadline +%llu", (unsigned long long)spans[k]);
          g_ff.span = spans[k];
          ff_case(what, wait_dp, sizeof wait_dp, spans[k] < 1000 ? 2 : 1);
      } }

    printf("[S30] the H-IRQ is taken at the same boundary and clock\n");
    g_test_snes.hIrqEnabled = true;
    g_ff.i = 0; g_ff.span = 50000;
    { static const uint64_t at[] = {7001, 7020, 7021, 31337};
      for (unsigned k = 0; k < sizeof at / sizeof *at; k++) {
          char what[64]; snprintf(what, sizeof what, "H-IRQ at +%llu", (unsigned long long)at[k]);
          g_ff.irq_at = 1000 + at[k];
          ff_case(what, wait_dp, sizeof wait_dp, 1);
          const FfRun r = ff_run(wait_dp, sizeof wait_dp, 1);
          CHECK(r.site == INTERP_RESUME_SITE_IRQ_PENDING && r.master >= g_ff.irq_at,
                "%s: exp an IRQ exit, site=%d", what, r.site);
      } }
    /* With I set the latch still bounds a skip (it stops the beam walk), and
     * the run goes on to the deadline; once latched, nothing more is skipped. */
    g_ff.i = 1; g_ff.irq_at = 1000 + 9000;
    ff_case("H-IRQ armed, I set", wait_dp, sizeof wait_dp, 2);
    g_ff.irq_at = 0;
    g_test_snes.hIrqEnabled = false;

    printf("[S30] an HDMA stall lands at the same boundary\n");
    g_ff.hdma_at = 1000 + 9000; g_ff.hdma_stall = 120;
    ff_case("HDMA stall", wait_dp, sizeof wait_dp, 1);
    /* A stall longer than the margin, then an IRQ: charged late, it would put
     * the IRQ at another boundary. */
    g_test_snes.hIrqEnabled = true; g_ff.i = 0;
    g_ff.hdma_stall = 1000;
    { static const uint64_t at[] = {9400, 9900, 10003, 10150};
      for (unsigned k = 0; k < sizeof at / sizeof *at; k++) {
          char what[64]; snprintf(what, sizeof what, "HDMA stall, H-IRQ at +%llu", (unsigned long long)at[k]);
          g_ff.irq_at = 1000 + at[k];
          ff_case(what, wait_dp, sizeof wait_dp, 1);
      } }
    g_test_snes.hIrqEnabled = false; g_ff.i = 1; g_ff.irq_at = 0;
    g_ff.hdma_at = 0; g_ff.hdma_stall = 0;

    printf("[S30] the step cap before the deadline\n");
    g_ff.span = 200000000;
    { const FfRun r = ff_run(wait_dp, sizeof wait_dp, 1);
      ff_case("step cap", wait_dp, sizeof wait_dp, 1);
      CHECK(r.site == INTERP_RESUME_SITE_STEP_CAP, "step cap: site=%d", r.site); }
    g_ff.span = 50000;

    printf("[S30] per-step costs: 16-bit read, D.l != 0, page-crossing index, ROM read\n");
    { static const IdleLoopStep m16[] = {
          { 0, 0xA5, 2, 4, IDLE_STEP_DP, 2, SNES_MODE_DP, 0x10 },
          { 2, 0xF0, 2, 3, IDLE_STEP_CLOSING, 0, 255, 0 } };
      g_ff.m = 0;
      ff_entry(wait_dp, sizeof wait_dp, 1, m16, 2);
      ff_case("16-bit LDA dp", wait_dp, sizeof wait_dp, 1);
      g_ff.m = 1; }
    { static const uint8_t code[] = {0xA5,0x0F, 0xF0,0xFC};         /* LDA $0F, D=$0001 */
      static const IdleLoopStep st[] = {
          { 0, 0xA5, 2, 3, IDLE_STEP_DP, 1, SNES_MODE_DP, 0x0F },
          { 2, 0xF0, 2, 3, IDLE_STEP_CLOSING, 0, 255, 0 } };
      g_ff.d = 0x0001;
      ff_entry(code, sizeof code, 3, st, 2);
      ff_case("D.l != 0", code, sizeof code, 1);
      g_ff.d = 0; }
    { static const uint8_t code[] = {0xBD,0xF0,0x88, 0xC5,0x12, 0xF0,0xF9}; /* LDA $88F0,X / CMP $12 / BEQ */
      static const IdleLoopStep st[] = {
          { 0, 0xBD, 3, 4, IDLE_STEP_XCROSS | IDLE_STEP_INDEX_X, 1, SNES_MODE_ABS_X, 0x88F0 },
          { 3, 0xC5, 2, 3, IDLE_STEP_DP, 1, SNES_MODE_DP, 0x12 },
          { 5, 0xF0, 2, 3, IDLE_STEP_CLOSING, 0, 255, 0 } };
      g_ff.xr = 0x20;                    /* $88F0 + $20 crosses into $8910 (ROM) */
      ff_entry(code, sizeof code, 3, st, 3);
      ff_case("abs,X across a page, ROM", code, sizeof code, 1);
      g_ff.xr = 0; }

    printf("[S30] margin: none needed for exactness, a late stop is caught\n");
    ff_entry(wait_dp, sizeof wait_dp, 3, wait_dp_steps, 2);
    interp_bridge_idle_ff_set_margin(0);
    ff_case("margin 0", wait_dp, sizeof wait_dp, 1);
    interp_bridge_idle_ff_set_margin(-1);
    /* Without refresh an iteration is 46 clocks (LDA 24, BEQ 22): deadlines
     * 10 clocks into one make spinning stop after the LDA, mid-iteration. */
    g_test_refresh_lines = 0;
    { int differs = 0;
      static const uint64_t spans[] = {46 * 100 + 10, 46 * 300 + 10, 46 * 437 + 10, 46 * 1000 + 10};
      for (unsigned k = 0; k < sizeof spans / sizeof *spans; k++) {
          g_ff.span = spans[k];
          const FfRun a = ff_run(wait_dp, sizeof wait_dp, 0);
          const FfRun b = ff_run(wait_dp, sizeof wait_dp, 1);
          differs += !ff_same(&a, &b);
      }
      g_test_snes.hIrqEnabled = true; g_ff.i = 0; g_ff.span = 50000;
      g_ff.irq_at = 1000 + 46 * 150 + 10;
      { const FfRun a = ff_run(wait_dp, sizeof wait_dp, 0);
        const FfRun b = ff_run(wait_dp, sizeof wait_dp, 1);
        CHECK(!ff_same(&a, &b), "a skip that ends past the IRQ latch must differ"); }
      g_test_snes.hIrqEnabled = false; g_ff.i = 1; g_ff.irq_at = 0;
      CHECK(differs == 4, "a skip that ends past the deadline must differ (%d of 4)", differs); }
    /* A skip runs no opcode at its own step or at the steps it covers, so
     * their slots must say so. The run starts in 16-bit A (REP), where the
     * table entry does not apply: every step is interpreted, the head on even
     * steps. An HDMA write of 1 to $10 ends the wait; the STZ resets the step
     * count and the loop comes back in 8-bit A, its head again on even steps,
     * so the slots still hold the 16-bit steps with the same step numbers and
     * PCs. A second HDMA stall just after leaves room for one skipped
     * iteration; once it is past, the run comes back to the head with the
     * skip's step (and the step after it, written before the reset) one
     * iteration back and room for more. They must never pass for an iteration
     * that just ran: no model mismatch is recorded and the run equals
     * spinning. */
    interp_bridge_idle_ff_set_margin(0);
    { static const uint8_t code[] = {0xA5,0x10, 0xF0,0xFC,            /* LDA $10 / BEQ */
                                     0x64,0x10, 0xE2,0x20,            /* STZ $10 / SEP #$20 */
                                     0x80,0xF6,                       /* BRA $8900 */
                                     0xC2,0x20, 0x80,0xF2};           /* start: REP #$20 / BRA $8900 */
      ff_entry(wait_dp, sizeof wait_dp, 3, wait_dp_steps, 2);
      g_ff.start = 10; g_ff.hdma_store = 0x10;
      g_ff.hdma_at = 1000 + 48 * 20 + 5; g_ff.hdma_stall = 0;
      g_ff.span = 5000;
      for (uint64_t then = 300; then < 480; then++) {
          char what[64]; snprintf(what, sizeof what, "after a reset, stall at +%llu", (unsigned long long)then);
          g_ff.hdma_then = g_ff.hdma_at + then;
          ff_case(what, code, sizeof code, 2);
      }
      g_ff.start = 0; g_ff.hdma_store = 0; g_ff.hdma_at = 0; g_ff.hdma_then = 0; g_ff.span = 50000; }
    g_test_refresh_lines = 1;
    interp_bridge_idle_ff_set_margin(1);
    g_ff.span = 50000;

    printf("[S30] negative: loops the runtime must not skip\n");
    { static const uint8_t code[] = {0xAD,0x40,0x21, 0xD0,0xFB};    /* LDA $2140 / BNE */
      static const IdleLoopStep st[] = {
          { 0, 0xAD, 3, 4, 0, 1, SNES_MODE_ABS, 0x2140 },
          { 3, 0xD0, 2, 3, IDLE_STEP_CLOSING, 0, 255, 0 } };
      ff_entry(code, sizeof code, 3, st, 2);
      ff_case("APU port read", code, sizeof code, 0); }
    { static const uint8_t code[] = {0xAF,0x00,0x20,0x7E, 0xF0,0xFA}; /* LDA $7E2000 / BEQ */
      static const IdleLoopStep st[] = {
          { 0, 0xAF, 4, 5, 0, 1, SNES_MODE_LONG, 0x7E2000 },
          { 4, 0xF0, 2, 3, IDLE_STEP_CLOSING, 0, 255, 0 } };
      ff_entry(code, sizeof code, 3, st, 2);
      ff_case("high-WRAM poll (the quiescent detector's)", code, sizeof code, 0); }
    { static const uint8_t code[] = {0xA5,0x10, 0x85,0x14, 0xF0,0xFA}; /* LDA $10 / STA $14 / BEQ */
      static const IdleLoopStep st[] = {   /* never emitted: a store; the runtime refuses too */
          { 0, 0xA5, 2, 3, IDLE_STEP_DP, 1, SNES_MODE_DP, 0x10 },
          { 2, 0x85, 2, 3, IDLE_STEP_DP, 0, 255, 0 },
          { 4, 0xF0, 2, 3, IDLE_STEP_CLOSING, 0, 255, 0 } };
      ff_entry(code, sizeof code, 3, st, 3);
      ff_case("store in the body", code, sizeof code, 0); }
    { ff_entry(wait_dp, sizeof wait_dp, 3, wait_dp_steps, 2);
      g_ff_entry.hash ^= 1u;                 /* the bytes are not the ones decoded */
      ff_case("other bytes at the head", wait_dp, sizeof wait_dp, 0);
      ff_entry(wait_dp, sizeof wait_dp, 2, wait_dp_steps, 2);   /* decoded with m=1 x=0 */
      ff_case("other widths at the head", wait_dp, sizeof wait_dp, 0);
      ff_entry(wait_dp, sizeof wait_dp, 3, wait_dp_steps, 2);
      g_ff_steps[0].cyc = 4;                 /* a model that disagrees with the CPU */
      const FfRun r = ff_run(wait_dp, sizeof wait_dp, 1);
      CHECK(r.skipped == 0 && r.mismatches > 0, "a cost mismatch must refuse and count");
      ff_entry(wait_dp, sizeof wait_dp, 3, wait_dp_steps, 2); }
    /* A declared idle poll keeps its replay (and the fast-forward stays out). */
    { interp_bridge_set_idle_poll(0x008900);
      const FfRun spin = ff_run(wait_dp, sizeof wait_dp, 0);
      const FfRun ff = ff_run(wait_dp, sizeof wait_dp, 1);
      CHECK(ff_same(&spin, &ff) && ff.skipped == 0, "declared poll: exp the replay alone");
      interp_bridge_clear_idle_polls(); }

    printf("[S30] the compiled tier's entry: same as spinning from the head\n");
    { g_ff.span = 50003;
      const FfRun spin = ff_run(wait_dp, sizeof wait_dp, 0);
      memset(RAM, 0, MEMSZ); init_cpu();
      g_c.emulation = 0; g_c._flag_I = 1; cpu_mirrors_to_p(&g_c);
      load(0x8900, wait_dp, sizeof wait_dp);
      RAM[0x2140] = 0xAA;
      interp_bridge_reset_dynamic_cache();
      interp_bridge_select_idle_loops(&g_ff_table);
      g_c.master_cycles = 1000; g_test_snes.beamMasterLast = 1000;
      g_test_snes.apuCatchupCycles = 0;
      g_test_refresh_upto = 0; g_test_refresh_stalls = 0;
      /* At the head the loop's state is already its steady state (A=0, Z=1). */
      g_c.A = 0; g_c._flag_Z = 1; cpu_mirrors_to_p(&g_c);
      interp_bridge_set_master_deadline(1000 + g_ff.span);
      const unsigned syncs0 = g_relative_syncs;
      g_s18_steps = 0;
      const uint64_t it = interp_bridge_idle_loop_ff(&g_c, 0x008900, UINT64_MAX);
      interp_bridge_select_idle_loops(NULL);
      g_interp_bridge_pc_hook = s18_count;
      (void)interp_bridge_run_until_quiescent(&g_c, 0x008900);
      g_interp_bridge_pc_hook = NULL;
      interp_bridge_set_master_deadline(0);
      cpu_mirrors_to_p(&g_c);
      CHECK(it > 0 && g_c.master_cycles == spin.master && g_c.cycles == spin.cycles &&
            interp_bridge_lle_resume_pc() == spin.resume && g_c.P == spin.p &&
            g_relative_syncs - syncs0 == spin.flushes &&
            /* The spinning run's first-read progress flush splits the APU
             * time at another point; the sum agrees to rounding. */
            fabs(g_test_snes.apuCatchupCycles - spin.apu) < 1e-9 * spin.apu &&
            g_test_refresh_stalls == spin.stalls,
            "compiled entry: skipped %llu, master %llu/%llu cyc %llu/%llu resume %06X/%06X P %02X/%02X fl %u/%u apu %.17g/%.17g st %llu/%llu", (unsigned long long)it,
            (unsigned long long)g_c.master_cycles, (unsigned long long)spin.master,
            (unsigned long long)g_c.cycles, (unsigned long long)spin.cycles,
            interp_bridge_lle_resume_pc(), spin.resume, g_c.P, spin.p,
            g_relative_syncs - syncs0, spin.flushes, g_test_snes.apuCatchupCycles, spin.apu,
            (unsigned long long)g_test_refresh_stalls, (unsigned long long)spin.stalls); }
    g_ff.span = 50000;
    /* The compiled entry has no interpreted iteration to look at: its own
     * guards must refuse a device poll. */
    { static const uint8_t code[] = {0xAD,0x40,0x21, 0xD0,0xFB};    /* LDA $2140 / BNE */
      static const IdleLoopStep st[] = {
          { 0, 0xAD, 3, 4, 0, 1, SNES_MODE_ABS, 0x2140 },
          { 3, 0xD0, 2, 3, IDLE_STEP_CLOSING, 0, 255, 0 } };
      memset(RAM, 0, MEMSZ); init_cpu();
      g_c.emulation = 0; cpu_mirrors_to_p(&g_c);
      load(0x8900, code, sizeof code);
      ff_entry(code, sizeof code, 3, st, 2);
      interp_bridge_select_idle_loops(&g_ff_table);
      g_c.master_cycles = 1000; g_test_snes.beamMasterLast = 1000;
      interp_bridge_set_master_deadline(1000 + g_ff.span);
      const uint64_t it = interp_bridge_idle_loop_ff(&g_c, 0x008900, UINT64_MAX);
      interp_bridge_set_master_deadline(0);
      interp_bridge_select_idle_loops(NULL);
      CHECK(it == 0 && g_c.master_cycles == 1000, "compiled entry skipped a device poll"); }

    g_test_refresh_lines = 0;
    g_test_cart.rom = g_cart_rom_saved;

}

/* The paired caller resumes within PB even when the sequential PC or
 * a callee's inline argument bytes cross $FFFF. Exercise real interpreted
 * JSR, JSL and JSR (abs,X) calls against a frame-consuming paired body. */
/* S_IO: an instruction that may reach an I/O register, run compiled inside
 * the bridge's window (interp_bridge_aot_io_begin/_end), is timed as the
 * interpreter times it: the same total clocks, the same lead at each byte the
 * device sees, the APU driven by the bridge during the access, and the same
 * write-epoch count. No bridge, no window. */
static void compiled_io_cases(void) {
    printf("S_IO compiled I/O on the bridge's bus matches the interpreted opcode\n");
    CHECK(!interp_bridge_aot_io_begin(&g_c, 24, 3) && !g_cpu_aot_io,
          "no bridge owns the code: the window stays shut");
    for (int c = 0; c < (int)(sizeof k_io_cases / sizeof k_io_cases[0]); c++) {
        const int m16 = k_io_cases[c].word;
        uint32_t lead[2][2]; int driving[2][2], n[2]; uint64_t charge[2], writes[2], reads[2][3];
        for (int tier = 0; tier < 2; tier++) {
            memset(RAM, 0, MEMSZ); init_cpu();
            g_c.emulation = 0; g_c.m_flag = m16 ? 0 : 1; cpu_mirrors_to_p(&g_c);
            g_c.A = 0x1234;
            const uint8_t ret[] = {0x60};
            const uint8_t insn[] = {k_io_cases[c].op, (uint8_t)k_io_cases[c].adr,
                                    (uint8_t)(k_io_cases[c].adr >> 8), 0x60};
            const uint8_t call[] = {0x20, (uint8_t)FAKE_IO, (uint8_t)(FAKE_IO >> 8), 0x60};
            g_probe_adr = k_io_cases[c].adr; g_probe_n = 0;
            if (tier == 0) {
                /* Interpreted: the run of the instruction + RTS less the RTS alone. */
                load(0x8000, ret, sizeof ret);
                cpu_push_jsr_return_frame(&g_c);
                const uint64_t m0 = g_c.master_cycles;
                g_probe_adr = 0;
                uint64_t e0[3], e1[3], e2[3], e3[3];
                interp_bridge_test_read_epochs(e0);
                CHECK(interp_bridge_run(&g_c, 0x008000) == 1, "io %d: RTS alone returns", c);
                interp_bridge_test_read_epochs(e1);
                const uint64_t rts = g_c.master_cycles - m0;
                memset(RAM, 0, MEMSZ); init_cpu();
                g_c.emulation = 0; g_c.m_flag = m16 ? 0 : 1; cpu_mirrors_to_p(&g_c);
                g_c.A = 0x1234;
                load(0x8000, insn, sizeof insn);
                cpu_push_jsr_return_frame(&g_c);
                g_probe_adr = k_io_cases[c].adr; g_probe_n = 0;
                const uint64_t m1 = g_c.master_cycles, w1 = g_interp_bridge_write_epoch;
                interp_bridge_test_read_epochs(e2);
                CHECK(interp_bridge_run(&g_c, 0x008000) == 1, "io %d: interpreted run returns", c);
                interp_bridge_test_read_epochs(e3);
                for (int i = 0; i < 3; i++) reads[0][i] = (e3[i] - e2[i]) - (e1[i] - e0[i]);
                charge[0] = g_c.master_cycles - m1 - rts;
                writes[0] = g_interp_bridge_write_epoch - w1;
            } else {
                g_io_case = c; g_aot_called = 0; g_io_opened = 0;
                load(0x8000, call, sizeof call);
                cpu_push_jsr_return_frame(&g_c);
                CHECK(interp_bridge_run(&g_c, 0x008000) == 1, "io %d: bounced run returns", c);
                CHECK(g_aot_called == 1 && g_io_opened, "io %d: compiled body ran in the window", c);
                CHECK(g_io_driving_in == 1 && g_io_driving_restored,
                      "io %d: the bridge drives the APU inside, restored after", c);
                charge[1] = g_io_charge;
                writes[1] = g_io_writes;
                for (int i = 0; i < 3; i++) reads[1][i] = g_io_reads[i];
                g_io_case = -1;
            }
            n[tier] = g_probe_n;
            for (int b = 0; b < 2; b++) { lead[tier][b] = g_probe_lead[b]; driving[tier][b] = g_probe_driving[b]; }
            g_probe_adr = 0;
        }
        printf("    io %d $%04X: clocks %llu/%llu lead %u/%u writes %llu/%llu\n", c,
               (unsigned)k_io_cases[c].adr, (unsigned long long)charge[0],
               (unsigned long long)charge[1], (unsigned)lead[0][0], (unsigned)lead[1][0],
               (unsigned long long)writes[0], (unsigned long long)writes[1]);
        CHECK(charge[0] == charge[1], "io %d: clocks interpreted %llu compiled %llu", c,
              (unsigned long long)charge[0], (unsigned long long)charge[1]);
        CHECK(n[0] == 1 + m16 && n[1] == n[0], "io %d: bytes seen %d/%d", c, n[0], n[1]);
        for (int b = 0; b < n[0]; b++) {
            CHECK(lead[0][b] != 0xFFFFFFFFu && lead[0][b] == lead[1][b],
                  "io %d byte %d: lead interpreted %u compiled %u", c, b, lead[0][b], lead[1][b]);
            CHECK(driving[0][b] == 1 && driving[1][b] == 1, "io %d byte %d: APU driven", c, b);
        }
        CHECK(writes[0] == writes[1], "io %d: write epoch %llu/%llu", c,
              (unsigned long long)writes[0], (unsigned long long)writes[1]);
        /* A compiled I/O read is a genuine volatile read: the poll heuristics
         * (stable-poll and idle detection, the wedge cap) count it as they
         * count the interpreted one. */
        for (int i = 0; i < 3; i++)
            CHECK(reads[0][i] == reads[1][i], "io %d: read epoch %d %llu/%llu", c, i,
                  (unsigned long long)reads[0][i], (unsigned long long)reads[1][i]);
        if (!k_io_cases[c].write)
            CHECK(reads[1][0] == 1, "io %d: the $2140 read is volatile (%llu)", c,
                  (unsigned long long)reads[1][0]);
    }
}

/* Frameless entry, run as the scheduler runs it (run_until_quiescent):
 * $8080 JSR $8500 / LDA #$5A / STA $0430 / BRA * (quiescent), $8500 NOP / RTS.
 * With the switch on, the RTS at $8501 runs compiled as a frame entered at
 * S - 1 with hrv 0 and the scheduler goes on at $8083. Mode 1 returns NORMAL
 * from a PHP; RTS (see frameless_rts): the scheduler goes on at the popped
 * $8210 ($82 low return byte, $0F pushed P, + 1), which runs the same tail. Off, or in emulation mode, it stays
 * interpreted. */
static int frameless_test(int on) {
    static const uint8_t main_code[] = {0x20,0x00,0x85, 0xA9,0x5A, 0x8D,0x30,0x04, 0x80,0xFE};
    static const uint8_t callee[] = {0xEA, 0x60};
    printf("S_FL frameless entry (SNESRECOMP_AOT_FRAMELESS %s)\n", on ? "on" : "off");
    for (int mode = 0; mode < 3; mode++) {
        memset(RAM, 0, MEMSZ); init_cpu();
        g_c.emulation = mode == 2; cpu_mirrors_to_p(&g_c);
        load(0x8080, main_code, sizeof main_code);
        load(0x8500, callee, sizeof callee);
        load(0x8210, main_code + 3, sizeof main_code - 3);
        cpu_push_jsr_return_frame(&g_c);
        const uint16_t s0 = g_c.S;
        g_frameless_calls = 0; g_frameless_normal = mode == 1;
        const int rc = interp_bridge_run_until_quiescent(&g_c, 0x008080);
        const int entered = on && mode != 2;
        printf("    mode %d: rc=%d calls=%d entry_s=$%04X hrv=%u S=$%04X [$0430]=%02X\n", mode, rc,
               g_frameless_calls, g_frameless_entry_s, g_frameless_hrv, g_c.S, RAM[0x0430]);
        CHECK(rc == 1, "mode %d: quiescent, rc=%d", mode, rc);
        CHECK(g_frameless_calls == entered, "mode %d: entered %d times", mode, g_frameless_calls);
        if (entered)
            CHECK(g_frameless_s == s0 - 2 && g_frameless_entry_s == s0 - 3 && g_frameless_hrv == 0,
                  "mode %d: entered at S $%04X as entry_s $%04X hrv %u", mode, g_frameless_s,
                  g_frameless_entry_s, g_frameless_hrv);
        CHECK(RAM[0x0430] == 0x5A && g_c.S == (uint16_t)(s0 - (entered && mode == 1)),
              "mode %d: went on at the popped PC (S $%04X)", mode, g_c.S);
    }
    printf("frameless: %d/%d checks passed\n", g_check - g_fail, g_check);
    return g_fail != 0;
}

static void paired_continuation_bank_cases(void) {
    const uint8_t banks[] = {0x00, 0x40, 0x80, 0xc0, 0xff};
    const uint8_t ops[] = {0x20, 0x22, 0xfc};
    printf("Paired call continuation stays in the caller bank\n");
    g_paired_return_probe = 1;
    g_test_cart.type = CART_HIROM;
    g_test_cart.rom = RAM; g_test_cart.romSize = MEMSZ;
    for (unsigned b=0; b<sizeof banks; ++b)
      for (unsigned o=0; o<sizeof ops; ++o)
        for (unsigned scenario=0; scenario<3; ++scenario) {
          memset(RAM, 0, MEMSZ); init_cpu();
          const unsigned length = ops[o] == 0x22 ? 4 : 3;
          g_paired_inline_bytes = scenario == 2 ? 3 : 0;
          const uint16_t pc = scenario == 0 ? 0x8000 :
              (uint16_t)(0x10000u - length - g_paired_inline_bytes);
          const uint32_t start = ((uint32_t)banks[b] << 16) | pc;
          g_c.emulation=0; cpu_mirrors_to_p(&g_c);
          RAM[start]=ops[o];
          RAM[start+1]=0; RAM[start+2]=ops[o] == 0xfc ? 0x82 : 0x81;
          if (ops[o] == 0x22) RAM[start+3]=0x83;
          RAM[((uint32_t)banks[b]<<16)|0x8200]=0;
          RAM[((uint32_t)banks[b]<<16)|0x8201]=0x81;
          g_paired_target=((uint32_t)(ops[o] == 0x22 ? 0x83 : banks[b])<<16)|0x8100;
          g_aot_called=0; g_paired_popped_pc=0xffffffffu;
          interp_bridge_set_master_deadline(1);
          int rc=interp_bridge_run_until_quiescent(&g_c,start);
          uint32_t expected=((uint32_t)banks[b]<<16)|
              (uint16_t)(pc+length+g_paired_inline_bytes);
          uint32_t resume=interp_bridge_lle_resume_pc();
          CHECK(rc==1 && g_aot_called==1 && g_c.S==0x01ff &&
                g_paired_popped_pc==expected && resume==expected,
                "op=%02X start=%06X inline=%u popped=%06X resume=%06X expected=%06X S=%04X calls=%d rc=%d",
                ops[o],(unsigned)start,g_paired_inline_bytes,
                (unsigned)g_paired_popped_pc,(unsigned)resume,(unsigned)expected,
                g_c.S,g_aot_called,rc);
          interp_bridge_set_master_deadline(0);
        }
    g_paired_return_probe=0; g_paired_inline_bytes=0;
    g_test_cart.type=CART_LOROM;
}

static int g_budget_finished, g_budget_result, g_budget_yields;
#ifdef _WIN32
static void *g_budget_host, *g_budget_guest;
#else
static ucontext_t g_budget_host, g_budget_guest;
#endif
static void budget_yield_to_host(void *argument) {
    (void)argument;
    ++g_budget_yields;
#ifdef _WIN32
    SwitchToFiber(g_budget_host);
#else
    if (swapcontext(&g_budget_guest, &g_budget_host)) abort();
#endif
}
static void budget_yield_hook(CpuState *cpu, uint32_t pc) {
    (void)pc;
    interp_bridge_with_host_context(cpu, budget_yield_to_host, NULL);
}
#ifdef _WIN32
static VOID WINAPI budget_guest_entry(void *argument) {
    (void)argument;
#else
static void budget_guest_entry(void) {
#endif
    g_budget_result = interp_bridge_run(&g_c, 0x008000);
    g_budget_finished = 1;
#ifdef _WIN32
    SwitchToFiber(g_budget_host);
#else
    if (swapcontext(&g_budget_guest, &g_budget_host)) abort();
#endif
    abort();
}
static int native_yield_budget_test(void) {
    /* Each slice executes about 500 actual guest opcodes, below the 1000-step
     * limit. Ten real stack suspensions exceed it in aggregate. No AOT bounce,
     * guest-clock advancement or modeled interpreter loop resets the budget. */
    const uint8_t code[] = {0xa0,10,0xa2,250,0xca,0xd0,0xfd,0xea,0x88,0xd0,0xf7,0x60};
    memset(RAM, 0, MEMSZ); init_cpu(); load(0x8000, code, sizeof code);
    cpu_push_jsr_return_frame(&g_c);
    interp_bridge_set_pre_opcode_hook(0x008007, budget_yield_hook);
    g_allow_native_suspend = 1;
#ifdef _WIN32
    g_budget_host = ConvertThreadToFiber(NULL);
    CHECK(g_budget_host != NULL, "convert test thread to fiber");
    g_budget_guest = CreateFiber(256 * 1024, budget_guest_entry, NULL);
    CHECK(g_budget_guest != NULL, "create native guest fiber");
#else
    void *stack = malloc(256 * 1024);
    if (!stack || getcontext(&g_budget_guest)) abort();
    g_budget_guest.uc_stack.ss_sp = stack;
    g_budget_guest.uc_stack.ss_size = 256 * 1024;
    g_budget_guest.uc_link = &g_budget_host;
    makecontext(&g_budget_guest, budget_guest_entry, 0);
#endif
    while (!g_budget_finished) {
#ifdef _WIN32
        SwitchToFiber(g_budget_guest);
#else
        if (swapcontext(&g_budget_host, &g_budget_guest)) abort();
#endif
        CHECK(interp_bridge_guest_scope_idle(), "suspended guest owns no host bridge");
    }
    CHECK(g_budget_result == 1 && g_budget_yields == 10,
          "yielding routine completes: result=%d yields=%d", g_budget_result, g_budget_yields);
    CHECK(g_c.S == 0x01ff && g_c.Y == 0, "guest return/register state preserved");
#ifdef _WIN32
    DeleteFiber(g_budget_guest);
    CHECK(ConvertFiberToThread(), "restore test thread");
#else
    free(stack);
#endif
    g_allow_native_suspend = 0;
    interp_bridge_set_pre_opcode_hook(0, NULL);
    /* An uninterrupted loop must still fail closed under the same limit. */
    memset(RAM, 0, MEMSZ); init_cpu();
    const uint8_t runaway[] = {0x4c,0x00,0x80};
    load(0x8000, runaway, sizeof runaway); cpu_push_jsr_return_frame(&g_c);
    CHECK(interp_bridge_run(&g_c, 0x008000) == 0, "uninterrupted runaway retains step cap");
    printf("native yield budget: %d/%d checks passed\n", g_check-g_fail, g_check);
    return g_fail ? 1 : 0;
}

/* A nested gap frame (yield_pc == 0) under run_until_quiescent. A wait only an
 * interrupt can end belongs to the scheduler: no abandon, no caller running
 * early, and at most one field of guest time spent. */
static void nested_auto_wait_cases(void) {
    static const char *const names[] = {
        "WAI", "RAM poll", "routine that returns", "interrupt handler"};
    static const uint8_t routines[][12] = {
        { 0x08, 0xCB, 0xAD,0x10,0x00, 0xF0,0xFA, 0xE6,0x22, 0x28, 0x6B },
        { 0x08, 0xAD,0x10,0x00, 0xF0,0xFB, 0xE6,0x22, 0x28, 0x6B },
        { 0x08, 0xE6,0x22, 0x28, 0x6B },
        { 0xCB, 0xE6,0x22, 0x40 },
    };
    static const uint8_t root[] = {
        0x22,0x00,0x81,0x00, 0xA9,0x5A, 0x85,0x21,   /* JSL; LDA; STA $21 */
        0xAD,0x20,0x00, 0xF0,0xFB };                 /* $8008: outer wait */
    const uint64_t field = 357368u;
    printf("S8a nested waits under the auto-quiescent scheduler\n");
    for (int kind = 0; kind < 4; ++kind) {
        const char *name = names[kind];
        const int waits = kind < 2;
        memset(RAM, 0, MEMSZ); init_cpu(); g_aot_called = 0; g_abandon_called = 0;
        g_c.emulation = 0; g_c.m_flag = 1; cpu_mirrors_to_p(&g_c);
        g_aot_gap_walks_into_wait = kind != 3;
        g_aot_runs_interrupt = kind == 3; g_aot_interrupt_rc = 0;
        interp_bridge_reset_dynamic_cache();
        load(0x8000, root, sizeof root);
        load(0x8300, routines[kind], sizeof routines[kind]);
        const uint64_t start = g_c.master_cycles;
        interp_bridge_set_master_deadline(start + field);
        int rc = interp_bridge_run_until_quiescent(&g_c, 0x008000);
        interp_bridge_set_master_deadline(0);
        CHECK(rc == 1 && !g_abandon_called && g_aot_called == 1,
              "%s: rc=%d abandon=%d aot=%d", name, rc, g_abandon_called, g_aot_called);
        CHECK(g_c.master_cycles - start < field + 200u, "%s: spent %llu clocks",
              name, (unsigned long long)(g_c.master_cycles - start));
        if (waits) {
            const uint32_t pc = interp_bridge_lle_resume_pc();
            CHECK(pc >= 0x008301 && pc <= 0x008306 && g_c.S == 0x01FB,
                  "%s: resume=$%06X S=%04X", name, (unsigned)pc, g_c.S);
            CHECK(interp_bridge_lle_took_wai() == (kind == 0), "%s: WAI report", name);
            CHECK(RAM[0x21] == 0 && RAM[0x22] == 0, "%s: ran past the wait", name);
            RAM[0x10] = 1;                           /* the interrupt ran */
            interp_bridge_set_master_deadline(g_c.master_cycles + field);
            (void)interp_bridge_run_until_quiescent(&g_c, pc);
            interp_bridge_set_master_deadline(0);
        }
        if (kind == 3)
            CHECK(g_aot_interrupt_rc == 1, "%s: rc=%d", name, g_aot_interrupt_rc);
        CHECK(RAM[0x22] == 1 && RAM[0x21] == 0x5A && g_c.S == 0x01FF,
              "%s: epilogue=%u caller=%02X S=%04X", name, RAM[0x22], RAM[0x21], g_c.S);
    }
    (void)interp_bridge_lle_took_wai();
    g_aot_gap_walks_into_wait = g_aot_runs_interrupt = 0;
}

int main(int argc, char **argv) {
    const char *journal = "tier2_bridge_test.jsonl";
    remove(journal);
#ifdef _WIN32
    _putenv_s("SNESRECOMP_TIER2_JOURNAL", journal);
#else
    setenv("SNESRECOMP_TIER2_JOURNAL", journal, 1);
#endif
    RAM = malloc(MEMSZ);
    g_test_cart.type = CART_LOROM;
    g_test_snes.cart = &g_test_cart;
    if (argc == 2 && !strcmp(argv[1], "--native-yield-budget")) {
#ifdef _WIN32
        _putenv_s("SNESRECOMP_INTERP_STEP_CAP", "1000");
#else
        setenv("SNESRECOMP_INTERP_STEP_CAP", "1000", 1);
#endif
        return native_yield_budget_test();
    }
    if (argc == 2 && !strcmp(argv[1], "--frameless"))
        return frameless_test(SNESRECOMP_AOT_FRAMELESS);

    paired_continuation_bank_cases();
    irq_poll_timing_cases();
    compiled_io_cases();
    nested_auto_wait_cases();
    idle_loop_ff_cases();

    printf("S0 APU timeline policy remains cartridge-scoped\n");
    CHECK(!interp_bridge_use_absolute_apu_timeline(false, false, false),
          "inactive non-SA1 timeline must use legacy catch-up");
    CHECK(!interp_bridge_use_absolute_apu_timeline(true, false, false),
          "active non-SA1 timeline must use legacy catch-up");
    CHECK(!interp_bridge_use_absolute_apu_timeline(false, true, false),
          "inactive SA1 timeline must use legacy catch-up");
    CHECK(interp_bridge_use_absolute_apu_timeline(true, true, false),
          "active SA1 timeline must suppress duplicate catch-up");
    CHECK(interp_bridge_use_absolute_apu_timeline(true, false, true),
          "mapped extended frames must suppress duplicate catch-up");
    CHECK(!interp_bridge_use_absolute_apu_timeline(false, false, true),
          "mapped time before the frame loop must retain bootstrap catch-up");

    /* No APU port touches: long interpreted work must periodically sync the
     * absolute clock, while unmapped boot still uses relative catch-up. */
    { Apu apu = {0};
      g_test_snes.apu = &apu;
      g_frame_timeline = true;
      for (unsigned mode = 0; mode < 3; ++mode) {
        memset(RAM, 0, MEMSZ); init_cpu();
        uint8_t c[] = {0xA2,0xFF,0xCA,0xD0,0xFD,0x60};
        load(0x8000, c, sizeof c);
        cpu_push_jsr_return_frame(&g_c);
        g_extended_frames = mode != 0;
        apu.portTimeValid = mode == 2;
        g_absolute_syncs = g_relative_syncs = 0;
        CHECK(interp_bridge_run(&g_c, 0x008000) == 1, "timed loop returns");
        if (mode == 2)
          CHECK(g_absolute_syncs > 1 && g_relative_syncs == 0,
                "mapped work syncs repeatedly without double-driving SPC");
        else
          CHECK(g_relative_syncs > 1 && g_absolute_syncs >= g_relative_syncs,
                "legacy and unmapped boot retain relative progress");
      }
      g_test_snes.apu = NULL;
      g_frame_timeline = g_extended_frames = false;
    }

    /* S0b: LDA $C01234 ; RTS on HiROM. The low half of a full ROM bank is
     * offered to the fused claim like $8000-$FFFF; the reference build never
     * calls it. Either way the value comes from ROM. */
    { memset(RAM, 0, MEMSZ); init_cpu(); g_test_cart.type = CART_HIROM;
      uint8_t c[] = {0xAF,0x34,0x12,0xC0, 0x60};
      load(0x8000, c, sizeof c);
      RAM[0xC01234] = 0x5A;
      cpu_push_jsr_return_frame(&g_c);
      g_plain_rom_low_claim = 0xFFFFFFFFu;
      int rc = interp_bridge_run(&g_c, 0x008000);
      printf("S0b HiROM low-half ROM read\n");
      CHECK(rc == 1, "rc=%d exp 1", rc);
      CHECK((g_c.A & 0xFF) == 0x5A, "A=%04X exp xx5A", g_c.A);
      CHECK(g_plain_rom_low_claim == (SNESRECOMP_INTERP_FUSED_ROM_READ ? 0xC01234u : 0xFFFFFFFFu),
            "low-half claim %06X", (unsigned)g_plain_rom_low_claim);
      g_test_cart.type = CART_LOROM; }

    /* S1: LDA #$01 ; JSR $8100 (compiled) ; RTS */
    { memset(RAM, 0, MEMSZ); init_cpu(); g_aot_called = 0;
      uint8_t c[] = {0xA9,0x01, 0x20,0x00,0x81, 0x60};
      load(0x8000, c, sizeof c);
      cpu_push_jsr_return_frame(&g_c);          /* sentinel return frame */
      int rc = interp_bridge_run(&g_c, 0x008000);
      printf("S1 JSR-into-compiled bounce\n");
      CHECK(rc == 1, "rc=%d exp 1", rc);
      CHECK(g_aot_called == 1, "aot_called=%d exp 1", g_aot_called);
      CHECK(g_c.A == 0x0101, "A=%04X exp 0101 (01 from LDA + 0100 from AOT)", g_c.A);
      CHECK(g_c.S == 0x01FF, "S=%04X exp 01FF (balanced)", g_c.S); }

    /* S2: LDA #$09 ; RTS  (no call) */
    { memset(RAM, 0, MEMSZ); init_cpu(); g_aot_called = 0;
      uint8_t c[] = {0xA9,0x09, 0x60};
      load(0x8000, c, sizeof c);
      cpu_push_jsr_return_frame(&g_c);
      g_push_count = 0; g_push_depth = 0; g_pop_underflow = 0;
      g_interp_push_count = 0;
      const char *func_before = g_last_recomp_func;
      int rc = interp_bridge_run(&g_c, 0x008000);
      printf("S2 pure interp routine\n");
      CHECK(rc == 1, "rc=%d exp 1", rc);
      CHECK(g_aot_called == 0, "aot_called=%d exp 0", g_aot_called);
      CHECK((g_c.A & 0xFF) == 0x09, "A.lo=%02X exp 09", g_c.A & 0xFF);
      CHECK(g_c.S == 0x01FF, "S=%04X exp 01FF", g_c.S);
      /* Attribution scope: the run pushed its interp@$ entry name, popped it
       * on exit, and restored g_last_recomp_func. */
      CHECK(g_push_count >= 1, "push_count=%d exp >=1 (interp scope pushed)",
            g_push_count);
      CHECK(g_interp_push_count == g_push_count,
            "interpreter attribution must use observer scopes");
      CHECK(g_push_count >= 1 && g_push_log[0] &&
            strcmp(g_push_log[0], "interp@$008000") == 0,
            "pushed name '%s' exp 'interp@$008000'",
            g_push_count >= 1 && g_push_log[0] ? g_push_log[0] : "(null)");
      CHECK(g_push_depth == 0, "push_depth=%d exp 0 (balanced)", g_push_depth);
      CHECK(!g_pop_underflow, "pop underflow");
      CHECK(g_last_recomp_func == func_before,
            "g_last_recomp_func not restored after run"); }

    /* S2b: attribution names when entries outnumber the table. A frame driver
     * that ends slices mid-routine enters at arbitrary pcs, so the name table
     * fills in normal play and probing is bounded. Every bank's copy of $8000
     * shares the pc's low bits; each must still get its own name, and a
     * name interned before the table filled must still be found after. */
    { uint8_t c[] = {0xA9,0x09, 0x60};
      char want[24];
      int named = 0, first_found = 0;
      for (int b = 0x01; b < 0x40; b++) load(((uint32)b << 16) | 0x8000, c, sizeof c);
      for (int i = 0; i < 70000; i++) load(0xC00000u + 4u * (uint32)i, c, sizeof c);
      for (int b = 0x01; b < 0x40; b++) {
        init_cpu(); cpu_push_jsr_return_frame(&g_c); g_push_count = 0;
        interp_bridge_run(&g_c, ((uint32)b << 16) | 0x8000);
        snprintf(want, sizeof want, "interp@$%02X8000", b);
        named += g_push_count >= 1 && g_push_log[0] && !strcmp(g_push_log[0], want);
      }
      for (int i = 0; i < 70000; i++) {
        init_cpu(); cpu_push_jsr_return_frame(&g_c);
        interp_bridge_run(&g_c, 0xC00000u + 4u * (uint32)i);
      }
      init_cpu(); cpu_push_jsr_return_frame(&g_c); g_push_count = 0;
      interp_bridge_run(&g_c, 0xC00000u);
      first_found = g_push_count >= 1 && g_push_log[0] &&
                    !strcmp(g_push_log[0], "interp@$C00000");
      printf("S2b attribution names past table capacity\n");
      CHECK(named == 0x3F, "%d of 63 bank copies of $8000 named", named);
      CHECK(first_found, "name interned before the table filled was lost ('%s')",
            g_push_count >= 1 && g_push_log[0] ? g_push_log[0] : "(null)"); }

    /* S3: JSR $8200 (NOT compiled) ; RTS  /  $8200: LDA #$33 ; RTS */
    { memset(RAM, 0, MEMSZ); init_cpu(); g_aot_called = 0;
      uint8_t caller[] = {0x20,0x00,0x82, 0x60};
      uint8_t callee[] = {0xA9,0x33, 0x60};
      load(0x8000, caller, sizeof caller);
      load(0x8200, callee, sizeof callee);
      cpu_push_jsr_return_frame(&g_c);
      int rc = interp_bridge_run(&g_c, 0x008000);
      printf("S3 interpret-through non-compiled call\n");
      CHECK(rc == 1, "rc=%d exp 1", rc);
      CHECK(g_aot_called == 0, "aot_called=%d exp 0 (no compiled body)", g_aot_called);
      CHECK((g_c.A & 0xFF) == 0x33, "A.lo=%02X exp 33", g_c.A & 0xFF);
      CHECK(g_c.S == 0x01FF, "S=%04X exp 01FF (balanced through nested RTS)", g_c.S); }

    /* S4: interp_tier_dispatch (the production tier-down entry, tail-dispatch
     * shape): a caller frame is on the stack (as after a JSR into the
     * dispatcher); the dispatched target runs and RTSes past entry. */
    { memset(RAM, 0, MEMSZ); init_cpu(); g_aot_called = 0;
      uint8_t c[] = {0xA9,0x07, 0x60};      /* $8000: LDA #$07 ; RTS */
      load(0x8000, c, sizeof c);
      long hits0 = interp_tier_hit_count();
      cpu_push_jsr_return_frame(&g_c);       /* the (inherited) caller frame */
      RecompReturn r = interp_tier_dispatch(&g_c, 0x008000);
      printf("S4 interp_tier_dispatch (tail-dispatch entry)\n");
      CHECK(r == RECOMP_RETURN_NORMAL, "r=%d exp NORMAL(0)", (int)r);
      CHECK((g_c.A & 0xFF) == 0x07, "A.lo=%02X exp 07", g_c.A & 0xFF);
      CHECK(g_c.S == 0x01FF, "S=%04X exp 01FF (caller frame consumed)", g_c.S);
      CHECK(interp_tier_hit_count() == hits0 + 1, "hit_count delta exp 1"); }

    /* S5: interp_tier_dispatch_balanced (SM abandon-site upgrade). A clean
     * routine interprets to completion -> NORMAL, balanced, abandon NOT used. */
    { memset(RAM, 0, MEMSZ); init_cpu(); g_aot_called = 0; g_abandon_called = 0;
      /* Even if an unrelated ancestor would match this post-S, the bridge
       * must not consult it when the tail consumed exactly its own frame. */
      g_post_return_skip = 1;
      uint8_t c[] = {0xA9,0x0C, 0x60};      /* $8000: LDA #$0C ; RTS */
      load(0x8000, c, sizeof c);
      cpu_push_jsr_return_frame(&g_c);       /* inherited caller frame (hrv=2) */
      uint16 entry_s = g_c.S;                /* function entry S = after caller's push */
      RecompReturn r = interp_tier_dispatch_balanced(&g_c, 0x008000, 0x00C0DE,
                                                     entry_s, 2, false);
      printf("S5 interp_tier_dispatch_balanced (clean -> interpret, no abandon)\n");
      CHECK(r == RECOMP_RETURN_NORMAL, "r=%d exp NORMAL", (int)r);
      CHECK((g_c.A & 0xFF) == 0x0C, "A.lo=%02X exp 0C (interpreted)", g_c.A & 0xFF);
      CHECK(g_abandon_called == 0, "abandon_called=%d exp 0 (clean interp)", g_abandon_called);
      CHECK(g_c.S == (uint16)(entry_s + 2), "S=%04X exp %04X (frame popped)", g_c.S, (uint16)(entry_s + 2)); }

    /* S5b: a shared suffix interpreted by the balanced tail tier performs a
     * guest non-local return (PLA; PLA; RTS).  It consumes the current return
     * frame and then returns through a compiled ancestor, so the bridge must
     * propagate the resolver's SKIP_N instead of resuming that ancestor. */
    { memset(RAM, 0, MEMSZ); init_cpu(); g_abandon_called = 0;
      g_post_return_skip = 1;
      uint8_t c[] = {0x68,0x68,0x60};        /* PLA ; PLA ; RTS */
      load(0x8000, c, sizeof c);
      cpu_push_jsr_return_frame(&g_c);       /* ancestor's return frame */
      cpu_push_jsr_return_frame(&g_c);       /* current function's frame */
      uint16 entry_s = g_c.S;
      RecompReturn r = interp_tier_dispatch_balanced(&g_c, 0x008000, 0x00C0DE,
                                                     entry_s, 2, false);
      printf("S5b balanced tail propagates interpreted non-local return\n");
      CHECK(r == RECOMP_RETURN_SKIP_1, "r=%d exp SKIP_1", (int)r);
      CHECK(g_abandon_called == 0, "abandon_called=%d exp 0 (clean interp)", g_abandon_called);
      CHECK(g_c.S == 0x01FF, "S=%04X exp 01FF (both frames consumed)", g_c.S); }

    /* S6: rewritten return enters the caller internally. The interpreter
     * consumes that caller's frame, so the bridge must propagate SKIP_1
     * instead of letting the host resume and execute its epilogue twice. */
    { memset(RAM, 0, MEMSZ); init_cpu(); g_post_return_skip = 1;
      uint8_t c[] = {0x60};                    /* internal caller PC: RTS */
      load(0x8000, c, sizeof c);
      cpu_push_jsr_return_frame(&g_c);
      RecompReturn r = interp_tier_dispatch_rewritten_return(
          &g_c, 0x008000, 0x00C0DF);
      printf("S6 rewritten return skips consumed host caller\n");
      CHECK(r == RECOMP_RETURN_SKIP_1, "r=%d exp SKIP_1", (int)r);
      CHECK(g_c.S == 0x01FF, "S=%04X exp 01FF (caller frame consumed once)", g_c.S); }

    /* S6b: a direct AOT bounce non-locally returns through an interpreted
     * caller. The owning ordinary (non-scheduler) interpreter must resume at
     * the grandparent's real continuation and never execute the skipped
     * inner continuation. */
    { memset(RAM, 0, MEMSZ); init_cpu(); g_aot_called = 0;
      g_aot_interp_nlr = 1;
      uint8_t outer[] = {0x20,0x00,0x82, 0xA9,0x5A, 0x60};
      uint8_t inner[] = {0x20,0x00,0x81, 0xA9,0xEE, 0x60};
      load(0x8000, outer, sizeof outer);
      load(0x8200, inner, sizeof inner);
      cpu_push_jsr_return_frame(&g_c);       /* outer host sentinel */
      int rc = interp_bridge_run(&g_c, 0x008000);
      printf("S6b AOT NLR resumes owning ordinary interpreter\n");
      CHECK(rc == 1, "rc=%d exp 1", rc);
      CHECK(g_aot_called == 1, "aot_called=%d exp 1", g_aot_called);
      CHECK((g_c.A & 0xFF) == 0x5A,
            "A.lo=%02X exp 5A (inner continuation skipped)", g_c.A & 0xFF);
      CHECK(g_c.S == 0x01FF, "S=%04X exp 01FF (all frames balanced)", g_c.S);
      g_aot_interp_nlr = 0; }

    /* S6bb: an AOT child non-locally returns through its compiled parent and
     * an interpreted inner caller, landing in the interpreted outer caller.
     * The generated-only ancestor table cannot see either interpreted frame;
     * the mixed-tier resolver must unwind the generated bounce and resume the
     * real popped continuation in the existing interpreter. */
    { memset(RAM, 0, MEMSZ); init_cpu(); g_aot_called = 0;
      g_aot_skips_interp_owner = 1; g_owner_target_result = 0;
      uint8_t outer[] = {0x20,0x00,0x82, 0xA9,0x5A, 0x60};
      uint8_t inner[] = {0x20,0x00,0x81, 0xA9,0xEE, 0x60};
      load(0x8000, outer, sizeof outer);
      load(0x8200, inner, sizeof inner);
      cpu_push_jsr_return_frame(&g_c);
      int rc = interp_bridge_run(&g_c, 0x008000);
      printf("S6bb nested AOT NLR resumes interpreted grandparent\n");
      CHECK(rc == 1, "rc=%d exp 1", rc);
      CHECK(g_aot_called == 1, "aot_called=%d exp 1", g_aot_called);
      CHECK(g_owner_target_result == 1,
            "owner_target=%d exp 1", g_owner_target_result);
      CHECK((g_c.A & 0xFF) == 0x5A,
            "A.lo=%02X exp 5A (inner continuation skipped)",
            g_c.A & 0xFF);
      CHECK(g_c.S == 0x01FF, "S=%04X exp 01FF (all frames balanced)", g_c.S);
      g_aot_skips_interp_owner = 0; }

    /* S6c: LttP's sprite dispatch shape performs two rewritten AOT returns in
     * one interpreted call chain.  The first computed RTS preserves the
     * caller frame and selects an interpreted handler; a later AOT helper
     * consumes its own frame plus that preserved frame.  Both continuations
     * belong to the same owning interpreter.  The wrapper epilogue must run
     * once, never once in a nested bridge and again in its owner. */
    { memset(RAM, 0, MEMSZ); init_cpu(); g_aot_called = 0;
      g_aot_double_rewrite = 1;
      uint8_t outer[] = {0x20,0x00,0x81, 0xA9,0x5A, 0x60};
      uint8_t handler[] = {0x20,0x00,0x82, 0xA9,0xEE, 0x60};
      load(0x8000, outer, sizeof outer);
      load(0x8300, handler, sizeof handler);
      cpu_push_jsr_return_frame(&g_c);
      int rc = interp_bridge_run(&g_c, 0x008000);
      printf("S6c consecutive rewritten AOT returns stay in one interpreter\n");
      CHECK(rc == 1, "rc=%d exp 1", rc);
      CHECK(g_aot_called == 2, "aot_called=%d exp 2", g_aot_called);
      CHECK((g_c.A & 0xFF) == 0x5A,
            "A.lo=%02X exp 5A (handler continuation skipped)", g_c.A & 0xFF);
      CHECK(g_c.S == 0x01FF, "S=%04X exp 01FF (all frames balanced)", g_c.S);
      g_aot_double_rewrite = 0; }

    /* S7: an interrupt-owned stable-value poll must cooperatively yield at
     * CMP while the sampled WRAM byte is unchanged, then resume and return
     * normally after the next frame changes it. This is the canonical shape
     * used by Super Metroid's message-box setup during ship entry.
     *
     * The poll sits under a real caller loop. Cooperative-loop mode disables
     * the return-past-entry exit, so a poll returning into a host-pushed frame
     * would run whatever bytes follow it; the caller's store proves the poll
     * exited, and its next call yields again on the new sample. */
    { memset(RAM, 0, MEMSZ); init_cpu();
      uint8_t c[] = {
          0xAD,0x10,0x00,                    /* LDA $0010 */
          0xCD,0x10,0x00,                    /* CMP $0010 */
          0xF0,0xFB,                         /* BEQ CMP */
          0x60                               /* RTS */
      };
      uint8_t caller[] = {
          0x20,0x00,0x80,                    /* $8010: JSR $8000 */
          0x8D,0x20,0x00,                    /*        STA $0020 */
          0x80,0xF8                          /*        BRA $8010 */
      };
      load(0x8000, c, sizeof c); load(0x8010, caller, sizeof caller);
      RAM[0x10] = 0x34;
      int rc1 = interp_bridge_run_loop(&g_c, 0x008010, 0x008003, 0x0030, 0xFF);
      printf("S7 interrupt-owned stable-value poll yields and resumes\n");
      CHECK(rc1 == 1, "first rc=%d exp 1 (clean cooperative yield)", rc1);
      CHECK((g_c.A & 0xFF) == 0x34, "A.lo=%02X exp 34 (sample retained)", g_c.A & 0xFF);
      CHECK(g_c.S == 0x01FD, "yield S=%04X exp 01FD (caller frame retained)", g_c.S);
      CHECK(interp_bridge_lle_resume_pc() == 0x008003,
            "resume=$%06X exp $008003 (CMP)",
            (unsigned)interp_bridge_lle_resume_pc());
      RAM[0x10] = 0x35;                      /* models the next frame's NMI */
      int rc2 = interp_bridge_run_loop(&g_c, interp_bridge_lle_resume_pc(),
                                       0x008003, 0x0030, 0xFF);
      CHECK(rc2 == 1, "second rc=%d exp 1 (yields on the next sample)", rc2);
      CHECK(RAM[0x20] == 0x34, "caller saw $%02X exp 34 (poll exited with its sample)", RAM[0x20]);
      CHECK((g_c.A & 0xFF) == 0x35, "A.lo=%02X exp 35 (new sample)", g_c.A & 0xFF);
      CHECK(g_c.S == 0x01FD, "S=%04X exp 01FD (one frame, balanced)", g_c.S);
      CHECK(interp_bridge_lle_resume_pc() == 0x008003,
            "resume=$%06X exp $008003", (unsigned)interp_bridge_lle_resume_pc()); }

    /* S7b: host depth alone must not hide interpreter ownership across a
     * pure architectural tail chain. Every tail callee inherits the paired
     * root's entry-S watermark; a real nested JSR introduces a lower one. */
    { memset(RAM, 0, MEMSZ); init_cpu();
      g_aot_tail_chain_probe = 1;
      g_tail_chain_direct = g_nested_chain_direct = -1;
      uint8_t caller[] = {0x20,0x00,0x81, 0x60}; /* JSR fake AOT; RTS */
      load(0x8000, caller, sizeof caller);
      cpu_push_jsr_return_frame(&g_c);
      int rc = interp_bridge_run(&g_c, 0x008000);
      CHECK(rc == 1, "rc=%d exp 1", rc);
      CHECK(g_tail_chain_direct == 1,
            "tail-chain direct=%d exp 1", g_tail_chain_direct);
      CHECK(g_nested_chain_direct == 0,
            "nested-chain direct=%d exp 0", g_nested_chain_direct);
      CHECK(g_c.S == 0x01FF, "S=%04X exp 01FF", g_c.S);
      g_aot_tail_chain_probe = 0; }

    /* S8: when an AOT callee bounced from an LLE interpreter frame rewrites
     * its return address, the rewritten continuation belongs to that active
     * interpreter. It must not be run in a nested tier frame and converted to
     * SKIP_1 (there is no compiled guest parent to skip). */
    { memset(RAM, 0, MEMSZ); init_cpu(); g_aot_called = 0;
      g_aot_rewrites_return = 1;
      uint8_t caller[] = {0x20,0x00,0x81};       /* JSR fake AOT */
      uint8_t continuation[] = {
          0xA9,0x5A,                             /* rewritten landing: LDA #$5A */
          0xAD,0x20,0x00, 0xD0,0xFB             /* scheduler yield loop */
      };
      load(0x8000, caller, sizeof caller);
      load(0x8200, continuation, sizeof continuation);
      RAM[0x20] = 0;
      int rc = interp_bridge_run_loop(&g_c, 0x008000, 0x008202, 0x0020, 0);
      printf("S8 LLE bounce resumes a rewritten return in its interpreter\n");
      CHECK(rc == 1, "rc=%d exp 1", rc);
      CHECK(g_aot_called == 1, "aot_called=%d exp 1", g_aot_called);
      CHECK((g_c.A & 0xFF) == 0x5A,
            "A.lo=%02X exp 5A (rewritten continuation executed)", g_c.A & 0xFF);
      CHECK(g_c.S == 0x01FF, "S=%04X exp 01FF (bounce frame consumed once)", g_c.S);
      g_aot_rewrites_return = 0; }

    /* S8d: the scheduler frame resumes DEEP -- inside a wait routine's
     * epilogue (WaitForNMI shape), i.e. below the S its caller runs at. The
     * caller returns to, then JSLs an AOT callee that rewrites its return
     * (inline arguments) from a SHALLOWER S than the frame's entry S. That
     * entry S is a resume point, not a compiled-ancestor boundary, so the
     * rewritten continuation must still come back to this interpreter.
     *
     * Without interp_owner_crossed()'s scheduler exemption it is classified
     * as "crossed into a compiled ancestor", run in a nested tier frame, and
     * surfaces as SKIP_1 that abandons the live frame. Super Metroid, Start
     * at the title: FileSelectMenu_0_FadeOutConfigGfx -> (JSR) WaitForNMI ->
     * LoadInitialMenuTiles -> JSL SetupDmaTransfer(+8 inline bytes), then
     * garbage into InvalidInterrupt_Crash on the next frame.
     *
     * This test exists because the fix was lost once in a rebase and nothing
     * failed (recomp-ai-rules/PRINCIPLES.md, "Enforce the Rule in the
     * Artifact"). If it starts passing with the exemption removed, the
     * harness has stopped modelling g_recomp_stack_top -- check that first. */
    { memset(RAM, 0, MEMSZ); init_cpu(); g_aot_called = 0;
      g_aot_rewrites_return = 1;
      uint8_t wait_epilogue[] = {0x60};          /* $8300: RTS (frame entry) */
      uint8_t caller[] = {
          0x20,0x00,0x83,                        /* $8000: JSR $8300 (in progress) */
          0x22,0x00,0x81,0x00,                   /* $8003: JSL fake AOT (rewrites) */
          0xA9,0xEE                              /* $8007: must NOT execute */
      };
      uint8_t continuation[] = {
          0xA9,0x5A,                             /* $8200: rewritten landing */
          0xAD,0x20,0x00, 0xD0,0xFB             /* $8202: scheduler yield loop */
      };
      load(0x8000, caller, sizeof caller);
      load(0x8200, continuation, sizeof continuation);
      load(0x8300, wait_epilogue, sizeof wait_epilogue);
      RAM[0x20] = 0;
      /* The previous frame yielded inside $8300's callee frame: JSR $8300's
       * return address ($8002) is on the stack and S is below the caller. */
      RAM[0x1FF] = 0x80; RAM[0x1FE] = 0x02; g_c.S = 0x01FD;
      int rc = interp_bridge_run_loop(&g_c, 0x008300, 0x008202, 0x0020, 0);
      printf("S8d scheduler frame resumed below its caller keeps a rewritten return\n");
      CHECK(rc == 1, "rc=%d exp 1 (frame yields, not bail)", rc);
      CHECK(g_aot_called == 1, "aot_called=%d exp 1", g_aot_called);
      CHECK((g_c.A & 0xFF) == 0x5A,
            "A.lo=%02X exp 5A (rewritten continuation ran in its owner)",
            g_c.A & 0xFF);
      CHECK(g_c.S == 0x01FF, "S=%04X exp 01FF (JSL frame consumed once)", g_c.S);
      CHECK(interp_bridge_lle_resume_pc() == 0x008202,
            "resume=$%06X exp $008202 (yield loop)",
            (unsigned)interp_bridge_lle_resume_pc());
      g_aot_rewrites_return = 0; }

    /* S8e: a NESTED gap frame (yield_pc == 0) that walks into the SCHEDULER's
     * wait primitive must hand the block outward, not interpret it. Only the
     * scheduler frame's contract can be satisfied here: the handshake flag is
     * cleared by the host between scheduler frames, and the host cannot run
     * while a frame below the scheduler is still on the stack. Interpreting
     * the loop here spins to the step cap, and that cap is a BAIL --
     * interp_tier_dispatch_balanced then abandons the site with its handler's
     * side effects skipped, which is silent corruption rather than a stall.
     *
     * Super Metroid, Ceres entrance, frame 2619 (deterministic from boot, no
     * input): StartGameplay_Async $80:A07B and InitAndLoadGameData_Async
     * $82:8000 each reach an unresolved dispatch that opens a nested frame;
     * inside it a bounce into the WaitForNMI HLE armed the LLE yield unwind,
     * this frame consumed it, and it resumed interpreting $80:8338 -- whose
     * loop at $80:8343 it could never satisfy. Two abandons, then ppu_read's
     * assert(0) on the state they left behind. */
    { memset(RAM, 0, MEMSZ); init_cpu(); g_aot_called = 0; g_abandon_called = 0;
      g_aot_gap_walks_into_wait = 1;
      uint8_t scheduler[] = {
          0x22,0x00,0x81,0x00,                 /* $8000: JSL fake compiled root */
          0xA9,0x5A,                           /* $8004: must not execute */
          0xAD,0x20,0x00, 0xD0,0xFB            /* $8006: cooperative wait loop */
      };
      uint8_t gap_routine[] = {
          0xEA,                                /* $8300: NOP */
          0x4C,0x06,0x80                       /* $8301: JMP $8006 (the wait) */
      };
      load(0x8000, scheduler, sizeof scheduler);
      load(0x8300, gap_routine, sizeof gap_routine);
      RAM[0x20] = 0;
      int rc = interp_bridge_run_loop(&g_c, 0x008000, 0x008006, 0x0020, 0);
      printf("S8e nested gap frame hands the scheduler's wait outward\n");
      CHECK(rc == 1, "rc=%d exp 1 (frame yields, not bail)", rc);
      CHECK(g_aot_called == 1, "aot_called=%d exp 1", g_aot_called);
      CHECK(g_abandon_called == 0,
            "abandon_called=%d exp 0 (a wait is not an unresolved site)",
            g_abandon_called);
      CHECK((g_c.A & 0xFF) == 0x00,
            "A.lo=%02X exp 00 (scheduler continuation not executed)",
            g_c.A & 0xFF);
      CHECK(interp_bridge_lle_resume_pc() == 0x008006,
            "resume=$%06X exp $008006 (wait loop owns the block point)",
            (unsigned)interp_bridge_lle_resume_pc());
      g_aot_gap_walks_into_wait = 0; }

    /* S8f: a secondary counter wait inside nested fallback must unwind just
     * like the primary scheduler wait. Model SM's PHP; SEP; LDA counter;
     * CMP counter; BEQ; PLP, with both operand widths. Resume after a host
     * counter update and prove the real epilogue and caller execute once. */
    for (int wide = 0; wide < 2; ++wide) {
      memset(RAM, 0, MEMSZ); init_cpu(); g_aot_called = 0; g_abandon_called = 0;
      g_c.emulation = 0;
      g_aot_gap_walks_into_wait = 1;
      uint8_t scheduler[] = {
          0x22,0x00,0x81,0x00,                 /* JSL fake compiled root */
          0xA9,0x5A, 0x85,0x21,               /* observable continuation */
          0xAD,0x20,0x00, 0xD0,0xFB            /* primary wait */
      };
      uint8_t gap[] = {
          0x08, 0xE2,0x20,                    /* PHP; SEP #$20 */
          0xAD,0x10,0x00,                    /* LDA counter */
          0xCD,0x10,0x00, 0xF0,0xFB,         /* CMP counter; BEQ CMP */
          0x28, 0x6B                         /* PLP; RTL */
      };
      if (wide) gap[1] = 0xC2;                /* REP #$20 */
      load(0x8000, scheduler, sizeof scheduler);
      load(0x8300, gap, sizeof gap);
      RAM[0x10] = 0x34; RAM[0x11] = 0x12;
      const uint8_t original_p = g_c.P;
      int rc = interp_bridge_run_loop(&g_c, 0x008000, 0x008008, 0x20, 0);
      printf("S8f nested %d-bit counter wait preserves guest continuation\n", wide ? 16 : 8);
      CHECK(rc == 1 && !g_abandon_called, "counter wait must yield without abandon");
      CHECK(interp_bridge_lle_resume_pc() == 0x008306,
            "resume=$%06X exp $008306", (unsigned)interp_bridge_lle_resume_pc());
      CHECK(g_c.S == 0x01FB && RAM[0x21] == 0,
            "guest JSL/PHP retained, caller not yet executed: S=%04X", g_c.S);
      CHECK(RAM[0x01FC] == original_p, "PHP must retain original status");
      RAM[wide ? 0x11 : 0x10]++;              /* asynchronous counter change */
      rc = interp_bridge_run_loop(&g_c, interp_bridge_lle_resume_pc(),
                                   0x008008, 0x20, 0);
      CHECK(rc == 1 && g_c.S == 0x01FF && RAM[0x21] == 0x5A,
            "counter change must resume real PLP/RTL and caller: S=%04X", g_c.S);
      CHECK((g_c.P & 0x30) == (original_p & 0x30), "PLP restores widths");
      CHECK(g_aot_called == 1 && g_abandon_called == 0,
            "nested AOT body must not be re-entered or abandoned");
      g_aot_gap_walks_into_wait = 0;
    }

    /* S8b: an AOT root reached from the LLE scheduler can non-locally return
     * through its own compiled host frame while still landing normally in the
     * interpreted scheduler. SKIP_1 is consumed at that mixed-tier boundary;
     * abandoning the scheduler here leaves its current task permanently
     * marked running. */
    { memset(RAM, 0, MEMSZ); init_cpu(); g_aot_called = 0;
      g_aot_skips_root = 1;
      uint8_t scheduler[] = {
          0x22,0x00,0x81,0x00,                 /* JSL fake compiled root */
          0xA9,0x5A,                           /* scheduler continuation */
          0xAD,0x20,0x00, 0xD0,0xFB            /* cooperative wait loop */
      };
      load(0x8000, scheduler, sizeof scheduler);
      RAM[0x20] = 0;
      int rc = interp_bridge_run_loop(&g_c, 0x008000, 0x008006, 0x0020, 0);
      printf("S8b scheduler consumes AOT-root SKIP_1\n");
      CHECK(rc == 1, "rc=%d exp 1", rc);
      CHECK(g_aot_called == 1, "aot_called=%d exp 1", g_aot_called);
      CHECK((g_c.A & 0xFF) == 0x5A,
            "A.lo=%02X exp 5A (scheduler continuation executed)", g_c.A & 0xFF);
      CHECK(g_c.S == 0x01FF, "S=%04X exp 01FF (JSL frame consumed once)", g_c.S);
      g_aot_skips_root = 0; }

    /* S8c: a compiled callee that reaches the host's master deadline while
     * bounced from scheduler mode must return to the host. It must not be
     * treated like a cooperative yield primitive, because that would continue
     * interpreting past the host's expired bound. */
    { memset(RAM, 0, MEMSZ); init_cpu(); g_aot_called = 0;
      g_aot_deadline_unwind = 1;
      interp_bridge_set_master_deadline(100);
      uint8_t scheduler[] = {
          0x22,0x00,0x81,0x00,                 /* JSL fake compiled root */
          0xA9,0x5A,                           /* must not execute */
          0xAD,0x20,0x00, 0xD0,0xFB            /* cooperative wait loop */
      };
      load(0x8000, scheduler, sizeof scheduler);
      RAM[0x20] = 0;
      int rc = interp_bridge_run_loop(&g_c, 0x008000, 0x008006, 0x0020, 0);
      printf("S8c scheduler deadline unwind returns to host\n");
      CHECK(rc == 1, "rc=%d exp 1", rc);
      CHECK(g_aot_called == 1, "aot_called=%d exp 1", g_aot_called);
      CHECK((g_c.A & 0xFF) == 0x00,
            "A.lo=%02X exp 00 (scheduler continuation not executed)",
            g_c.A & 0xFF);
      CHECK(g_c.S == 0x01FC,
            "S=%04X exp 01FC (compiled JSL frame retained)", g_c.S);
      CHECK(interp_bridge_lle_resume_pc() == 0x008100,
            "resume=$%06X exp $008100 (compiled deadline resume)",
            (unsigned)interp_bridge_lle_resume_pc());
      interp_bridge_set_master_deadline(0);
      g_aot_deadline_unwind = 0; }

    /* S8k: interpreted code a compiled body tiered down to (a nested gap
     * frame), running under a whole-program run with the beam's IRQ-latch
     * deadline armed. A top-level run stops at the master deadline; the
     * nested one must stop at the same point and hand it outward, so the host
     * can deliver the interrupt and resume here. Unarmed (no beam walk), the
     * nested run completes as before. */
    for (int armed = 1; armed >= 0; armed--) {
      memset(RAM, 0, MEMSZ); init_cpu(); g_aot_called = 0; g_abandon_called = 0;
      g_c.emulation = 0;
      cpu_mirrors_to_p(&g_c);
      g_aot_gap_walks_into_wait = 1;
      uint8_t main_line[] = {
          0x22,0x00,0x81,0x00,                 /* $8000: JSL fake compiled root */
          0xA9,0x5A, 0x85,0x21,                /* $8004: LDA #$5A; STA $21 */
          0x80,0xFE                            /* $8008: BRA $8008 (quiescent) */
      };
      uint8_t gap[] = {
          0xE6,0x30,                           /* $8300: INC $30 */
          0xA5,0x30, 0xC9,0x40,                /* $8302: LDA $30; CMP #$40 */
          0xD0,0xF8,                           /* $8306: BNE $8300 */
          0x6B                                 /* $8308: RTL */
      };
      load(0x8000, main_line, sizeof main_line);
      load(0x8300, gap, sizeof gap);
      g_c.master_cycles = 1000;
      g_test_irq_latch = 0;                    /* no IRQ ahead: only the deadline */
      interp_bridge_set_master_deadline(1000 + 400);
      interp_bridge_set_irq_deadline(armed ? test_next_irq_latch : NULL);
      int rc = interp_bridge_run_until_quiescent(&g_c, 0x008000);
      interp_bridge_set_irq_deadline(NULL);
      interp_bridge_set_master_deadline(0);
      const uint32_t resume = interp_bridge_lle_resume_pc();
      printf("S8k nested gap frame stops at the deadline (%s)\n",
             armed ? "beam latch armed" : "not armed");
      CHECK(g_aot_called == 1 && g_abandon_called == 0,
            "aot_called=%d abandon=%d exp 1/0", g_aot_called, g_abandon_called);
      if (armed) {
        CHECK(rc == 1, "rc=%d exp 1", rc);
        CHECK(resume >= 0x008300 && resume <= 0x008308,
              "resume=$%06X exp inside the gap loop", (unsigned)resume);
        CHECK(RAM[0x30] > 0 && RAM[0x30] < 0x40 && RAM[0x21] == 0,
              "count=%02X caller=%02X: stopped mid-loop, caller not run",
              RAM[0x30], RAM[0x21]);
        CHECK(g_c.S == 0x01FC, "S=%04X exp 01FC (JSL frame retained)", g_c.S);
        CHECK(interp_bridge_guest_scope_idle(), "bridge scope not idle after the stop");
        /* The host resumes there: the loop finishes, its RTL returns to the
         * caller, exactly once. */
        rc = interp_bridge_run_until_quiescent(&g_c, resume);
        CHECK(RAM[0x30] == 0x40 && RAM[0x21] == 0x5A && g_c.S == 0x01FF,
              "resumed: count=%02X caller=%02X S=%04X exp 40/5A/01FF",
              RAM[0x30], RAM[0x21], g_c.S);
        CHECK(g_aot_called == 1, "compiled body re-entered: %d", g_aot_called);
      } else {
        /* The nested run finishes the loop; the top-level run then stops at
         * its own deadline, at the caller's next instruction. */
        CHECK(RAM[0x30] == 0x40 && resume == 0x008004,
              "count=%02X resume=$%06X exp 40/$008004 (nested run completed)",
              RAM[0x30], (unsigned)resume);
      }
      g_aot_gap_walks_into_wait = 0;
    }

    /* S8k, first instruction: the deadline passes during the call that tiered
     * down. The nested run stops before its first instruction, where the
     * compiled body it stands in for would have polled. */
    { memset(RAM, 0, MEMSZ); init_cpu(); g_aot_called = 0;
      g_c.emulation = 0;
      cpu_mirrors_to_p(&g_c);
      g_aot_gap_walks_into_wait = 1;
      uint8_t main_line[] = { 0x22,0x00,0x81,0x00, 0x80,0xFE }; /* JSL fake compiled root; BRA self */
      uint8_t gap[] = { 0xE6,0x30, 0x6B };                      /* $8300: INC $30; RTL */
      load(0x8000, main_line, sizeof main_line);
      load(0x8300, gap, sizeof gap);
      g_c.master_cycles = 1000;
      g_test_irq_latch = 0;
      interp_bridge_set_master_deadline(1001);
      interp_bridge_set_irq_deadline(test_next_irq_latch);
      int rc = interp_bridge_run_until_quiescent(&g_c, 0x008000);
      interp_bridge_set_irq_deadline(NULL);
      interp_bridge_set_master_deadline(0);
      printf("S8k nested gap frame stops before its first instruction\n");
      CHECK(rc == 1 && g_aot_called == 1, "rc=%d aot_called=%d exp 1/1", rc, g_aot_called);
      CHECK(interp_bridge_lle_resume_pc() == 0x008300 && RAM[0x30] == 0,
            "resume=$%06X count=%02X exp $008300/00",
            (unsigned)interp_bridge_lle_resume_pc(), RAM[0x30]);
      g_aot_gap_walks_into_wait = 0; }

    /* S8i: a raster IRQ latching inside region-paced compiled code. The
     * interpreter syncs the beam after every opcode and yields at the first
     * boundary after the comparator latches; paced code must yield at that
     * same boundary rather than at the frame deadline. The body runs to
     * master 200 and reports its boundary there; the frame deadline is far
     * away. Aggregate blocks report no boundary and keep their behavior. */
    {
      static const struct {
        const char *what;
        /* boundary: 1 = reported at the poll, 2 = only earlier. raise: 1 =
         * the line rises in the body, 2 = pending on entry and acknowledged
         * in the body. latch/relatch: next_latch() on entry/in the body. */
        int armed, boundary, flag_i, raise, yield;
        uint64_t latch, relatch;
        /* The body's last instruction polled with I: 0 not recorded (no
         * CLI/SEI/REP/SEP/PLP), 1 clear (SEI), 2 set (CLI). */
        int poll_i;
      } cases[] = {
        {"latch reached",                 1, 1, 0, 0, 1, 151,   0, 0},
        {"I set",                         1, 1, 1, 0, 0, 151,   0, 0},
        {"comparator moved past it",      1, 1, 0, 0, 0, 151, 501, 0},
        {"comparator moved before it",    1, 1, 0, 0, 1, 501, 151, 0},
        {"IRQ already pending",           1, 1, 0, 1, 1,   0,   0, 0},
        {"acknowledged, next match ahead",1, 1, 0, 2, 0, 501,   0, 0},
        {"aggregate block",               1, 0, 0, 0, 0, 151,   0, 0},
        {"stale boundary",                1, 2, 0, 0, 0, 151,   0, 0},
        {"not armed",                     0, 1, 0, 0, 0, 151,   0, 0},
        {"CLI ended the block",           1, 1, 0, 0, 0, 151,   0, 2},
        {"SEI ended the block",           1, 1, 1, 0, 1, 151,   0, 1},
      };
      for (unsigned k = 0; k < sizeof cases / sizeof cases[0]; k++) {
        memset(RAM, 0, MEMSZ); init_cpu(); g_aot_called = 0;
        g_aot_deadline_unwind = 1;
        g_aot_paced_boundary = cases[k].boundary;
        g_test_snes.inIrq = cases[k].raise == 2;   /* pending until acknowledged */
        g_test_irq_latch = cases[k].latch;
        g_test_irq_relatch = cases[k].relatch;
        g_test_irq_raise = cases[k].raise;
        g_aot_poll_i = cases[k].poll_i;
        interp_bridge_set_master_deadline(1000000);
        interp_bridge_set_irq_deadline(cases[k].armed ? test_next_irq_latch : NULL);
        g_c._flag_I = (uint8)cases[k].flag_i;
        cpu_mirrors_to_p(&g_c);
        uint8_t scheduler[] = {
            0x22,0x00,0x81,0x00,               /* JSL fake compiled root */
            0xA9,0x5A,                         /* runs only without a yield */
            0xAD,0x20,0x00, 0xD0,0xFB          /* cooperative wait loop */
        };
        load(0x8000, scheduler, sizeof scheduler);
        RAM[0x20] = 0;
        int rc = interp_bridge_run_loop(&g_c, 0x008000, 0x008006, 0x0020, 0);
        printf("S8i paced IRQ deadline: %s\n", cases[k].what);
        CHECK(g_aot_called == 1, "%s: aot_called=%d exp 1", cases[k].what, g_aot_called);
        if (cases[k].yield) {
          CHECK(rc == 1, "%s: rc=%d exp 1", cases[k].what, rc);
          CHECK(interp_bridge_lle_resume_pc() == 0x008100,
                "%s: resume=$%06X exp $008100", cases[k].what,
                (unsigned)interp_bridge_lle_resume_pc());
          CHECK((g_c.A & 0xFF) == 0x00,
                "%s: A.lo=%02X exp 00 (continuation not run)", cases[k].what, g_c.A & 0xFF);
        } else {
          CHECK((g_c.A & 0xFFFF) == 0x015A,
                "%s: A=%04X exp 015A (body and continuation ran)", cases[k].what,
                g_c.A & 0xFFFF);
        }
        interp_bridge_set_irq_deadline(NULL);
        interp_bridge_set_master_deadline(0);
        g_aot_deadline_unwind = 0; g_aot_paced_boundary = 0; g_aot_poll_i = 0;
        g_test_irq_latch = g_test_irq_relatch = 0; g_test_irq_raise = 0;
        g_test_snes.inIrq = false;
      }
    }

    /* S8r: an IRQ deadline suspends a compiled frame; the next slice resumes
     * it at its first instruction, with the IRQ still due. The interpreter
     * takes no IRQ before a run's first instruction (it polls from its second
     * step), so the resumed frame's boundary poll before that instruction
     * must not either: the IRQ is taken after it, as when it is interpreted.
     * The frame resumes in the variant it was suspended in. */
    { memset(RAM, 0, MEMSZ); init_cpu(); g_aot_called = 0;
      g_c.emulation = 0; g_c._flag_I = 0; cpu_mirrors_to_p(&g_c);   /* resume is native-only */
      g_test_resume_count = 1; g_s8r_frame = 1; g_s8r_first_poll_fired = 0;
      g_test_irq_latch = 151;
      interp_bridge_set_master_deadline(1000000);
      interp_bridge_set_irq_deadline(test_next_irq_latch);
      uint8_t scheduler[] = {0x22,0x00,0x81,0x00};   /* JSL the compiled root */
      load(0x8000, scheduler, sizeof scheduler);
      int rc = interp_bridge_run_until_quiescent(&g_c, 0x008000);
      printf("S8r resumed first instruction runs before the IRQ\n");
      CHECK(rc == 1 && g_aot_called == 1 && interp_bridge_lle_resume_pc() == S8R_PC &&
            g_c.S == S8R_ENTRY_S,
            "suspend: rc=%d called=%d resume=$%06X S=%04X exp 1/1/$%06X/%04X", rc,
            g_aot_called, (unsigned)interp_bridge_lle_resume_pc(), g_c.S,
            (unsigned)S8R_PC, S8R_ENTRY_S);
      rc = interp_bridge_run_until_quiescent(&g_c, S8R_PC);
      CHECK(rc == 1 && !g_s8r_first_poll_fired && g_c.A == 0x0103 &&
            interp_bridge_lle_resume_pc() == S8R_PC + 1,
            "resume: rc=%d first poll fired=%d A=%04X resume=$%06X exp 1/0/0103/$%06X",
            rc, g_s8r_first_poll_fired, g_c.A, (unsigned)interp_bridge_lle_resume_pc(),
            (unsigned)(S8R_PC + 1));
      interp_bridge_set_irq_deadline(NULL);
      interp_bridge_set_master_deadline(0);
      g_test_resume_count = 0; g_s8r_frame = 0; g_test_irq_latch = 0; }

    /* S8rr: run-ahead's rollback. A rollback load drops the suspended frame
     * (its record holds a host function pointer, which the rollback blob does
     * not carry), so the frame would go on interpreted -- here, into the zero
     * bytes at S8R_PC. Run-ahead keeps the bridge's host state with its
     * snapshot and restores it after loading that same snapshot; the frame
     * then resumes compiled exactly as S8r's does. The interpreted-cycle
     * totals keep the speculative work: host work counters never rewind. */
    { memset(RAM, 0, MEMSZ); init_cpu(); g_aot_called = 0;
      g_c.emulation = 0; g_c._flag_I = 0; cpu_mirrors_to_p(&g_c);
      g_test_resume_count = 1; g_s8r_frame = 1; g_s8r_first_poll_fired = 0;
      g_test_irq_latch = 151;
      interp_bridge_set_master_deadline(1000000);
      interp_bridge_set_irq_deadline(test_next_irq_latch);
      uint8_t scheduler[] = {0x22,0x00,0x81,0x00};   /* JSL the compiled root */
      load(0x8000, scheduler, sizeof scheduler);
      int rc = interp_bridge_run_until_quiescent(&g_c, 0x008000);
      static uint8_t keep[INTERP_BRIDGE_SPECULATION_KEEP_BYTES];
      static uint8_t rb[INTERP_BRIDGE_STATE_CAPACITY];
      interp_bridge_speculation_keep(keep);
      const uint64_t cyc0 = interp816_domain_cycles(INTERP816_DOMAIN_SCPU);
      const uint64_t ins0 = interp816_domain_insns(INTERP816_DOMAIN_SCPU);
      interp_bridge_rb_state_save(rb);
      interp816_account(INTERP816_DOMAIN_SCPU, 77);   /* a speculative frame's work */
      interp_bridge_rb_state_load(rb);
      interp_bridge_speculation_restore(keep);
      printf("S8rr run-ahead rollback keeps the suspended compiled frame\n");
      CHECK(rc == 1, "suspend: rc=%d exp 1", rc);
      CHECK(interp816_domain_cycles(INTERP816_DOMAIN_SCPU) == cyc0 + 77 &&
            interp816_domain_insns(INTERP816_DOMAIN_SCPU) == ins0 + 1,
            "counters: cycles %llu insns %llu exp %llu/%llu",
            (unsigned long long)interp816_domain_cycles(INTERP816_DOMAIN_SCPU),
            (unsigned long long)interp816_domain_insns(INTERP816_DOMAIN_SCPU),
            (unsigned long long)cyc0 + 77, (unsigned long long)ins0 + 1);
      rc = interp_bridge_run_until_quiescent(&g_c, S8R_PC);
      CHECK(rc == 1 && !g_s8r_first_poll_fired && g_c.A == 0x0103 &&
            interp_bridge_lle_resume_pc() == S8R_PC + 1,
            "resume: rc=%d first poll fired=%d A=%04X resume=$%06X exp 1/0/0103/$%06X",
            rc, g_s8r_first_poll_fired, g_c.A, (unsigned)interp_bridge_lle_resume_pc(),
            (unsigned)(S8R_PC + 1));
      interp_bridge_set_irq_deadline(NULL);
      interp_bridge_set_master_deadline(0);
      g_test_resume_count = 0; g_s8r_frame = 0; g_test_irq_latch = 0; }

    /* S8s: a beam stall (HDMA) inside region-paced compiled code. The
     * interpreter walks the beam after every opcode, so a stall point crossed
     * by an instruction is charged before the next boundary's IRQ poll. Paced
     * code must charge it at that same boundary: the body runs to master 200
     * past a stall point at 180 that costs 42, and the IRQ latches at 230, so
     * the poll at 242 takes it. A stall point not yet reached charges nothing
     * and the IRQ stays ahead. */
    {
      static const struct { const char *what; uint64_t stall_at; int yield; uint64_t master; } cases[] = {
        {"stall point crossed", 180, 1, 242},
        {"stall point ahead",   210, 0, 200},
      };
      for (unsigned k = 0; k < sizeof cases / sizeof cases[0]; k++) {
        memset(RAM, 0, MEMSZ); init_cpu(); g_aot_called = 0;
        g_aot_deadline_unwind = 1; g_aot_paced_boundary = 1;
        g_test_irq_latch = 230;
        g_test_stall_at = cases[k].stall_at; g_test_stall_clocks = 42;
        interp_bridge_set_master_deadline(1000000);
        interp_bridge_set_irq_deadline(test_next_irq_latch);
        g_c._flag_I = 0;
        cpu_mirrors_to_p(&g_c);
        uint8_t scheduler[] = {
            0x22,0x00,0x81,0x00,               /* JSL fake compiled root */
            0xA9,0x5A,                         /* runs only without a yield */
            0xAD,0x20,0x00, 0xD0,0xFB          /* cooperative wait loop */
        };
        load(0x8000, scheduler, sizeof scheduler);
        RAM[0x20] = 0;
        int rc = interp_bridge_run_loop(&g_c, 0x008000, 0x008006, 0x0020, 0);
        printf("S8s paced boundary charges a beam stall: %s\n", cases[k].what);
        CHECK(g_aot_called == 1, "%s: aot_called=%d exp 1", cases[k].what, g_aot_called);
        if (cases[k].yield) {
          CHECK(rc == 1 && interp_bridge_lle_resume_pc() == 0x008100 &&
                g_c.master_cycles == cases[k].master,
                "%s: rc=%d resume=$%06X master=%llu exp 1/$008100/%llu (IRQ taken "
                "at the boundary after the stall)", cases[k].what, rc,
                (unsigned)interp_bridge_lle_resume_pc(),
                (unsigned long long)g_c.master_cycles,
                (unsigned long long)cases[k].master);
        } else {
          CHECK((g_c.A & 0xFFFF) == 0x015A,
                "%s: A=%04X exp 015A (no stall at the boundary, no IRQ)",
                cases[k].what, g_c.A & 0xFFFF);
        }
        interp_bridge_set_irq_deadline(NULL);
        interp_bridge_set_master_deadline(0);
        g_aot_deadline_unwind = 0; g_aot_paced_boundary = 0;
        g_test_irq_latch = 0; g_test_stall_at = UINT64_MAX;
        g_test_snes.inIrq = false;
      }
    }

    /* A deadline inside scheduler -> AOT -> gap -> AOT belongs to the host,
     * not the nested gap's immediate bounce owner. Retain PHP/JSL and resume
     * the exact inner PC before any outer compiled continuation executes. */
    { memset(RAM, 0, MEMSZ); init_cpu();
      g_aot_nested_deadline = 1; g_after_nested_deadline = 0;
      uint8_t scheduler[] = {0x22,0x00,0x81,0x00,0xa9,0x5a,0xad,0x20,0x00,0xd0,0xfb};
      uint8_t nested[] = {0x08,0x22,0x00,0x82,0x00,0x28,0x6b};
      load(0x8000,scheduler,sizeof scheduler);load(0x8300,nested,sizeof nested);
      RAM[FAKE_AOT_2]=0x6b;
      interp_bridge_set_master_deadline(100);
      int rc=interp_bridge_run_loop(&g_c,0x8000,0x8006,0x20,0);
      uint32_t resume=interp_bridge_lle_resume_pc();
      printf("S8g nested deadline preserves inner PC and guest stack\n");
      CHECK(rc==1 && resume==FAKE_AOT_2,"rc=%d resume=%06X exp 1/008200",rc,resume);
      CHECK(g_after_nested_deadline==0 && g_c.A==0,"outer continuation ran after deadline");
      CHECK(g_c.S==0x1f8,"S=%04X exp 01F8 (both JSLs and PHP retained)",g_c.S);
      interp_bridge_set_master_deadline(0);g_aot_nested_deadline=0;
      if(resume==FAKE_AOT_2) {
        rc=interp_bridge_run_loop(&g_c,resume,0x8006,0x20,0);
        CHECK(rc==1 && g_c.S==0x1ff && (g_c.A&255)==0x5a,
              "resumed RTL/PLP/RTL must restore stack and reach caller");
      }
    }

    /* S9: the same rewrite below the paired AOT root belongs to a compiled
     * ancestor, not directly to the scheduler interpreter.  Finish that
     * ancestor's epilogue in the nested tier, propagate SKIP_1 through its
     * host frame, then let the root return normally to the bridge. */
    { memset(RAM, 0, MEMSZ); init_cpu(); g_aot_called = 0;
      g_aot_nested_rewrite = 1;
      uint8_t caller[] = {
          0x22,0x00,0x81,0x00,                 /* JSL fake compiled root */
          0xAD,0x20,0x00, 0xD0,0xFB            /* scheduler yield loop */
      };
      uint8_t parent_epilogue[] = {0xAB,0x28,0x6B}; /* PLB; PLP; RTL */
      load(0x8000, caller, sizeof caller);
      load(0x8200, parent_epilogue, sizeof parent_epilogue);
      RAM[0x20] = 0;
      int rc = interp_bridge_run_loop(&g_c, 0x008000, 0x008004, 0x0020, 0);
      printf("S9 nested AOT rewritten return resumes compiled ancestor\n");
      CHECK(rc == 1, "rc=%d exp 1", rc);
      CHECK(g_aot_called == 1, "aot_called=%d exp 1", g_aot_called);
      CHECK(g_c.A == 0x0100,
            "A=%04X exp 0100 (compiled root resumed after parent)", g_c.A);
      CHECK(g_c.S == 0x01FF, "S=%04X exp 01FF (all guest frames balanced)", g_c.S);
      CHECK(g_recomp_stack_top == 0, "recomp depth=%d exp 0", g_recomp_stack_top);
      g_aot_nested_rewrite = 0; }

    /* S9b: a direct nested bounce can rewrite past the interpreter owner's
     * stack boundary into a compiled ancestor. That ancestor epilogue must
     * execute in a nested tier and propagate SKIP_1, rather than being resumed
     * by both the interpreter and its compiled host frame. */
    { memset(RAM, 0, MEMSZ); init_cpu(); g_aot_called = 0;
      g_aot_crosses_interp_owner = 1;
      g_post_return_skip = 1;
      uint8_t caller[] = {0x20,0x00,0x81, 0xA9,0x5A, 0x60};
      uint8_t ancestor_epilogue[] = {0x60};
      uint8_t nested[] = {0x20,0x00,0x82, 0xA9,0xEE, 0x60};
      load(0x8000, caller, sizeof caller);
      load(0x8200, ancestor_epilogue, sizeof ancestor_epilogue);
      load(0x8400, nested, sizeof nested);
      cpu_push_jsr_return_frame(&g_c);
      int rc = interp_bridge_run(&g_c, 0x008000);
      printf("S9b rewritten return crossing interpreter owner skips ancestor\n");
      CHECK(rc == 1, "rc=%d exp 1", rc);
      CHECK(g_aot_called == 2, "aot_called=%d exp 2", g_aot_called);
      CHECK((g_c.A & 0xFF) == 0x5A,
            "A.lo=%02X exp 5A (compiled root consumed once)", g_c.A & 0xFF);
      CHECK(g_c.S == 0x01FF, "S=%04X exp 01FF (ancestor consumed once)", g_c.S);
      CHECK(g_recomp_stack_top == 0, "recomp depth=%d exp 0", g_recomp_stack_top);
      g_aot_crosses_interp_owner = 0; }

    /* A compiled child can also consume the finite interpreter owner's own
     * return frame. Complete that host call without interpreting its popped
     * continuation or manufacturing a skip into an unrelated compiled host. */
    for (int frame_size = 2; frame_size <= 3; ++frame_size) {
      memset(RAM, 0, MEMSZ); init_cpu(); g_aot_called = 0;
      g_aot_skips_interp_owner = frame_size; g_owner_target_result = 0;
      uint8_t owner[] = {0x20,0x00,0x81, 0xE6,0x22, 0xDB};
      load(0x8000, owner, sizeof owner);
      /* Model an ordinary generated host outside this finite bridge. */
      g_recomp_stack_top = 1; g_cpu_entry_s[0] = 0x01FF;
      if (frame_size == 2) cpu_push_jsr_return_frame(&g_c);
      else cpu_push_jsl_return_frame(&g_c);
      int rc = interp_bridge_run(&g_c, 0x008000);
      printf("S9c finite interpreter owner returns via %d-byte frame\n", frame_size);
      CHECK(rc == 1, "rc=%d exp 1 (owner completed)", rc);
      CHECK(g_owner_target_result, "popped owner frame must target its bridge");
      CHECK(RAM[0x22] == 0, "discarded owner continuation executed");
      CHECK(g_c.S == 0x01FF, "S=%04X exp 01FF", g_c.S);
      CHECK(g_recomp_stack_top == 1, "unrelated compiled host was consumed");
      g_aot_skips_interp_owner = 0; g_recomp_stack_top = 0;
      uint8_t next[] = {0xA9,0x5A,0x60}; load(0x8500,next,sizeof next);
      cpu_push_jsr_return_frame(&g_c);
      rc = interp_bridge_run(&g_c,0x008500);
      CHECK(rc == 1 && g_c.S == 0x01FF && (g_c.A & 0xFF) == 0x5A,
            "completed owner left a stale unwind for the next call");
    }

    /* S10: a synchronous message box waits for fresh automatic-joypad data
     * by polling $4218/$4219. With no input it must yield to the host and
     * resume at the start of the hardware poll; once a button appears, it
     * exits through the original RTS with the caller frame balanced. */
    { memset(RAM, 0, MEMSZ); init_cpu();
      uint8_t c[] = {
          0xAD,0x12,0x42,                    /* LDA $4212 */
          0x89,0x01,                         /* BIT #$01 */
          0xD0,0xF9,                         /* BNE start */
          0xAD,0x18,0x42,                    /* LDA $4218 */
          0xD0,0x05,                         /* BNE done */
          0xAD,0x19,0x42,                    /* LDA $4219 */
          0xF0,0xEF,                         /* BEQ start */
          0x60                               /* done: RTS */
      };
      uint8_t scheduler_wait[] = {
          0xAD,0x20,0x00, 0xD0,0xFB          /* LDA $20; BNE self */
      };
      load(0x8000, c, sizeof c);
      load(0x8100, scheduler_wait, sizeof scheduler_wait);
      RAM[0x4212] = 0; RAM[0x4218] = 0; RAM[0x4219] = 0;
      /* Real JSR frame returning to the scheduler wait at $8100. */
      cpu_write8(&g_c, 0, g_c.S, 0x80); g_c.S--;
      cpu_write8(&g_c, 0, g_c.S, 0xFF); g_c.S--;
      int rc1 = interp_bridge_run_loop(&g_c, 0x008000,
                                       0x008100, 0x0020, 0);
      printf("S10 automatic-joypad wait yields and resumes\n");
      CHECK(rc1 == 1, "first rc=%d exp 1 (input wait yielded)", rc1);
      CHECK(g_c.S == 0x01FD, "yield S=%04X exp 01FD (caller retained)", g_c.S);
      CHECK(interp_bridge_lle_resume_pc() == 0x008000,
            "resume=$%06X exp $008000 (re-read joypad)",
            (unsigned)interp_bridge_lle_resume_pc());
      RAM[0x4218] = 0x80;                    /* host supplies a button */
      int rc2 = interp_bridge_run_loop(&g_c, interp_bridge_lle_resume_pc(),
                                       0x008100, 0x0020, 0);
      CHECK(rc2 == 1, "second rc=%d exp 1 (input observed)", rc2);
      CHECK(g_c.S == 0x01FF, "return S=%04X exp 01FF (balanced)", g_c.S); }

    /* S11: a dispatch-table row with no exact AOT M/X body is a known LLE
     * entry, not a mid-caller continuation.  cpu_dispatch_pc_from invokes
     * this bridge after the prior RTS already popped, so the current S is the
     * target's unwind watermark and the inherited return frame is consumed. */
    { memset(RAM, 0, MEMSZ); init_cpu();
      uint8_t c[] = {0xA9,0x44, 0x60};       /* LDA #$44 ; RTS */
      load(0x8300, c, sizeof c);
      cpu_push_jsr_return_frame(&g_c);       /* inherited target return frame */
      RecompReturn r = interp_tier_dispatch_popped_return(
          &g_c, 0x008300, 0x0082FE, 0x01FF);
      printf("S11 known non-AOT dispatch row executes exact LLE\n");
      CHECK(r == RECOMP_RETURN_NORMAL, "r=%d exp NORMAL", (int)r);
      CHECK((g_c.A & 0xFF) == 0x44, "A.lo=%02X exp 44", g_c.A & 0xFF);
      CHECK(g_c.S == 0x01FF, "S=%04X exp 01FF (inherited frame consumed)", g_c.S); }

    /* S12: the production feedback set must grow beyond the historical 4096
     * ceiling without dropping tuples. Kind is part of the tuple key, too. */
    { int before = 0, after = 0;
      interp_tier2_stats(&before, NULL, NULL);
      for (unsigned i = 0; i < 4352; ++i)
          Tier2CoverageTestRecord(0xC00000u + i, 0xC10000u + i,
                                  (uint8_t)(i & 3), 3, 1);
      Tier2CoverageTestRecord(0xD00000u, 0xD10000u, 3, 3, 1);
      Tier2CoverageTestRecord(0xD00000u, 0xD10000u, 3, 4, 1);
      interp_tier2_stats(&after, NULL, NULL);
      printf("S12 growable, kind-exact coverage set\n");
      CHECK(after == before + 4354, "sites=%d exp %d", after, before + 4354); }

    /* S13: a runtime-pointer JSR falls back to the interpreter at a state
     * handler whose 16-bit PLA consumes that inner JSR frame, then RTL
     * consumes the compiled caller's outer JSL frame. This is a clean guest
     * non-local return, not a balanced call return, so propagate at least
     * SKIP_1 even when the synthetic resolver has no matching ancestor. */
    { memset(RAM, 0, MEMSZ); init_cpu(); g_post_return_skip = 0;
      g_c.emulation = 0; g_c.m_flag = 0; g_c.x_flag = 0;
      cpu_mirrors_to_p(&g_c);
      uint8_t c[] = {0x68,0x6B};              /* PLA (16-bit) ; RTL */
      load(0x8400, c, sizeof c);
      cpu_push_jsl_return_frame(&g_c);        /* compiled caller's outer frame */
      cpu_push_jsr_return_frame(&g_c);        /* runtime dispatch's call frame */
      RecompReturn r = interp_tier_run_call_frame(
          &g_c, 0x008400, 0x0083FC, 2, NULL);
      printf("S13 runtime call propagates interpreted PLA; RTL NLR\n");
      CHECK(r == RECOMP_RETURN_SKIP_1, "r=%d exp SKIP_1", (int)r);
      CHECK(g_c.S == 0x01FF,
            "S=%04X exp 01FF (inner JSR and outer JSL consumed)", g_c.S); }

    /* S13b: compiled code calls an interpreted routine, and an HDMA stall
     * falls inside that call instruction. The run settles it before its first
     * instruction, not after it. */
    { memset(RAM, 0, MEMSZ); init_cpu(); g_post_return_skip = 0;
      uint8_t c[] = {0xEA,0x60};              /* NOP ; RTS */
      load(0x8400, c, sizeof c);
      cpu_push_jsr_return_frame(&g_c);
      g_c.master_cycles = 1000;
      g_test_stall_at = 990; g_test_stall_clocks = 42;
      interp_bridge_set_pre_opcode_hook(0x008400, note_clock);
      interp_tier_run_call_frame(&g_c, 0x008400, 0x0083FC, 2, NULL);
      interp_bridge_set_pre_opcode_hook(0, NULL);
      printf("S13b call into the interpreter settles a beam stall first\n");
      CHECK(g_noted_clock == 1042, "first instruction at %llu exp 1042",
            (unsigned long long)g_noted_clock);
      g_test_stall_at = UINT64_MAX; }

    /* S14: redirecting an ordinary instruction or a call directly to RTS
     * must decode RTS anew and consume exactly the inherited return frame. */
    for (unsigned i = 0; i < 2; ++i) {
      memset(RAM, 0, MEMSZ); init_cpu(); g_aot_called = 0;
      uint8_t c[] = {i ? 0x20 : 0xA9, 0x00, 0x81, 0x60};
      load(0x8400, c, sizeof c); RAM[0x8500] = 0x60;
      cpu_push_jsr_return_frame(&g_c);
      interp_bridge_set_pre_opcode_hook(0x008400, redirect_to_return);
      int rc = interp_bridge_run(&g_c, 0x008400);
      interp_bridge_set_pre_opcode_hook(0, NULL);
      printf("S14 hook redirects %s to terminal RTS\n", i ? "JSR" : "LDA");
      CHECK(rc == 1 && g_c.S == 0x01FF, "rc=%d S=%04X", rc, g_c.S);
      CHECK(g_aot_called == 0, "abandoned call dispatched %d times", g_aot_called);
    }
    /* Explicit capture semantics survive a generated low-bank mirror and
     * distinguish an ordinary continuation whose entry equals its site. */
    for (unsigned tail = 0; tail < 2; ++tail) {
      memset(RAM, 0, MEMSZ); init_cpu(); g_post_return_skip = 0;
      g_c.emulation = 0; g_c.PB = 0xA6; cpu_mirrors_to_p(&g_c);
      uint8_t jump[] = {0xDC,0x00,0x10}; /* JML [$1000] */
      uint8_t body[] = {0xA9,0x07,0x60}; /* LDA #7 ; RTS */
      load(0xA69000, jump, sizeof jump); load(0xA69100, body, sizeof body);
      RAM[0x1000] = 0x00; RAM[0x1001] = 0x91; RAM[0x1002] = 0xA6;
      cpu_push_jsr_return_frame(&g_c);
      RecompReturn r = tail
          ? interp_tier_dispatch_tail_ex(&g_c, 0xA69000, 0x269000, g_c.S, 2, true)
          : interp_tier_dispatch_balanced(&g_c, 0xA69000, 0x269000, g_c.S, 2, true);
      CHECK(r == RECOMP_RETURN_NORMAL && g_c.S == 0x01FF && g_c.A == 7,
            "mirrored indirect tail=%u r=%d S=%04X A=%04X", tail, r, g_c.S, g_c.A);
    }
    { memset(RAM, 0, MEMSZ); init_cpu(); g_post_return_skip = 0;
      g_c.emulation = 0; g_c.PB = 0xA6; cpu_mirrors_to_p(&g_c);
      uint8_t body[] = {0xA9,0x07,0x60};
      load(0xA69200, body, sizeof body); cpu_push_jsr_return_frame(&g_c);
      RecompReturn r = interp_tier_dispatch_balanced(
          &g_c, 0xA69200, 0xA69200, g_c.S, 2, false);
      CHECK(r == RECOMP_RETURN_NORMAL && g_c.S == 0x01FF && g_c.A == 7,
            "ordinary continuation r=%d S=%04X A=%04X", r, g_c.S, g_c.A);
    }
    tier2_capture_flush();
    { FILE *f = fopen(journal, "rb"); char line[8192];
      int jump = 0, continuation = 0, false_target = 0;
      while (f && fgets(line, sizeof line, f)) {
        if (strstr(line, "\"site_pc24\":\"0xA69000\"") &&
            strstr(line, "\"target_pc24\":\"0xA69100\"") &&
            strstr(line, "\"site_kind\":\"indirect_goto\"") &&
            strstr(line, "\"completed_hits\":1")) jump = 1;
        if (strstr(line, "\"site_pc24\":\"0xA69200\"") &&
            strstr(line, "\"target_pc24\":\"0xA69200\"") &&
            strstr(line, "\"site_kind\":\"indirect_dispatch\"") &&
            strstr(line, "\"completed_hits\":1")) continuation = 1;
        if (strstr(line, "\"target_pc24\":\"0xA69202\"")) false_target = 1;
      }
      if (f) fclose(f);
      CHECK(jump, "journal must retain live jump PC and resolved destination");
      CHECK(continuation, "journal must retain ordinary continuation entry");
      CHECK(!false_target, "first instruction fall-through is not a discovered entry");
    }
    /* S15: composition is ordered/idempotent; redirection stops old-PC hooks
     * and classifies the destination opcode, including its return boundary. */
    { memset(RAM,0,MEMSZ);init_cpu();g_aot_called=0;
      interp_bridge_set_pre_opcode_hook(0,NULL);
      RAM[0x8000]=0xea;                    /* old PC is NOP */
      uint8_t c[]={0x20,0x00,0x81,0xa9,0x55,0x60}; /* destination JSR AOT; LDA #55; RTS */
      load(0x8010,c,sizeof(c));
      CHECK(interp_bridge_add_pre_opcode_hook(0x008000,observe_a),"first observer registered");
      CHECK(interp_bridge_add_pre_opcode_hook(0x808000,observe_a),"same observer/mirrored PC idempotent");
      CHECK(interp_bridge_add_pre_opcode_hook(0x008000,redirect_b),"second observer composed");
      CHECK(interp_bridge_add_pre_opcode_hook(0x008000,forbidden_c),"third observer registered");
      CHECK(interp_bridge_add_pre_opcode_hook(0x008010,observe_dest),"destination observer registered");
      cpu_push_jsr_return_frame(&g_c);
      int rc=interp_bridge_run(&g_c,0x008000);
      CHECK(rc==1 && g_c.S==0x01ff,"redirected routine returns balanced");
      CHECK(hook_order==12 && hook_a==1 && hook_b==1 && hook_c==0,"ordered composition and terminal redirect");
      CHECK(hook_dest==1 && g_aot_called==1,"destination hooks and JSR classification run");
      CHECK((g_c.A&0xff)==0x55 && g_c.X==0x23,"hook changes survive execution");
      init_cpu();RAM[0x8010]=0x60;          /* NOP -> RTS must recognize immediate return */
      cpu_push_jsr_return_frame(&g_c);
      rc=interp_bridge_run(&g_c,0x008000);
      CHECK(rc==1 && g_c.S==0x01ff,"redirected RTS is classified as return");
      interp_bridge_set_pre_opcode_hook(0,NULL);
    }
    /* S15b: combined game mods exceed 192 observers. Execute every site,
     * including the late registrations that MMX Boss Rush used to lose. */
    { memset(RAM,0,MEMSZ);init_cpu();hook_dest=0;
      interp_bridge_set_pre_opcode_hook(0,NULL);
      for(unsigned i=0;i<208;++i) {
        RAM[0x8000+i]=0xea;
        CHECK(interp_bridge_add_pre_opcode_hook(0x008000+i,observe_dest),
              "combined-mod observer %u registered",i);
      }
      RAM[0x8000+208]=0x60;
      cpu_push_jsr_return_frame(&g_c);
      int rc=interp_bridge_run(&g_c,0x008000);
      CHECK(rc==1 && g_c.S==0x01ff,"combined-mod routine returns balanced");
      CHECK(hook_dest==208,"every observer executes, including the late sites");
      interp_bridge_set_pre_opcode_hook(0,NULL);
    }
    /* Removable mod hooks share the native boundary with existing owners.
     * Mutations affect the next invocation, not the current callback order. */
    { init_cpu();mutable_order=0;uint32_t redirect=0;bool invoked=false;
      interp_bridge_set_pre_opcode_hook(0,NULL);
      CHECK(interp_bridge_add_pre_opcode_hook(0x008000,mutable_remove_self),"native self-remover registered");
      CHECK(interp_bridge_add_pre_opcode_hook(0x008000,mutable_add_late),"native later owner registered");
      CHECK(!interp_bridge_run_native_pre_opcode_hooks(&g_c,0x008000,&redirect,&invoked,NULL) && invoked,
            "native mutation invocation retains callback effects");
      CHECK(mutable_order==12,"self-removal must not skip later owner or run a newly added owner: %u",mutable_order);
      mutable_order=0;
      interp_bridge_run_native_pre_opcode_hooks(&g_c,0x008000,&redirect,&invoked,NULL);
      CHECK(mutable_order==23,"next invocation sees the updated ordered registry: %u",mutable_order);
      CHECK(interp_bridge_add_pre_opcode_hook(0x018000,mutable_late),"same-PC16 other bank registered");
      CHECK(interp_bridge_remove_pre_opcode_hook(0x008000,mutable_add_late),"remove exact first owner");
      CHECK(interp_bridge_remove_pre_opcode_hook(0x008000,mutable_late),"remove exact later owner");
      CHECK(interp_bridge_native_hooks_armed(0x008000),"other bank retains PC16 filter");
      invoked=true;
      CHECK(!interp_bridge_run_native_pre_opcode_hooks(&g_c,0x008000,&redirect,&invoked,NULL) && !invoked,
            "filter collision invokes no callback at the wrong full key");
      CHECK(interp_bridge_remove_pre_opcode_hook(0x018000,mutable_late),"remove final PC16 owner");
      CHECK(!interp_bridge_native_hooks_armed(0x008000),"last removal restores the unarmed native fast path");
      CHECK(!interp_bridge_remove_pre_opcode_hook(0x018000,mutable_late),"duplicate removal has no effect");
      interp_bridge_set_pre_opcode_hook(0,NULL);
    }
    /* S16: the always-on observability rings. One run of
     *   $8400 LDX #$05 / loop: DEX / BNE loop / STA $0420 /
     *         JSR $8200 (interpreted) / JSR $8100 (compiled) / RTS
     *   $8200 LDA #$33 / RTS
     * must leave exactly five control-transfer records -- the four taken
     * BNEs fold into ONE record, which is what keeps a spin's path in
     * readable -- and attribute the store to its exact instruction while the
     * compiled body sees no interpreter PC at all. */
    { memset(RAM, 0, MEMSZ); init_cpu(); g_aot_called = 0;
      uint8_t c[] = {0xA2,0x05, 0xCA, 0xD0,0xFD, 0x8D,0x20,0x04,
                     0x20,0x00,0x82, 0x20,0x00,0x81, 0x60};
      uint8_t callee[] = {0xA9,0x33, 0x60};
      load(0x8400, c, sizeof c);
      load(0x8200, callee, sizeof callee);
      cpu_push_jsr_return_frame(&g_c);
      g_write_site_pc24 = g_aot_saw_site_pc24 = 0xFFFFFFFFu;
      const uint64_t e0 = interp_bridge_edge_total();
      int rc = interp_bridge_run(&g_c, 0x008400);
      printf("S16 edge ring folds a loop; write site and resume writes recorded\n");
      CHECK(rc == 1 && g_c.S == 0x01FF, "rc=%d S=%04X exp balanced return", rc, g_c.S);
      const uint64_t e1 = interp_bridge_edge_total();
      CHECK(e1 - e0 == 5, "edges recorded=%llu exp 5",
            (unsigned long long)(e1 - e0));
      static const struct { uint32_t from, to; int kind; uint32_t count; } want[5] = {
          {0x000000, 0x008400, INTERP_EDGE_ENTRY,    1},
          {0x008403, 0x008402, INTERP_EDGE_BRANCH,   4},
          {0x008408, 0x008200, INTERP_EDGE_CALL,     1},
          {0x008202, 0x00840B, INTERP_EDGE_RETURN,   1},
          {0x00840B, 0x008100, INTERP_EDGE_AOT_CALL, 1},
      };
      for (int i = 0; i < 5 && e1 - e0 == 5; i++) {
        InterpEdge e;
        CHECK(interp_bridge_edge_get(e0 + (uint64_t)i, &e), "edge %d readable", i);
        CHECK(e.from_pc24 == want[i].from && e.to_pc24 == want[i].to &&
              e.kind == want[i].kind && e.count == want[i].count,
              "edge %d = $%06X->$%06X %s x%u, exp $%06X->$%06X %s x%u", i,
              (unsigned)e.from_pc24, (unsigned)e.to_pc24,
              interp_bridge_edge_kind_name(e.kind), (unsigned)e.count,
              (unsigned)want[i].from, (unsigned)want[i].to,
              interp_bridge_edge_kind_name(want[i].kind),
              (unsigned)want[i].count);
      }
      InterpEdge gone;
      CHECK(!interp_bridge_edge_get(e1, &gone), "a not-yet-written record is refused");
      CHECK(g_write_site_pc24 == 0x008405,
            "store attributed to $%06X exp $008405", (unsigned)g_write_site_pc24);
      CHECK(g_aot_saw_site_pc24 == 0,
            "compiled body saw interp PC $%06X exp 0", (unsigned)g_aot_saw_site_pc24);
      CHECK(g_interp_wlog_pc24 == 0,
            "interp PC $%06X still published after the bridge returned",
            (unsigned)g_interp_wlog_pc24);

      const uint64_t r0 = interp_bridge_resume_total();
      const uint32_t before = interp_bridge_lle_resume_pc();
      interp_bridge_set_lle_resume_pc(0x00ABCD);
      InterpResumeEvent re;
      memset(&re, 0, sizeof re);
      CHECK(interp_bridge_resume_total() == r0 + 1 &&
            interp_bridge_resume_get(r0, &re) &&
            re.site == INTERP_RESUME_SITE_EXTERNAL &&
            re.kind == INTERP_RESUME_KIND_SET &&
            re.old_pc24 == (before & 0xFFFFFFu) && re.new_pc24 == 0x00ABCD,
            "external resume write recorded old->new with its site");
      CHECK(!strcmp(interp_bridge_resume_site_name(re.site), "external"),
            "site name '%s'", interp_bridge_resume_site_name(re.site));
      interp_bridge_set_lle_resume_pc(before);
    }
    /* S17: the stable-poll detector is defined by state, not by opcodes.
     * A loop that returns to its head with identical registers, having
     * written nothing and read only WRAM/ROM, can only be released by an
     * interrupt or DMA: it must yield (or, nested, hand outward) at that head
     * whatever its instructions are. A loop that makes progress, writes, or
     * reads a device must keep running. */
    for (int wide = 0; wide < 2; ++wide) {
      /* (a) nested frame, a shape no byte matcher knew: LDA/AND/BNE */
      memset(RAM, 0, MEMSZ); init_cpu(); g_aot_called = 0; g_abandon_called = 0;
      g_c.emulation = 0;
      g_aot_gap_walks_into_wait = 1;
      uint8_t scheduler[] = {
          0x22,0x00,0x81,0x00,                 /* JSL fake compiled root */
          0xA9,0x5A, 0x85,0x21,                /* observable continuation */
          0xAD,0x20,0x00, 0xD0,0xFB            /* primary wait */
      };
      uint8_t gap[] = {
          0x08, 0xE2,0x20,                     /* PHP; SEP #$20 */
          0xAD,0x10,0x00,                      /* loop: LDA flag */
          0x29,0x01,                           /*       AND #$01 */
          0xD0,0xF9,                           /*       BNE loop */
          0x28, 0x6B                           /* PLP; RTL */
      };
      if (wide) gap[1] = 0xC2;                 /* REP #$20: AND #$0001 */
      uint8_t gap16[] = {
          0x08, 0xC2,0x20, 0xAD,0x10,0x00, 0x29,0x01,0x00, 0xD0,0xF8,
          0x28, 0x6B
      };
      load(0x8000, scheduler, sizeof scheduler);
      if (wide) load(0x8300, gap16, sizeof gap16);
      else load(0x8300, gap, sizeof gap);
      RAM[0x10] = 0x01;
      const uint64_t r0 = interp_bridge_resume_total();
      int rc = interp_bridge_run_loop(&g_c, 0x008000, 0x008008, 0x20, 0);
      printf("S17a nested %d-bit LDA/AND/BNE wait hands outward\n", wide ? 16 : 8);
      CHECK(rc == 1 && !g_abandon_called, "nested wait must yield without abandon");
      CHECK(interp_bridge_lle_resume_pc() == 0x008303,
            "resume=$%06X exp $008303 (loop head)",
            (unsigned)interp_bridge_lle_resume_pc());
      CHECK(resume_ring_has(r0, INTERP_RESUME_SITE_STABLE_POLL,
                            INTERP_RESUME_KIND_UNWIND_ARM),
            "nested frame must hand the wait outward (stable_poll unwind_arm)");
      CHECK(g_c.S == 0x01FB && RAM[0x21] == 0, "frames retained, caller not run");
      RAM[0x10] = 0x00;                        /* interrupt clears the flag */
      rc = interp_bridge_run_loop(&g_c, interp_bridge_lle_resume_pc(),
                                  0x008008, 0x20, 0);
      CHECK(rc == 1 && g_c.S == 0x01FF && RAM[0x21] == 0x5A,
            "release resumes PLP/RTL and the caller once: S=%04X", g_c.S);
      CHECK(g_aot_called == 1 && g_abandon_called == 0,
            "nested body not re-entered or abandoned");
      g_aot_gap_walks_into_wait = 0;
    }
    /* (b) scheduler frame, long-indexed WRAM read: LDX; LDA long,X; BMI */
    { memset(RAM, 0, MEMSZ); init_cpu();
      const uint8_t c[] = {0xA2,0x02, 0xBF,0x0E,0x00,0x7E, 0x30,0xFA, 0x60};
      RAM[0x7E0010] = 0x80;
      int rc = run_poll_task(c, sizeof c);
      printf("S17b long-indexed WRAM wait yields at its head\n");
      CHECK(rc == 1 && interp_bridge_lle_resume_pc() == 0x008002,
            "rc=%d resume=$%06X exp $008002", rc,
            (unsigned)interp_bridge_lle_resume_pc());
      RAM[0x7E0010] = 0x00;
      rc = interp_bridge_run_loop(&g_c, interp_bridge_lle_resume_pc(),
                                  0x008100, 0x0020, 0);
      CHECK(rc == 1 && interp_bridge_lle_resume_pc() == 0x008100,
            "released loop must RTS to the scheduler wait: resume=$%06X",
            (unsigned)interp_bridge_lle_resume_pc()); }
    /* (c) negatives: each loop is released by the "device" on visit 10 and
     * must still be running then -- never parked early. */
    { static const struct { const char *what; uint8_t code[12]; int len;
                            uint32_t head, addr; uint8_t value; } neg[3] = {
        {"MMIO read ($4212)", {0xAD,0x12,0x42, 0x10,0xFB, 0x60}, 6,
         0x008000, 0x004212, 0x80},
        {"loop that writes", {0xAD,0x10,0x00, 0x8D,0x11,0x00, 0x10,0xF8, 0x60}, 9,
         0x008000, 0x000010, 0x80},
        {"loop that counts", {0xE8, 0xAD,0x10,0x00, 0x10,0xFA, 0x60}, 7,
         0x008000, 0x000010, 0x80},
      };
      for (int k = 0; k < 3; k++) {
        memset(RAM, 0, MEMSZ); init_cpu();
        g_poll_visits = 0;
        g_poll_answer_addr = neg[k].addr;
        g_poll_answer_value = neg[k].value;
        interp_bridge_set_pre_opcode_hook(neg[k].head, poll_device);
        int rc = run_poll_task(neg[k].code, neg[k].len);
        interp_bridge_set_pre_opcode_hook(0, NULL);
        printf("S17c %s is not a stable poll\n", neg[k].what);
        CHECK(rc == 1 && g_poll_visits == 10 &&
              interp_bridge_lle_resume_pc() == 0x008100,
              "rc=%d visits=%u resume=$%06X exp 10 visits then scheduler wait",
              rc, g_poll_visits, (unsigned)interp_bridge_lle_resume_pc());
      }
    }
    /* S18: a vblank wait on a direct-page flag its NMI handler clears, run
     * whole-program to a master deadline. Interpreted, every read below $2000
     * is live, so it spins to the deadline. Declared idle, the bridge replays
     * the wait's cycle instead -- and must stop at the same clock, cycle
     * count, PC and registers, with the same APU flushes, as spinning. */
    printf("[S18] declared idle poll: replayed to the deadline, same as spinning\n");
    { static const uint8_t wait[] = {0xA9,0xFF, 0x85,0x01,   /* LDA #$FF / STA $01 */
                                     0xA5,0x01, 0xD0,0xFC};  /* LDA $01 / BNE -4   */
      const S18Run spin = s18_run(wait, sizeof wait, 0, 1);
      const S18Run replay = s18_run(wait, sizeof wait, 0x008904, 1);
      CHECK(spin.rc == 1 && spin.site == INTERP_RESUME_SITE_DEADLINE &&
            spin.master >= 51000 && (spin.a & 0xFF) == 0xFF &&
            (spin.resume == 0x008904 || spin.resume == 0x008906),
            "spinning did not reach the deadline in the loop");
      if (!s18_same(&spin, &replay)) { s18_print("spin", &spin); s18_print("replay", &replay); }
      CHECK(s18_same(&spin, &replay), "replay differs from spinning");
      CHECK(spin.interpreted > 1000 && replay.interpreted * 10 < spin.interpreted,
            "interpreted=%u/%u exp >1000 spinning, a tenth of that declared",
            spin.interpreted, replay.interpreted);

      /* Execution accounting. Every cycle of this run is either interpreted
       * or replayed, and a replayed cycle is not interpreted.
       * The replayed run charges the same total as spinning. */
      CHECK(spin.scpu_replayed == 0 && spin.scpu_interp == spin.cycles,
            "spin: interp=%llu replayed=%llu cycles=%llu",
            (unsigned long long)spin.scpu_interp,
            (unsigned long long)spin.scpu_replayed, (unsigned long long)spin.cycles);
      CHECK(replay.scpu_replayed > 0 &&
            replay.scpu_interp + replay.scpu_replayed == replay.cycles &&
            replay.scpu_interp < spin.scpu_interp,
            "replay: interp=%llu replayed=%llu cycles=%llu",
            (unsigned long long)replay.scpu_interp,
            (unsigned long long)replay.scpu_replayed,
            (unsigned long long)replay.cycles);

      /* Coprocessor interpreter work is its own counter: it neither raises
       * the S-CPU interpreted count nor eats the S-CPU's native cycles, even
       * when it exceeds every S-CPU cycle (the SA-1 runs faster and rarely
       * idles). The compiled share is whatever g_cpu.cycles charged beyond
       * the interpreted and replayed terms. */
      { InterpExecutionShare a, b;
        InterpExecutionShareGet(&a);
        /* 1000 cycles beyond the interpreted and replayed ones: compiled. */
        g_cpu.cycles = a.interp_cycles + a.scpu_replayed_cycles + 1000u;
        InterpExecutionShareGet(&a);
        const uint64_t all0 = interp816_cycles_total();
        cop_run(200000);                  /* far more cycles than the S-CPU ran */
        CHECK(interp816_cycles_total() - all0 >= 400000u,
              "coprocessor core did not run through the shared interpreter");
        InterpExecutionShareGet(&b);
        CHECK(b.interp_cycles == a.interp_cycles &&
              b.interp_insns == a.interp_insns,
              "SA-1 work leaked into the S-CPU interpreted counters");
        CHECK(b.sa1_interp_cycles - a.sa1_interp_cycles >= 400000u &&
              b.sa1_interp_insns - a.sa1_interp_insns == 200000u,
              "SA-1 interpreted work not counted under its own name");
        CHECK(a.native_cycles == 1000u && b.native_cycles == 1000u,
              "native cycles clamped or skewed by coprocessor work "
              "(native=%llu, exp 1000)", (unsigned long long)b.native_cycles);
        g_cpu.cycles = 0;
      }

      /* The FastROM mirror of the same PC is the same declaration. */
      const S18Run mirror = s18_run(wait, sizeof wait, 0x808904, 1);
      CHECK(s18_same(&spin, &mirror) && mirror.interpreted == replay.interpreted,
            "declaration through the $80 mirror is not the same");

      /* Lifetime: a declaration lasts across runs until cleared. */
      const S18Run again = s18_run(wait, sizeof wait, S18_KEEP, 1);
      CHECK(s18_same(&spin, &again) && again.interpreted == replay.interpreted,
            "declaration did not outlast its first run");
      interp_bridge_clear_idle_polls();
      const S18Run cleared = s18_run(wait, sizeof wait, S18_KEEP, 1);
      CHECK(s18_same(&spin, &cleared) && cleared.interpreted == spin.interpreted,
            "a cleared declaration still replays");
      int added = 1;
      for (uint32_t i = 0; i < 8; i++)
          added &= interp_bridge_set_idle_poll(0x009000 + i) ? 1 : 0;
      CHECK(added && interp_bridge_set_idle_poll(0x009000) &&
            !interp_bridge_set_idle_poll(0x009100),
            "8 slots, a repeat is accepted, the ninth PC is refused");
      interp_bridge_clear_idle_polls();
      CHECK(interp_bridge_set_idle_poll(0x009100), "clear frees the table");
      interp_bridge_clear_idle_polls();

      /* The step cap comes before the deadline: replay stops where spinning
       * would bail, with the same state, and leaves through the same exit. */
      printf("[S18] step cap before the deadline: replay stops at the cap\n");
      g_s18_span = 200000000;
      { const S18Run s = s18_run(wait, sizeof wait, 0, 1);
        const S18Run d = s18_run(wait, sizeof wait, 0x008904, 1);
        if (!s18_same(&s, &d)) { s18_print("spin", &s); s18_print("replay", &d); }
        CHECK(s18_same(&s, &d) && s.site == INTERP_RESUME_SITE_STEP_CAP &&
              s.master < 1000 + g_s18_span && d.interpreted * 10 < s.interpreted,
              "step cap: site=%d/%d interpreted=%u/%u", s.site, d.site,
              s.interpreted, d.interpreted); }
      g_s18_span = 50000;

      /* An HDMA stall inside the wait. Spinning pays it at the instruction
       * boundary the beam reaches it at, which moves the wait loop's phase
       * against the deadline: the NMI lands on another instruction of the
       * loop. A replay that charged it after the last replayed step would end
       * the loop a step or two off. Each run is also on the refresh grid
       * (every ~1364 clocks), long ones across 100+ points. */
      printf("[S18] HDMA stall and refresh inside the replayed wait: same boundary\n");
      g_test_refresh_lines = 1;
      { static const uint64_t spans[] = {9100, 9101, 9107, 9113, 9119, 30011, 151564};
        static const uint64_t stalls[] = {36, 48};
        int each_replayed = 1;
        for (unsigned k = 0; k < sizeof spans / sizeof *spans; k++)
          for (unsigned q = 0; q < 2; q++) {
            g_s18_span = spans[k];
            g_test_stall_at = 1000 + 9000; g_test_stall_clocks = (uint32_t)stalls[q];
            g_test_refresh_upto = 0; g_test_refresh_stalls = 0;
            const S18Run s = s18_run(wait, sizeof wait, 0, 1);
            g_test_stall_at = 1000 + 9000; g_test_stall_clocks = (uint32_t)stalls[q];
            g_test_refresh_upto = 0; g_test_refresh_stalls = 0;
            const S18Run d = s18_run(wait, sizeof wait, 0x008904, 1);
            if (!s18_same(&s, &d)) { s18_print("spin", &s); s18_print("replay", &d); }
            CHECK(s18_same(&s, &d),
                  "HDMA stall %llu, span %llu: replay differs from spinning",
                  (unsigned long long)stalls[q], (unsigned long long)spans[k]);
            if (spans[k] > 20000 && d.interpreted * 10 >= s.interpreted) each_replayed = 0;
          }
        CHECK(each_replayed, "the long waits were not replayed");
        g_test_stall_at = UINT64_MAX; g_test_stall_clocks = 0; }
      g_test_refresh_lines = 0;
      g_s18_span = 50000;

      /* Negative cases: each must run exactly as if nothing were declared,
       * interpreted step for step. */
      printf("[S18] negative: an IRQ that could fire mid-wait prevents replay\n");
      g_test_snes.vIrqEnabled = true;
      { const S18Run s = s18_run(wait, sizeof wait, 0, 0);
        const S18Run d = s18_run(wait, sizeof wait, 0x008904, 0);
        CHECK(s18_same(&s, &d) && d.interpreted == s.interpreted,
              "V-IRQ armed, I clear: interpreted=%u/%u exp equal",
              s.interpreted, d.interpreted); }
      g_test_snes.vIrqEnabled = false;
      g_test_snes.hIrqEnabled = true;
      { const S18Run s = s18_run(wait, sizeof wait, 0, 0);
        const S18Run d = s18_run(wait, sizeof wait, 0x008904, 0);
        CHECK(s18_same(&s, &d) && d.interpreted == s.interpreted,
              "H-IRQ armed, I clear: interpreted=%u/%u exp equal",
              s.interpreted, d.interpreted);
        /* With I set the armed timer cannot interrupt: replay is allowed. */
        const S18Run si = s18_run(wait, sizeof wait, 0, 1);
        const S18Run di = s18_run(wait, sizeof wait, 0x008904, 1);
        CHECK(s18_same(&si, &di) && di.interpreted * 10 < si.interpreted,
              "H-IRQ armed, I set: exp the same result, replayed"); }
      g_test_snes.hIrqEnabled = false;

      /* I may differ inside a cycle even when its endpoint state repeats.
       * The armed timer asserts after replay would have begun. */
      printf("[S18] IRQ mask changes inside the idle cycle\n");
      { static const uint8_t mask_cycle[] = {
            0xA9,0xFF, 0x85,0x01,          /* LDA #$FF / STA $01 */
            0x78, 0xA5,0x01, 0x58, 0xEA,  /* SEI / poll / CLI / NOP */
            0xD0,0xF9};                   /* BNE $8904 */
        g_test_snes.hIrqEnabled = true;
        g_test_irq_master = 10000;
        g_test_snes.inIrq = false;
        const S18Run s = s18_run(mask_cycle, sizeof mask_cycle, 0, 1);
        g_test_snes.inIrq = false;
        const S18Run d = s18_run(mask_cycle, sizeof mask_cycle, 0x008905, 1);
        if (!s18_same(&s, &d)) { s18_print("spin", &s); s18_print("declared", &d); }
        CHECK(s18_same(&s, &d) && s.site == INTERP_RESUME_SITE_IRQ_PENDING &&
              s.interpreted == d.interpreted && s.master < 51000,
              "changing I skipped IRQ: site=%d/%d master=%llu/%llu", s.site,
              d.site, (unsigned long long)s.master, (unsigned long long)d.master);
        g_test_irq_master = 0;
        g_test_snes.inIrq = false;
        g_test_snes.hIrqEnabled = false; }

      /* A pre-opcode hook that redirects runs no opcode at its PC: inside a
       * declared poll's cycle, that step costs nothing interpreted, and the
       * replay must not charge it a cost some other step left in its slot. */
      printf("[S18] a hook redirect inside the idle cycle\n");
      { static const uint8_t redirect_cycle[] = {
            0xA9,0xFF, 0x85,0x01,          /* LDA #$FF / STA $01 */
            0xA5,0x01, 0xEA, 0xD0,0xFB};   /* LDA $01 / NOP (hooked) / BNE $8904 */
        interp_bridge_set_pre_opcode_hook(0x008906, s18_redirect_past_nop);
        const S18Run s = s18_run(redirect_cycle, sizeof redirect_cycle, 0, 1);
        const S18Run d = s18_run(redirect_cycle, sizeof redirect_cycle, 0x008904, 1);
        interp_bridge_set_pre_opcode_hook(0, NULL);
        if (!s18_same(&s, &d)) { s18_print("spin", &s); s18_print("declared", &d); }
        CHECK(s18_same(&s, &d) && s.site == INTERP_RESUME_SITE_DEADLINE,
              "redirect in the cycle: master=%llu/%llu cycles=%llu/%llu",
              (unsigned long long)s.master, (unsigned long long)d.master,
              (unsigned long long)s.cycles, (unsigned long long)d.cycles); }

      printf("[S18] negative: a pending IRQ ends the run before any replay\n");
      g_test_snes.inIrq = true;
      { const S18Run s = s18_run(wait, sizeof wait, 0, 0);
        const S18Run d = s18_run(wait, sizeof wait, 0x008904, 0);
        CHECK(s18_same(&s, &d) && s.site == INTERP_RESUME_SITE_IRQ_PENDING &&
              s.interpreted == 1 && d.interpreted == 1,
              "pending IRQ: site=%d/%d interpreted=%u/%u", s.site, d.site,
              s.interpreted, d.interpreted); }
      g_test_snes.inIrq = false;

      printf("[S18] negative: a declared poll that reads a device is not exempt\n");
      { static const uint8_t port[] = {0xAD,0x40,0x21,         /* LDA $2140 */
                                       0xD0,0xFB};             /* BNE -5    */
        const S18Run s = s18_run(port, sizeof port, 0, 1);
        const S18Run d = s18_run(port, sizeof port, 0x008900, 1);
        if (!s18_same(&s, &d)) { s18_print("spin", &s); s18_print("declared", &d); }
        CHECK(s18_same(&s, &d) && d.interpreted == s.interpreted &&
              s.interpreted > 1000,
              "APU-port poll: interpreted=%u/%u exp equal", s.interpreted,
              d.interpreted); }

      printf("[S18] negative: a device read elsewhere in the cycle prevents replay\n");
      { static const uint8_t mixed[] = {0xA9,0xFF, 0x85,0x01,   /* LDA #$FF / STA $01 */
                                        0xA5,0x01,              /* LDA $01            */
                                        0x0D,0x11,0x42,         /* ORA $4211 (TIMEUP) */
                                        0xD0,0xF9};             /* BNE -7             */
        const S18Run s = s18_run(mixed, sizeof mixed, 0, 1);
        const S18Run d = s18_run(mixed, sizeof mixed, 0x008904, 1);
        CHECK(s18_same(&s, &d) && d.interpreted == s.interpreted,
              "$4211 in the cycle: interpreted=%u/%u exp equal",
              s.interpreted, d.interpreted); }

      printf("[S18] negative: HDMA into the WRAM port prevents replay\n");
      { static Dma s_dma;
        memset(&s_dma, 0, sizeof s_dma);
        s_dma.channel[3].hdmaActive = true;
        s_dma.channel[3].bAdr = 0x80;           /* $2180 WMDATA */
        g_test_snes.dma = &s_dma;
        const S18Run s = s18_run(wait, sizeof wait, 0, 1);
        const S18Run d = s18_run(wait, sizeof wait, 0x008904, 1);
        CHECK(s18_same(&s, &d) && d.interpreted == s.interpreted,
              "HDMA to $2180: interpreted=%u/%u exp equal", s.interpreted,
              d.interpreted);
        s_dma.channel[3].bAdr = 0x18;           /* $2118 VMDATAL: harmless */
        const S18Run v = s18_run(wait, sizeof wait, 0x008904, 1);
        CHECK(s18_same(&s, &v) && v.interpreted * 10 < s.interpreted,
              "HDMA to VRAM: exp replayed");
        g_test_snes.dma = NULL; }
      interp_bridge_clear_idle_polls();
    }
    /* S19: the quiescent detector's candidates. A loop whose state at a PC
     * alternates (EOR #$01 / BRA) recurs only every second visit, so the most
     * recent visit to that PC never matches; the detector must still find the
     * older entry. Each case pins the step at which it fires on the full
     * 64-entry scan, so any faster lookup has to reproduce it exactly. */
    printf("[S19] quiescent detector: candidates beyond the last same-PC visit\n");
    { static const uint8_t alt[] = {0x49,0x01, 0x80,0xFC};      /* EOR #$01 / BRA -4 */
      uint8_t alt_long[2 + 29 + 2];                             /* EOR, 29 NOPs, BRA */
      alt_long[0] = 0x49; alt_long[1] = 0x01;
      memset(alt_long + 2, 0xEA, 29);
      alt_long[31] = 0x80; alt_long[32] = (uint8_t)(0x100 - 33);
      static const uint8_t cyc4[] = {0x1A, 0x29,0x03, 0x80,0xFB};  /* INC A / AND #3 / BRA */
      static const uint8_t wait[] = {0xAF,0x00,0x20,0x7E, 0xF0,0xFA}; /* LDA $7E2000 / BEQ */
      static const uint8_t count[] = {0xE8, 0x80,0xFD};         /* INX / BRA (16-bit X) */
      struct { const char *what; const uint8_t *code; int len, x16, quiescent;
               unsigned expect; } cases[] = {
        {"EOR #$01 / BRA alternates A", alt, (int)sizeof alt, 0, 1, 68u},
        {"alternating over 31 PCs", alt_long, (int)sizeof alt_long, 0, 1, 125u},
        {"A cycles through four values", cyc4, (int)sizeof cyc4, 0, 1, 73u},
        {"stable WRAM wait", wait, (int)sizeof wait, 0, 1, 66u},
        {"counting loop is never stable", count, (int)sizeof count, 1, 0, 22223u},
      };
      for (unsigned k = 0; k < sizeof cases / sizeof cases[0]; k++) {
        const S19Run r = s19_run(cases[k].code, cases[k].len, cases[k].x16);
        printf("    %s: rc=%d site=%d steps=%u resume=$%06X\n", cases[k].what,
               r.rc, r.site, r.steps, (unsigned)r.resume);
        CHECK(r.site == (cases[k].quiescent ? INTERP_RESUME_SITE_QUIESCENT
                                            : INTERP_RESUME_SITE_DEADLINE),
              "%s: site=%d", cases[k].what, r.site);
        CHECK(r.steps == cases[k].expect, "%s: fired after %u steps, exp %u",
              cases[k].what, r.steps, cases[k].expect);
      }
    }
    /* S20: refresh tax owed at the compiled -> interpreted handover. Generated
     * code settles the tax per block (WatchdogCheck) and the interpreter after
     * each opcode, so clocks a compiled body charged after its last block
     * entry are still owed when it bounces into the interpreter. The first
     * interpreted step must settle them before it samples the deadline and
     * IRQs; otherwise that step runs 40 master clocks per owed line early.
     * With nothing owed the handover must stay as it was. */
    printf("[S20] refresh tax owed at the compiled -> interpreted handover\n");
    { static const uint8_t code[] = {0x1A, 0x1A, 0x80,0xFC};   /* INC A / INC A / BRA -4 */
      struct { const char *what; uint64_t owed; uint16_t a; uint32_t resume; } cases[] = {
        {"nothing owed: the first opcode runs, then the deadline", 0, 1, 0x008B01u},
        {"one line owed: settled before the first opcode runs",   40, 0, 0x008B00u},
      };
      for (unsigned k = 0; k < sizeof cases / sizeof cases[0]; k++) {
        memset(RAM, 0, MEMSZ); init_cpu();
        g_c.emulation = 0; cpu_mirrors_to_p(&g_c);
        load(0x8B00, code, sizeof code);
        interp_bridge_reset_dynamic_cache();
        g_c.master_cycles = 1000;
        interp_bridge_set_master_deadline(1001);
        g_refresh_owed = cases[k].owed;
        const uint64_t ev0 = interp_bridge_resume_total();
        const int rc = interp_bridge_run_until_quiescent(&g_c, 0x008B00);
        interp_bridge_set_master_deadline(0);
        g_refresh_owed = 0;
        int site = -1;
        { InterpResumeEvent e;
          const uint64_t n = interp_bridge_resume_total();
          if (n > ev0 && interp_bridge_resume_get(n - 1, &e)) site = e.site; }
        const uint32_t resume = interp_bridge_lle_resume_pc();
        printf("    %s: rc=%d site=%d master=%llu A=%04X resume=$%06X\n",
               cases[k].what, rc, site, (unsigned long long)g_c.master_cycles,
               g_c.A, (unsigned)resume);
        CHECK(site == INTERP_RESUME_SITE_DEADLINE, "%s: site=%d", cases[k].what, site);
        CHECK(g_c.A == cases[k].a, "%s: A=%04X exp %04X", cases[k].what, g_c.A, cases[k].a);
        CHECK(resume == cases[k].resume, "%s: resume=$%06X exp $%06X",
              cases[k].what, (unsigned)resume, (unsigned)cases[k].resume);
        CHECK(g_c.master_cycles >= 1000 + cases[k].owed, "%s: tax not settled", cases[k].what);
      }
    }
    /* S11b: an internal computed return still owns the enclosing guest frame.
     * A small far-return trampoline must not skip its local suffix and RTS. */
    { memset(RAM, 0, MEMSZ); init_cpu();
      g_c.emulation = 0; g_c.m_flag = 0; g_c.x_flag = 0;
      cpu_mirrors_to_p(&g_c);
      const uint8_t trampoline[] = {0x6B};  /* RTL into the local suffix */
      const uint8_t suffix[] = {0xA9,0x34,0x12,0x18,0x60};
      load(0x008159, trampoline, sizeof trampoline);
      load(0x039008, suffix, sizeof suffix);
      /* S after the innermost RTS: RTL frame followed by enclosing JSR. */
      g_c.S = 0x01F4;
      RAM[0x1F5]=0x07; RAM[0x1F6]=0x90; RAM[0x1F7]=0x03;
      RAM[0x1F8]=0x52; RAM[0x1F9]=0xC0;
      model_popped_routine_frame(0x01F7, 2);
      RecompReturn r = interp_tier_dispatch_popped_return(
          &g_c, 0x008159, 0x00F9E4, 0x01F9);
      printf("S11b computed return executes enclosing suffix before host return\n");
      CHECK(r == RECOMP_RETURN_NORMAL, "r=%d exp NORMAL", (int)r);
      CHECK(g_c.A == 0x1234, "A=%04X exp 1234 (suffix executed)", g_c.A);
      CHECK(g_c.S == 0x01F9, "S=%04X exp 01F9 (enclosing frame consumed)", g_c.S);
      CHECK(g_c.PB == 0x03 && !g_c._flag_C,
            "PB=%02X C=%d exp 03/0", g_c.PB, g_c._flag_C); }

    /* S11c-e: the boundary is the routine's own entry S, not the computed
     * return's width. Each routine's final return is followed by a canary
     * (LDA #$5555 and a return) that must not run. */
    { static const struct {
        const char *what;
        uint16_t entry_s; uint8_t hrv;     /* routine's frame record */
        uint16_t miss_restore;             /* entry S + computed RTS/RTL width */
        uint32_t target;                   /* popped computed-return target */
        uint8_t frame[3]; unsigned frame_len; /* routine's own return frame */
        uint8_t last;                      /* routine's final return opcode */
        uint32_t canary;                   /* where that return lands */
        uint16_t exp_s; uint8_t exp_pb;
      } cases[] = {
        /* H1: JSR-entered routine jumps through RTL; its final return is RTS. */
        {"S11c JSR-entered routine, computed RTL, final RTS",
         0x01F7, 2, 0x01FA, 0x039008, {0x52,0xC0,0x00}, 2, 0x60, 0x03C053, 0x01F9, 0x03},
        {"S11d JSL-entered routine, computed RTS, final RTL",
         0x01F6, 3, 0x01F8, 0x049010, {0x00,0xA0,0x04}, 3, 0x6B, 0x04A001, 0x01F9, 0x04},
        {"S11e JSL-entered routine, computed RTL, final RTL",
         0x01F6, 3, 0x01F9, 0x059000, {0x00,0xA0,0x04}, 3, 0x6B, 0x04A001, 0x01F9, 0x04},
      };
      for (unsigned k = 0; k < sizeof cases / sizeof cases[0]; ++k) {
        memset(RAM, 0, MEMSZ); init_cpu();
        g_c.emulation = 0; g_c.m_flag = 0; g_c.x_flag = 0;
        cpu_mirrors_to_p(&g_c);
        const uint8_t body[] = {0xA9,0x34,0x12,0x18,cases[k].last};
        /* Canary: LDA #$5555 then a return that leaves S above the frame. */
        const uint8_t canary[] = {0xA9,0x55,0x55,0x6B};
        load(cases[k].target, body, sizeof body);
        load(cases[k].canary, canary, sizeof canary);
        g_c.S = cases[k].entry_s;          /* the computed return popped to entry */
        for (unsigned i = 0; i < cases[k].frame_len; ++i)
          RAM[(uint16_t)(cases[k].entry_s + 1u + i)] = cases[k].frame[i];
        const uint16_t above = (uint16_t)(cases[k].entry_s + 1u + cases[k].frame_len);
        RAM[above] = 0x00; RAM[(uint16_t)(above + 1u)] = 0x90; RAM[(uint16_t)(above + 2u)] = 0x06;
        model_popped_routine_frame(cases[k].entry_s, cases[k].hrv);
        RecompReturn r = interp_tier_dispatch_popped_return(
            &g_c, cases[k].target, 0x039810, cases[k].miss_restore);
        printf("%s\n", cases[k].what);
        CHECK(r == RECOMP_RETURN_NORMAL, "%s: r=%d exp NORMAL", cases[k].what, (int)r);
        CHECK(g_c.A == 0x1234, "%s: A=%04X exp 1234 (canary not run)", cases[k].what, g_c.A);
        CHECK(g_c.S == cases[k].exp_s, "%s: S=%04X exp %04X (exit at the routine's return)",
              cases[k].what, g_c.S, cases[k].exp_s);
        CHECK(g_c.PB == cases[k].exp_pb, "%s: PB=%02X exp %02X",
              cases[k].what, g_c.PB, cases[k].exp_pb);
      }
    }

    /* S21: an RTL trampoline in a compiled routine entered by JSR: PHK;
     * PEA cont-1; PEA rtl-1; JML callee. The callee's RTS pops the inner
     * frame, which is deeper than the routine's entry S, and lands on an RTL
     * that pops the outer frame back into the routine. The generated RTS
     * hands that continuation to interp_tier_dispatch_tail with the routine's
     * entry S: the routine's rest must run up to its own RTS, not stop at the
     * RTL and leave the hand-pushed bytes' place in the caller's frame. */
    { memset(RAM, 0, MEMSZ); init_cpu();
      g_c.emulation = 0; cpu_mirrors_to_p(&g_c);
      uint8_t cont[] = {0xA9,0x5A, 0x60};    /* LDA #$5A ; RTS */
      uint8_t rtl[]  = {0x6B};               /* RTL */
      load(0x8505, cont, sizeof cont);
      load(0x8601, rtl, sizeof rtl);
      cpu_push_jsr_return_frame(&g_c);       /* routine's own frame */
      const uint16 entry_s = g_c.S;          /* $01FD */
      cpu_write8(&g_c, 0, g_c.S--, 0x00);    /* PHK */
      cpu_write8(&g_c, 0, g_c.S--, 0x85);    /* PEA $8504 */
      cpu_write8(&g_c, 0, g_c.S--, 0x04);
      cpu_write8(&g_c, 0, g_c.S--, 0x86);    /* PEA $8600 */
      cpu_write8(&g_c, 0, g_c.S--, 0x00);
      g_c.S = (uint16)(g_c.S + 2);           /* callee's RTS pops $8600 */
      RecompReturn r = interp_tier_dispatch_tail(
          &g_c, 0x008601, 0x0084FF, entry_s, 2);
      printf("S21 RTL trampoline continuation runs to the routine's RTS\n");
      CHECK(r == RECOMP_RETURN_NORMAL, "r=%d exp NORMAL", (int)r);
      CHECK((g_c.A & 0xFF) == 0x5A, "A.lo=%02X exp 5A (continuation skipped)",
            g_c.A & 0xFF);
      CHECK(g_c.S == 0x01FF, "S=%04X exp 01FF (routine's frame popped)", g_c.S); }
    /* S31: where an interpreted $420B write sits in the bus cycles: the end
     * of its write cycle from the instruction's start, the cycle after it and
     * the cycle the DMA preempts (the next instruction's operand fetch, or an
     * internal cycle after a one-byte opcode). */
    { static const struct { const char *what; uint32_t pc; uint8_t memsel, m; uint8_t code[8]; int len;
                            uint32_t write_end, next, preempted; } cases[] = {
        /* STY $420B ; SEP #$20 ; RTS -- slow ROM: 8+8+8 then the 6-clock write */
        { "slow ROM, operand next", 0x008000, 0, 1, {0x8C,0x0B,0x42, 0xE2,0x20, 0x60}, 6, 30, 8, 8 },
        /* STA $420B ; RTS -- RTS's second cycle is internal */
        { "slow ROM, one-byte next", 0x008000, 0, 1, {0x8D,0x0B,0x42, 0x60}, 4, 30, 8, 6 },
        /* STA $420B ; LDA #$01 ; RTS -- fast ROM ($80:8000, MEMSEL set) */
        { "fast ROM, operand next", 0x808000, 1, 1, {0x8D,0x0B,0x42, 0xA9,0x01, 0x60}, 6, 24, 6, 6 },
        /* STA $420B,X ; NOP ; RTS -- the index cycle comes before the write */
        { "slow ROM, indexed store", 0x008000, 0, 1, {0x9D,0x0B,0x42, 0xEA, 0x60}, 5, 36, 8, 6 },
        /* STA $420B (16-bit) ; LDA #$0001 ; RTS -- the $420C byte follows */
        { "slow ROM, word store", 0x008000, 0, 0, {0x8D,0x0B,0x42, 0xA9,0x01,0x00, 0x60}, 7, 30, 6, 8 },
      };
      printf("S31 DMA edge of an interpreted $420B write\n");
      for (unsigned k = 0; k < sizeof cases / sizeof *cases; k++) {
          memset(RAM, 0, MEMSZ); init_cpu(); g_aot_called = 0;
          g_c.emulation = 0; g_c.m_flag = cases[k].m; g_c.x_flag = 1; cpu_mirrors_to_p(&g_c);
          g_memsel = cases[k].memsel;
          load(cases[k].pc, cases[k].code, cases[k].len);
          cpu_push_jsr_return_frame(&g_c);
          g_dma_edge_ok = -1; memset(&g_dma_edge, 0, sizeof g_dma_edge);
          (void)interp_bridge_run(&g_c, cases[k].pc);
          CHECK(g_dma_edge_ok == 1 && g_dma_edge.write_end == cases[k].write_end &&
                g_dma_edge.next == cases[k].next && g_dma_edge.preempted == cases[k].preempted,
                "%s: ok=%d edge=%u/%u/%u exp %u/%u/%u", cases[k].what, g_dma_edge_ok,
                g_dma_edge.write_end, g_dma_edge.next, g_dma_edge.preempted,
                cases[k].write_end, cases[k].next, cases[k].preempted);
      }
      g_memsel = 0; }

    /* S32: where a line's HDMA request inside an interpreted instruction
     * takes the bus. STZ $7F48,X from slow ROM is fetch, two operand fetches,
     * an index cycle and the write (8 8 8 6 8): requests are seen at the
     * checks 4 clocks before and at a read's end and at the end of other
     * cycles; the next cycle runs whole and the HDMA starts at its end, before
     * the cycle after it (DEX, a one-byte opcode: its second cycle is
     * internal). A refresh point stalls 40 clocks at the check that reaches it. */
    { static const struct { uint64_t refresh; uint64_t at; bool ok; uint64_t start; uint32_t cc; } cases[] = {
        { UINT64_MAX,  5, true, 16, 8 },   /* seen at the fetch's end: the lo fetch runs */
        { UINT64_MAX, 26, true, 38, 8 },   /* seen at the index cycle's end: the write runs */
        { UINT64_MAX, 33, true, 46, 6 },   /* seen at the write's end: DEX's fetch runs */
        { UINT64_MAX, 39, false, 0, 0 },   /* after the instruction */
        { 10,         26, true, 64, 6 },   /* refresh at the lo fetch's check: all later +40 */
      };
      printf("S32 HDMA edge inside an interpreted instruction\n");
      g_snes_hdma_edge_hook = NULL;
      for (unsigned k = 0; k < sizeof cases / sizeof *cases; k++) {
          memset(RAM, 0, MEMSZ); init_cpu(); g_aot_called = 0;
          g_c.emulation = 0; g_c.m_flag = 1; g_c.x_flag = 1; g_c.X = 1; cpu_mirrors_to_p(&g_c);
          static const uint8_t code[] = {0x9E,0x48,0x7F, 0xCA, 0x60};
          load(0x8000, code, sizeof code);
          cpu_push_jsr_return_frame(&g_c);
          const uint64_t base = 1000;
          g_c.master_cycles = base;
          g_test_refresh_point = cases[k].refresh == UINT64_MAX ? UINT64_MAX : base + cases[k].refresh;
          g_hdma_probe_n = 1; g_hdma_probe_at[0] = base + cases[k].at;
          g_hdma_probe_ok[0] = !cases[k].ok;
          (void)interp_bridge_run(&g_c, 0x008000);
          g_test_refresh_point = UINT64_MAX;
          CHECK(g_hdma_probe_n == 0 && g_hdma_probe_ok[0] == cases[k].ok &&
                (!cases[k].ok || (g_hdma_probe_start[0] == base + cases[k].start &&
                                  g_hdma_probe_cc[0] == cases[k].cc)),
                "request +%llu (refresh %s): ok=%d start=+%llu cc=%u exp %d +%llu %u",
                (unsigned long long)cases[k].at, cases[k].refresh == UINT64_MAX ? "none" : "+10",
                g_hdma_probe_ok[0], (unsigned long long)(g_hdma_probe_start[0] - base),
                g_hdma_probe_cc[0], cases[k].ok, (unsigned long long)cases[k].start, cases[k].cc);
      }
      g_hdma_probe_n = -1; }

    /* S33: a line's HDMA inside a compiled (region-paced) instruction takes
     * the bus where it would inside the same instruction interpreted. The
     * fake body does what generated code does: cpu_aot_insn_begin, the
     * instruction's work (here: the registers it leaves, S1/m1/x1/e1) and
     * clocks, then the next instruction's boundary, whose beam walk asks for
     * the placement. Each instruction is run both ways for every request
     * clock across it; the compiled run charges the clocks the interpreted
     * run reached its first sync with (with a refresh stall). A charge that
     * does not match the instruction's cycles is not placed. */
    { static const struct {
          const char *what; uint32_t pc; uint8_t memsel, e, m, x;
          uint16_t X, Y, D, S; uint8_t z; uint8_t code[8]; int len;
          uint32_t data_at; uint8_t data[3]; int dlen;
          uint16_t S1; uint8_t e1, m1, x1;  /* what the instruction leaves */
      } progs[] = {
        { "STZ abs,X", 0x008000, 0, 0, 1, 1, 1, 0, 0, 0x01FD, 0, {0x9E,0x48,0x7F, 0xCA, 0x60}, 5, 0, {0}, 0, 0x01FD, 0, 1, 1 },
        { "LDA (dp),Y crossing", 0x008000, 0, 0, 1, 1, 0, 1, 0, 0x01FD, 0, {0xB1,0x10, 0xEA, 0x60}, 4, 0x10, {0xFF,0x80}, 2, 0x01FD, 0, 1, 1 },
        { "LDA dp, D low byte set", 0x008000, 0, 0, 0, 1, 0, 0, 0x0001, 0x01FD, 0, {0xA5,0x12, 0x60}, 3, 0, {0}, 0, 0x01FD, 0, 0, 1 },
        { "PHA 16-bit", 0x008000, 0, 0, 0, 1, 0, 0, 0, 0x01FD, 0, {0x48, 0x68, 0x60}, 3, 0, {0}, 0, 0x01FB, 0, 0, 1 },
        { "REP #$30", 0x008000, 0, 0, 1, 1, 0, 0, 0, 0x01FD, 0, {0xC2,0x30, 0xE2,0x30, 0x60}, 5, 0, {0}, 0, 0x01FD, 0, 0, 0 },
        { "SEP #$30", 0x008000, 0, 0, 0, 0, 0, 0, 0, 0x01FD, 0, {0xE2,0x30, 0x60}, 3, 0, {0}, 0, 0x01FD, 0, 1, 1 },
        { "BNE taken", 0x008000, 0, 0, 1, 1, 0, 0, 0, 0x01FD, 0, {0xD0,0x01, 0xEA, 0x60}, 4, 0, {0}, 0, 0x01FD, 0, 1, 1 },
        { "JSR abs", 0x008000, 0, 0, 1, 1, 0, 0, 0, 0x01FD, 0, {0x20,0x04,0x80, 0x60, 0x60}, 5, 0, {0}, 0, 0x01FB, 0, 1, 1 },
        { "RTS", 0x008000, 0, 0, 1, 1, 0, 0, 0, 0x01FB, 0, {0x60, 0xEA, 0x60}, 3, 0x01FC, {0x00,0x80}, 2, 0x01FD, 0, 1, 1 },
        { "PLP to 8-bit", 0x008000, 0, 0, 0, 0, 0, 0, 0, 0x01FC, 0, {0x28, 0xEA, 0x60}, 3, 0x01FD, {0x30}, 1, 0x01FD, 0, 1, 1 },
        { "XCE to native", 0x008000, 0, 1, 1, 1, 0, 0, 0, 0x01FD, 0, {0xFB, 0x60}, 2, 0, {0}, 0, 0x01FD, 0, 1, 1 },
        { "LDA abs,X fast ROM", 0x808000, 1, 0, 1, 0, 0x00FF, 0, 0, 0x01FD, 0, {0xBD,0x01,0x80, 0x60}, 4, 0, {0}, 0, 0x01FD, 0, 1, 0 },
        { "INC dp emulation", 0x008000, 0, 1, 1, 1, 0, 0, 0, 0x01FD, 0, {0xE6,0x20, 0x60}, 3, 0, {0}, 0, 0x01FD, 1, 1, 1 },
        { "PHA emulation, page wrap", 0x008000, 0, 1, 1, 1, 0, 0, 0, 0x0100, 0, {0x48, 0x60}, 2, 0, {0}, 0, 0x01FF, 1, 1, 1 },
        /* a long,X store into each class of bank (the access speed differs: Game Pak RAM $70-$7D, $40-$6F, WRAM, FastROM $C0+) */
        { "STA long,X to $70", 0x03B8AB, 0, 0, 1, 1, 6, 0, 0, 0x01FD, 0, {0x9F,0x2C,0x1A,0x70, 0xE8, 0x60}, 6, 0, {0}, 0, 0x01FD, 0, 1, 1 },
        { "STA long,X to $40", 0x008000, 0, 0, 1, 1, 6, 0, 0, 0x01FD, 0, {0x9F,0x2C,0x1A,0x40, 0xE8, 0x60}, 6, 0, {0}, 0, 0x01FD, 0, 1, 1 },
        { "STA long,X to $7E", 0x008000, 0, 0, 1, 1, 6, 0, 0, 0x01FD, 0, {0x9F,0x2C,0x1A,0x7E, 0xE8, 0x60}, 6, 0, {0}, 0, 0x01FD, 0, 1, 1 },
        { "STA long,X to $C0 slow", 0x808000, 0, 0, 1, 1, 6, 0, 0, 0x01FD, 0, {0x9F,0x2C,0x1A,0xC0, 0xE8, 0x60}, 6, 0, {0}, 0, 0x01FD, 0, 1, 1 },
        { "STA long,X to $C0 fast", 0x808000, 1, 0, 1, 1, 6, 0, 0, 0x01FD, 0, {0x9F,0x2C,0x1A,0xC0, 0xE8, 0x60}, 6, 0, {0}, 0, 0x01FD, 0, 1, 1 },
        { "STA long,X 16-bit to $71", 0x03B8AB, 0, 0, 0, 1, 6, 0, 0, 0x01FD, 0, {0x9F,0x2C,0x1A,0x71, 0xE8, 0x60}, 6, 0, {0}, 0, 0x01FD, 0, 0, 1 },
      };
      static const uint64_t refresh_at[] = {UINT64_MAX, 10};
      printf("S33 HDMA edge inside a compiled instruction agrees with the interpreter\n");
      uint8_t *const saved_ram = g_test_snes.ram;
      g_test_snes.ram = RAM;  /* the bridge peeks pointers in low WRAM */
      /* Pass 1 runs the same programs on a Super FX board, where cart_getRomPtr (as in the product) knows no ROM
       * pointer, so the bridge finds an instruction's bytes through its own mapping of the cart's ROM image. */
      static uint8_t sfx_rom[0x400000];
      const Cart saved_cart_s33 = g_test_cart;
      for (unsigned pass = 0; pass < 2; pass++)
      for (unsigned p = 0; p < sizeof progs / sizeof *progs; p++)
      for (unsigned r = 0; r < 2; r++) {
          unsigned compared = 0, placed = 0, mismatched = 0;
          if (pass) {
              g_test_cart.type = CART_SUPERFX; g_test_cart.rom = sfx_rom; g_test_cart.romSize = sizeof sfx_rom;
          } else g_test_cart = saved_cart_s33;
          for (uint64_t at = 1; at < 80; at++) {
              const uint64_t base = 1000;
              bool ok[2]; uint64_t start[2]; uint32_t cc[2]; uint64_t end = 0;
              for (int compiled = 0; compiled < 2; compiled++) {
                  memset(RAM, 0, MEMSZ); init_cpu(); g_aot_called = 0;
                  g_c.emulation = progs[p].e; g_c.m_flag = progs[p].m; g_c.x_flag = progs[p].x;
                  g_c.X = progs[p].X; g_c.Y = progs[p].Y; g_c.D = progs[p].D;
                  g_c._flag_Z = progs[p].z; cpu_mirrors_to_p(&g_c);
                  g_memsel = progs[p].memsel;
                  load(progs[p].pc, progs[p].code, progs[p].len);
                  if (pass) {   /* the same bytes where the Super FX map puts them: LoROM below $40, linear above */
                      const uint8_t b = (progs[p].pc >> 16) & 0x7f;
                      const uint32_t off = b < 0x40 ? ((uint32_t)b << 15) | (progs[p].pc & 0x7fff)
                                                    : ((uint32_t)(b - 0x40) << 16) | (progs[p].pc & 0xffff);
                      memset(sfx_rom, 0, sizeof sfx_rom);
                      memcpy(sfx_rom + off, progs[p].code, progs[p].len);
                  }
                  if (progs[p].dlen) load(progs[p].data_at, progs[p].data, progs[p].dlen);
                  cpu_push_jsr_return_frame(&g_c);
                  g_c.S = progs[p].S;
                  g_c.master_cycles = base;
                  g_test_refresh_point = refresh_at[r] == UINT64_MAX ? UINT64_MAX : base + refresh_at[r];
                  g_hdma_probe_n = 1; g_hdma_probe_at[0] = base + at;
                  g_hdma_probe_ok[0] = false; g_hdma_probe_start[0] = 0; g_hdma_probe_cc[0] = 0;
                  if (!compiled) {
                      (void)interp_bridge_run(&g_c, progs[p].pc);
                      end = g_hdma_probe_clock;
                  } else {
                      g_c.PB = (uint8)(progs[p].pc >> 16);
                      cpu_aot_insn_begin(&g_c, progs[p].pc & 0xFFFF);
                      g_c.S = progs[p].S1; g_c.emulation = progs[p].e1;
                      g_c.m_flag = progs[p].m1; g_c.x_flag = progs[p].x1; cpu_mirrors_to_p(&g_c);
                      g_c.master_cycles = end;           /* the instruction's charge */
                      g_test_stall_at = end;             /* the boundary walks the beam */
                      cpu_aot_instruction_boundary(&g_c);
                      g_test_stall_at = UINT64_MAX;
                  }
                  g_test_refresh_point = UINT64_MAX;
                  ok[compiled] = g_hdma_probe_n == 0 && g_hdma_probe_ok[0];
                  start[compiled] = g_hdma_probe_start[0]; cc[compiled] = g_hdma_probe_cc[0];
              }
              compared++;
              if (ok[0]) placed++;
              if (ok[0] != ok[1] || (ok[0] && (start[0] != start[1] || cc[0] != cc[1]))) {
                  if (!mismatched++)
                      CHECK(0, "%s (refresh %s) request +%llu: interpreted ok=%d +%llu/%u, compiled ok=%d +%llu/%u",
                            progs[p].what, r ? "+10" : "none", (unsigned long long)at,
                            ok[0], (unsigned long long)(start[0] - base), cc[0],
                            ok[1], (unsigned long long)(start[1] - base), cc[1]);
              }
          }
          CHECK(!mismatched && placed > 2, "%s (%s, refresh %s): %u/%u requests placed alike, %u placed",
                progs[p].what, pass ? "Super FX board" : "plain board", r ? "+10" : "none",
                compared - mismatched, compared, placed);
      }
      g_test_cart = saved_cart_s33;
      /* A compiled charge the instruction's cycles do not account for (here
       * two clocks more than STZ abs,X's 38) keeps the fixed charge. */
      { memset(RAM, 0, MEMSZ); init_cpu();
        g_c.emulation = 0; g_c.m_flag = 1; g_c.x_flag = 1; g_c.X = 1; cpu_mirrors_to_p(&g_c);
        static const uint8_t code[] = {0x9E,0x48,0x7F, 0xCA, 0x60};
        load(0x8000, code, sizeof code);
        g_c.master_cycles = 1000;
        cpu_aot_insn_begin(&g_c, 0x8000);
        g_c.master_cycles = 1000 + 40;
        g_hdma_probe_n = 1; g_hdma_probe_at[0] = 1000 + 26; g_hdma_probe_ok[0] = true;
        g_test_stall_at = g_c.master_cycles;
        cpu_aot_instruction_boundary(&g_c);
        g_test_stall_at = UINT64_MAX;
        CHECK(g_hdma_probe_n == 0 && !g_hdma_probe_ok[0], "mismatched charge: ok=%d exp 0", g_hdma_probe_ok[0]);
        /* The same charge as the cycles: placed (seen at the index cycle). */
        g_c.master_cycles = 1000;
        cpu_aot_insn_begin(&g_c, 0x8000);
        g_c.master_cycles = 1000 + 38;
        g_hdma_probe_n = 1; g_hdma_probe_ok[0] = false;
        g_test_stall_at = g_c.master_cycles;
        cpu_aot_instruction_boundary(&g_c);
        g_test_stall_at = UINT64_MAX;
        CHECK(g_hdma_probe_ok[0] && g_hdma_probe_start[0] == 1000 + 38 && g_hdma_probe_cc[0] == 8,
              "matching charge: ok=%d start=+%llu cc=%u exp 1 +38 8", g_hdma_probe_ok[0],
              (unsigned long long)(g_hdma_probe_start[0] - 1000), g_hdma_probe_cc[0]); }
      g_test_snes.ram = saved_ram;
      g_memsel = 0;
      g_hdma_probe_n = -1; }

    printf("\n==== interp_bridge Phase-1: %d/%d checks passed ====\n", g_check - g_fail, g_check);
    if (g_fail) { printf("RESULT: FAIL (%d)\n", g_fail); return 1; }
    tier2_capture_close();
    remove(journal);
    printf("RESULT: PASS\n");
    return 0;
}
