/*
 * interp_bridge — the interp816 <-> AOT bridge (interpreter-fallback tier).
 *
 * Entered at a trap site (Phase 1b: dispatch_oob / bank-miss; the spike uses
 * a synthetic site) with a known guest PC and the live CpuState. Runs the
 * LakeSnes-derived interpreter (interp816) over guest code, SHARING the
 * caller's register state and memory:
 *   - memory goes through the AOT cpu_read8 / cpu_write8 HLE bus (one map);
 *   - register/flag state is synced CpuState <-> Interp816 at every crossing.
 *
 * When the interpreted code calls (JSR/JSL) into a guest address that has a
 * compiled body (a g_dispatch_table entry for the current (m,x)), the call is
 * BOUNCED through cpu_dispatch_pc so compiled code keeps running compiled;
 * the interpreter resumes at the return address. Honors the Option-1 cpu->S
 * return-frame model (see cpu_state.h / docs/MULTI_TIER.md).
 *
 * The bridge exits when the interpreted routine returns past its entry stack
 * depth (an RTS/RTL that leaves cpu->S above the value at entry). The caller
 * must have a return frame (or sentinel) on cpu->S so that final RTS has
 * something to pop — exactly as the Option-1 model already arranges for
 * dispatched entries.
 *
 * Anti-RECURSION_BUG contract (docs/MULTI_TIER.md §6): re-entry is bounded by
 * guest call depth (bounces RETURN, never stack a permanent interp context),
 * exit asserts a balanced stack, and there is no host recursion unmatched by
 * a guest return.
 */
#ifndef INTERP_BRIDGE_H
#define INTERP_BRIDGE_H

#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>
/* Dump the last n entries of the always-on global interp step ring
 * (pc/op/sp/frame per interpreted opcode) to `out` (NULL = stderr). */
void interp_bridge_dump_recent_steps(int n, FILE *out);

/* ── Always-on interpreter control-flow edge ring ───────────────────────
 * One record per control transfer the interpreter takes. A transfer that
 * repeats one of the last few records folds into that record's count, so a
 * spin costs a handful of records however long it runs and the path that
 * reached it stays readable afterwards. An arrival at a PC is an edge whose
 * to_pc24 is that PC: query the ring instead of arming a catch. */
enum {
    INTERP_EDGE_BRANCH = 1,  /* taken Bcc / BRA / BRL                     */
    INTERP_EDGE_JUMP,        /* JMP / JML                                 */
    INTERP_EDGE_CALL,        /* JSR / JSL executed by the interpreter     */
    INTERP_EDGE_RETURN,      /* RTS / RTL / RTI                           */
    INTERP_EDGE_VECTOR,      /* BRK / COP took its vector                 */
    INTERP_EDGE_EXTERNAL,    /* PC moved by something other than the last
                                opcode: interrupt delivery, a yield resume,
                                an unwind landing                          */
    INTERP_EDGE_AOT_CALL,    /* call bounced to a compiled body           */
    INTERP_EDGE_ENTRY,       /* compiled code / host entered the bridge   */
    INTERP_EDGE_KIND_COUNT
};
typedef struct InterpEdge {
    uint32_t from_pc24;   /* last instruction before the transfer (0: ENTRY) */
    uint32_t to_pc24;
    int32_t  first_frame;
    int32_t  last_frame;
    uint32_t count;       /* times taken while folded into this record */
    uint16_t sp;          /* guest S on arrival (first time) */
    uint8_t  kind;        /* INTERP_EDGE_* */
    uint8_t  op;          /* opcode at from_pc24 */
} InterpEdge;
uint64_t interp_bridge_edge_total(void);     /* records ever appended */
int interp_bridge_edge_capacity(void);
/* Copy record `seq` (0 = oldest ever appended); 0 if evicted / not yet. */
int interp_bridge_edge_get(uint64_t seq, InterpEdge *out);
const char *interp_bridge_edge_kind_name(int kind);
void interp_bridge_dump_recent_edges(int n, FILE *out);

/* ── Always-on LLE resume-PC ring ───────────────────────────────────────
 * Every write of the scheduler resume PC and of the pending yield-unwind PC,
 * old -> new, with the named site that made it. */
enum {
    INTERP_RESUME_SITE_IRQ_PENDING,     /* auto-quiescent: IRQ line pending   */
    INTERP_RESUME_SITE_DEADLINE,        /* auto-quiescent: master deadline    */
    INTERP_RESUME_SITE_D9_IRQ,          /* $C0:84B2 wait specialization       */
    INTERP_RESUME_SITE_D9_DEADLINE,
    INTERP_RESUME_SITE_QUIESCENT,       /* stable CPU/memory state cycle      */
    INTERP_RESUME_SITE_STABLE_POLL,     /* stable-state poll (interrupt wait) */
    INTERP_RESUME_SITE_JOYPAD_WAIT,     /* auto-joypad $4212 wait             */
    INTERP_RESUME_SITE_NESTED_HANDOFF,  /* nested frame on scheduler's wait   */
    INTERP_RESUME_SITE_YIELD_FLAG,      /* scheduler yield flag matched       */
    INTERP_RESUME_SITE_WAI,
    INTERP_RESUME_SITE_DEADLINE_UNWIND, /* scheduler publishes deadline unwind */
    INTERP_RESUME_SITE_YIELD_UNWIND,    /* bounce owner consumes yield unwind */
    INTERP_RESUME_SITE_YIELD_PRIMITIVE, /* compiled yield primitive's sentinel */
    INTERP_RESUME_SITE_STEP_CAP,        /* step-cap bail                      */
    INTERP_RESUME_SITE_EXTERNAL,        /* interp_bridge_set_lle_resume_pc    */
    INTERP_RESUME_SITE_ROLLBACK,        /* rollback state load                */
    INTERP_RESUME_SITE_COUNT
};
enum {
    INTERP_RESUME_KIND_SET,             /* s_lle_resume_pc24 written          */
    INTERP_RESUME_KIND_UNWIND_ARM,      /* unwind armed for an outer frame    */
    INTERP_RESUME_KIND_UNWIND_CONSUME,  /* unwind landed: interp resumes there */
    INTERP_RESUME_KIND_RESTORE,         /* rollback restored the resume PC    */
};
typedef struct InterpResumeEvent {
    uint32_t old_pc24;
    uint32_t new_pc24;
    int32_t  frame;
    uint16_t sp;
    uint8_t  site;          /* INTERP_RESUME_SITE_* */
    uint8_t  kind;          /* INTERP_RESUME_KIND_* */
    int8_t   bridge_depth;  /* interp bridge nesting at the write */
    int8_t   sched_depth;   /* LLE scheduler nesting at the write */
    uint16_t pad;
} InterpResumeEvent;
uint64_t interp_bridge_resume_total(void);
int interp_bridge_resume_capacity(void);
int interp_bridge_resume_get(uint64_t seq, InterpResumeEvent *out);
const char *interp_bridge_resume_site_name(int site);
const char *interp_bridge_resume_kind_name(int kind);
void interp_bridge_dump_resume_ring(int n, FILE *out);

/* Steps, edges and resume writes together: what a halt or trap prints. */
void interp_bridge_dump_recent(int n, FILE *out);
#include "cpu_state.h"

/* Launch-time main-scheduler AOT policy: -1 default/environment, 0 floor,
 * 1 accelerated. Native interrupt helpers retain their ordinary policy. */
void interp_bridge_set_scheduler_aot_policy(int enabled);

/* Once port time is mapped, the frame timeline and interpreter catch-up
 * describe the same elapsed time. Extended-frame hosts use absolute sync;
 * legacy hosts and unmapped boot (e.g. Mega Man X's IPL polling) keep relative
 * catch-up. SA-1 already uses absolute frame time. */
static inline bool interp_bridge_use_absolute_apu_timeline(
    bool frame_timeline_active, bool is_sa1, bool mapped_extended_frame) {
  return frame_timeline_active && (is_sa1 || mapped_extended_frame);
}

/* Optional game policy invoked immediately before one interpreted opcode.
 * The bridge compares the live PC first, so ordinary interpreted instructions
 * pay only the address check. At a match it synchronizes registers into
 * CpuState, invokes the callback, then copies any changes back.
 *
 * Up to 1024 registrations may be armed (LoROM FastROM bit7 is masked). Calling with a
 * non-NULL hook adds/replaces that PC; hook=NULL clears all slots. */
typedef void (*InterpPreOpcodeHook)(CpuState *cpu, uint32_t pc24);
void interp_bridge_set_pre_opcode_hook(uint32_t pc24,
                                       InterpPreOpcodeHook hook);
/* Compose without replacing an existing owner's callback. Duplicate pairs are
 * idempotent. Returns false on invalid input/capacity exhaustion. Callbacks run
 * in registration order; a redirect completes handling for that original PC.
 * Each boundary snapshots its callbacks before invocation, so registry edits
 * made by a callback affect the next boundary, in either execution tier. */
bool interp_bridge_add_pre_opcode_hook(uint32_t pc24, InterpPreOpcodeHook hook);
/* Remove exactly the (pc24, hook) registration added above; every other
 * owner's callback at that PC, and the order of the rest, is unchanged.
 * Returns false when that pair is not registered. */
bool interp_bridge_remove_pre_opcode_hook(uint32_t pc24, InterpPreOpcodeHook hook);
void interp_bridge_pre_opcode_redirect(uint32_t pc24);
/* After a native primitive consumes its guest RTS/RTL frame, redirect to the
 * popped continuation and honor the active interpreter's return watermark.
 * Ordinary redirects deliberately do not imply a return. */
void interp_bridge_pre_opcode_return(uint32_t pc24);
/* Explicit stateful native boundary over the SAME registrations. Callbacks
 * retain their CPU/RAM/MMIO writes and registration order. True supplies an
 * explicit destination through non-NULL redirect_pc24; the generated caller
 * must select a checked native continuation for its live M/X and preserve the
 * enclosing return context. Nested invocations preserve pending redirects.
 * native_owned may identify one callback whose corresponding native effect
 * has already executed at this exact boundary; other composed owners still run.
 * This is separate from the immutable observational entry_hook contract. */
extern const uint8_t *const g_interp_bridge_pre_opcode_filter;
static inline bool interp_bridge_native_hooks_armed(uint32_t pc24) {
  const uint32_t pc16 = pc24 & 0xFFFFu;
  return (g_interp_bridge_pre_opcode_filter[pc16 >> 3] & (1u << (pc16 & 7))) != 0;
}
bool interp_bridge_run_native_pre_opcode_hooks(CpuState *cpu, uint32_t pc24,
                                               uint32_t *redirect_pc24,
                                               bool *invoked,
                                               InterpPreOpcodeHook native_owned);

/* Declare the instruction at pc24 the poll of a pure interrupt wait: what it
 * reads changes only when an interrupt handler runs. Under a master deadline,
 * a stable cycle that contains it is then replayed to the deadline instead of
 * interpreted: same guest clock, cycle count, refresh, open bus, APU time and
 * flushes, resume PC and registers as interpreting it. A cycle that reads a
 * device, writes, or could meet an IRQ is interpreted as if nothing were
 * declared. Up to 8 PCs, LoROM FastROM bit 7 masked; returns false when the
 * table is full. Host configuration: it lasts until
 * interp_bridge_clear_idle_polls(), across runs, resets and savestate loads,
 * and is not saved. Contract: docs/IDLE_POLL.md. */
bool interp_bridge_set_idle_poll(uint32_t pc24);
void interp_bridge_clear_idle_polls(void);

/* Idle-loop fast-forward (docs/IDLE_POLL.md, "Table loops"). The program's
 * table of wait loops (generated, IdleLoopTable in cpu_state.h; NULL disables). A
 * whole-program run under a master deadline charges whole iterations of such
 * a loop without interpreting them, up to just before the next event (the
 * deadline, an H/V IRQ latch, an HDMA), with the same clocks, refresh and APU
 * time as interpreting them; the rest run normally. Host configuration, like
 * the idle polls above; selecting a program module selects its table. */
void interp_bridge_select_idle_loops(const IdleLoopTable *table);
/* Off by default: the fast-forward runs only after a host opts in, or with
 * SNESRECOMP_IDLE_FF set (either way, overriding the host). Off, a table
 * loop runs every iteration, as before. */
void interp_bridge_set_idle_ff(bool on);
/* The compiled tier's entry: `cpu` at the head of a table loop whose previous
 * iteration it has just executed from this same state. Returns the
 * iterations charged; execution continues at the head. */
uint64_t interp_bridge_idle_loop_ff(CpuState *cpu, uint32_t head_pc24,
                                    uint64_t max_iterations);
typedef struct InterpIdleFfStats {
    uint64_t skips;            /* fast-forwards taken */
    uint64_t iterations;       /* loop iterations charged without running */
    uint64_t steps;            /* their instructions */
    uint64_t cycles;           /* their CPU cycles (also in g_cpu.cycles) */
    uint64_t master_clocks;    /* their master clocks, refresh included */
    uint64_t model_mismatches; /* table cost != interpreted cost: not skipped */
} InterpIdleFfStats;
void interp_bridge_idle_ff_stats(InterpIdleFfStats *out);
/* Tests only: iterations of room kept before the limit (default 1). */
void interp_bridge_idle_ff_set_margin(int iterations);

/*
 * Run the interpreter over guest code at entry_pc24, in the context of `cpu`.
 * `cpu` is updated in place. Returns:
 *   1 = the routine returned cleanly (balanced past entry);
 *   0 = the bridge bailed (iteration cap / contained failure).
 */
int interp_bridge_run(CpuState *cpu, uint32_t entry_pc24);

/* Compiled-code oracle support (snes/aot_oracle.c, docs/ORACLE.md). */
extern void (*g_interp_bridge_oracle_call)(CpuState *cpu, uint32_t target, uint8_t frame_size);
extern void (*g_interp_bridge_oracle_collect)(uint32_t key);
uint32_t interp_bridge_oracle_key(const CpuState *cpu, uint32_t target);  /* pc24 << 3 | E M X */
void interp_bridge_oracle_interp_only(int on);
void interp_bridge_oracle_exclude(uint32_t key);
/* While on, only the listed variants bounce compiled (SNESRECOMP_FUNCDIFF);
 * the candidate hook sees every call that has a compiled variant. */
void interp_bridge_oracle_allow(const uint32_t *keys, unsigned n, int on);
extern void (*g_interp_bridge_oracle_candidate)(uint32_t key);
int interp_bridge_oracle_paused(void);           /* compiled bodies paused for resume */
void *interp_bridge_oracle_keep(void);           /* malloc'd; free() it */
void interp_bridge_oracle_restore(const void *keep);
int interp_bridge_oracle_run_call(CpuState *cpu, uint32_t target, uint8_t frame_size,
                                  int interpreted, uint64_t budget);

/* Only for a main-thread isolated scope entered outside all guest calls.
 * Discards host call-control left behind by a bounded scope's longjmp.
 * Simulation residue must separately be restored by the scope owner. */
bool interp_bridge_guest_scope_idle(void);
void interp_bridge_guest_scope_unwind(void);
/* Run the native host scheduler outside this live coroutine's bridge/CPU
 * call ownership, then restore that ownership when the coroutine resumes.
 * This is live host-stack state, never a persisted execution snapshot. */
void interp_bridge_with_host_context(CpuState *cpu, void (*host)(void *), void *argument);

/* Faithful LLE of an infinite cooperative-scheduler loop (e.g. MMX's $8099 task
 * scheduler): run the real ROM scheduler under interp816 from entry_pc24 and
 * yield after one frame's slot walk — when it reaches yield_pc (its vblank-wait
 * spin) with the flag byte at flag_addr cleared. Tasks it dispatches bounce to
 * compiled bodies via the paired ABI. Returns 1 on clean yield, 0 on cap bail. */
int interp_bridge_run_scheduler(CpuState *cpu, uint32_t entry_pc24,
                                uint32_t yield_pc, uint16_t flag_addr);

/* General infinite-loop driver.  This is the scheduler helper with an
 * explicit byte value for games whose vblank wait flag is asserted while
 * waiting (Super Metroid), rather than cleared after a slot walk (MMX). */
int interp_bridge_run_loop(CpuState *cpu, uint32_t entry_pc24,
                           uint32_t yield_pc, uint16_t flag_addr,
                           uint8_t flag_value);

/* Run a whole-program LLE continuation until it reaches a deterministic
 * read-only cycle: the complete architectural state repeats without any bus
 * write.  Such a cycle can only make progress through asynchronous hardware
 * (NMI/IRQ/coprocessor), so it is a general frame boundary rather than a
 * game-address hint. */
int interp_bridge_run_until_quiescent(CpuState *cpu, uint32_t entry_pc24);
uint32_t interp_bridge_lle_resume_pc(void);
/* Host override of the resume PC (recorded in the resume ring as external). */
void interp_bridge_set_lle_resume_pc(uint32_t pc);

/*
 * Rollback support: the bridge carries execution state across frames that no
 * guest snapshot can hold — the LLE resume cursor, the batched APU debt, and
 * the progress/livelock heuristic's per-address value cache and epochs. A
 * rewind that restores WRAM and the CPU but leaves these on the discarded
 * timeline makes the interpreter break out of a spin after a different number
 * of iterations, so the replayed frame consumes a different number of master
 * cycles: measured as hPos, apuCatchupCycles and autoJoyTimer diverging on
 * the FIRST replayed frame in ~92% of probes, with guest memory identical
 * (see snes_rb_probe.c). Opaque blob by design — its contents are the
 * bridge's business, and the caller only has to store and hand it back.
 */
size_t interp_bridge_rb_state_size(void);
#define INTERP_BRIDGE_STATE_CAPACITY 1024u
/* Read-only validation before restoring a persisted execution context. */
bool   interp_bridge_rb_state_valid(const void *in, size_t size);
void   interp_bridge_rb_state_save(void *out);
void   interp_bridge_rb_state_load(const void *in);

/*
 * Host state for a rollback that returns to the snapshot it just took, in
 * this process: run-ahead undoing its speculative frames. Keep it with the
 * snapshot and restore it after the load; never after loading any other
 * snapshot.
 *
 * - Compiled-resume records: frames a deadline suspended in compiled code.
 *   They hold host function pointers, so the rollback blob, which savestates
 *   and netplay peers also carry, does not keep them, and
 *   interp_bridge_rb_state_load drops them. Harmless after one load (the next
 *   compiled call records frames again), but run-ahead loads every displayed
 *   frame: each frame started interpreted, and FFMQ's boss fights interpreted
 *   29% more per emulated frame at run-ahead 1.
 * - Execution-share counters (interpreted instructions and cycles, replayed
 *   cycles, compiled resumes). The share is g_cpu.cycles, which the rollback
 *   rewinds, less these, which it did not: a run exactly as compiled as
 *   without run-ahead reported 18% compiled at run-ahead 1 and 0% at 2.
 */
#define INTERP_BRIDGE_SPECULATION_KEEP_BYTES 2048u
void   interp_bridge_speculation_keep(void *out);     /* INTERP_BRIDGE_SPECULATION_KEEP_BYTES */
void   interp_bridge_speculation_restore(const void *in);

/* True if the most recent auto-quiescent yield was a 65816 WAI. The host
 * should deliver NMI/IRQ before resuming at interp_bridge_lle_resume_pc().
 * Sticky until read (then cleared). */
int interp_bridge_lle_took_wai(void);

/* True if the most recent auto-quiescent yield was a read-only spin (stable
 * CPU/memory state, no WAI) — e.g. a game polling $4210 for the NMI flag.
 * The host should deliver NMI to such a blocked game when NMI is enabled.
 * Sticky until read (then cleared). */
int interp_bridge_lle_took_quiescent(void);

/* Optional whole-program LLE deadline.  When nonzero, the auto-quiescent
 * bridge yields at the first architectural instruction boundary whose master
 * clock reaches this value.  Event-driven game schedulers use this to prevent
 * a productive CPU/MMIO loop from running across multiple vblanks atomically. */
void interp_bridge_set_master_deadline(uint64_t master_clock);
/* The first stop at or after the master deadline that is an event: the next
 * master deadline that is not a DRAM refresh point (the exact beam driver
 * slices at those). hle_func max_master reads it, to let a helper run
 * across a refresh-only stop (interp_bridge_hle_deadline_within), and so does
 * the idle-loop fast-forward, whose skip may cross one too (docs/IDLE_POLL.md,
 * "Limit"). Every
 * interp_bridge_set_master_deadline call clears it (0: the master deadline is
 * itself an event), so a host that does not set it keeps the old answer. */
void interp_bridge_set_event_deadline(uint64_t master_clock);
void interp_bridge_reset_dynamic_cache(void);

/* Optional H/V IRQ deadline for region-paced compiled code. The interpreter
 * syncs the beam after every opcode and yields at the first instruction
 * boundary after the comparator latches (INTERP_RESUME_SITE_IRQ_PENDING).
 * Compiled code only polls the master deadline, so without this it takes a
 * raster IRQ at the next frame-deadline yield instead, at a later boundary.
 *
 * While `next_latch` is set and I is clear, the deadline poll that follows a
 * region-paced instruction boundary (cpu_aot_instruction_boundary) is also
 * true once g_snes->inIrq is set or the master clock reaches next_latch():
 * the master clock at which the beam walk latches the next comparator match,
 * 0 when none is ahead. It is asked at every such poll, so writes to $4200,
 * $4207-$420A and the $4211 acknowledge take effect at the next boundary.
 * Aggregate emission reports no instruction boundary and is unaffected.
 * NULL disarms. The host that owns the comparator arms it around its run. */
void interp_bridge_set_irq_deadline(uint64_t (*next_latch)(void));

/* The I flag the interrupt poll at this instruction boundary uses: the one
 * recorded by interp_bridge_irq_poll_sampled (cpu_state.h) when the
 * instruction just completed was CLI, SEI, REP, SEP or PLP, else the live I.
 * After CLI an IRQ is therefore taken one instruction later; after SEI one
 * already pending is still taken (bsnes: the `L` lastCycle() poll precedes
 * the flag write). The interpreter, the region-paced IRQ deadline and the
 * frame drivers all decide with it. Interrupt entry polls with I set: a
 * driver that delivers one calls interp_bridge_irq_poll_reset. */
uint8 interp_bridge_irq_poll_i(const CpuState *cpu);
void interp_bridge_irq_poll_reset(void);

/* True only while a paired AOT bounce is executing inside an auto-quiescent
 * scheduler whose current frame deadline has been reached. Long,
 * architecturally interruptible instructions use this at their legal byte
 * boundaries before unwinding to the owning interpreter. */
int interp_bridge_lle_master_deadline_reached(const CpuState *cpu);
int interp_bridge_lle_unwind_pending(void);

/* Execute an architectural interrupt handler through its terminal RTI. The
 * caller has already materialized the hardware interrupt frame. */
int interp_bridge_run_interrupt(CpuState *cpu, uint32_t entry_pc24);

/* Save-state task resume: interpret a suspended cooperative task from its
 * recorded yield return address (an arbitrary mid-function guest PC; the
 * caller restores the task's CpuState first). Calls bounce to compiled bodies
 * via the paired ABI — including yield HLEs, which suspend the hosting fiber
 * exactly like the compiled path — so after one interpreted function frame the
 * task runs mostly compiled again. Returns 1 when the task's top-level RTS
 * unwinds past task_base_s (task finished), 0 on a step-cap wedge bail. The
 * step cap resets on every successful bounce (it bounds interp-side wedges,
 * not the resumed task's lifetime). */
int interp_bridge_resume_task(CpuState *cpu, uint32_t resume_pc24,
                              uint16_t task_base_s,
                              const uint32_t *stop_pcs, int n_stop);

/* Production tier-down entry, called from generated indirect-dispatch defaults
 * (an absolute-indirect JMP/JML whose loaded target isn't in the static case
 * list). Interprets the target instead of silently dropping the transfer;
 * always returns RECOMP_RETURN_NORMAL. Declared in cpu_state.h too (so
 * generated code sees it without including this header). */

/* Count of tier-downs taken this run (observability / tests / Phase-2
 * manifest). */
/* Optional host coverage hooks; NULL by default. pc_hook fires once per
 * INTERPRETED opcode (exact), and also at the start of each region-paced
 * compiled instruction (cpu_aot_insn_begin), with g_interp_bridge_pc_hook_aot
 * set to 1 for the length of that call: a coverage host that wants only the
 * interpreter's work skips those. bounce_hook fires once per compiled body
 * ENTERED -- an entry, not an extent, since a compiled body runs an unknown
 * number of opcodes without reporting them. Do not treat a bounce as coverage
 * of the body interior. */
extern void (*g_interp_bridge_pc_hook)(uint32_t pc24, int m_flag, int x_flag);
extern int g_interp_bridge_pc_hook_aot;
extern void (*g_interp_bridge_bounce_hook)(uint32_t pc24, int m_flag, int x_flag);

long interp_tier_hit_count(void);
void interp_tier2_stats(int *sites, unsigned long long *clean,
                        unsigned long long *bail);

/* ── Phase-2 gap manifest (always-on coverage worklist) ────────────────────
 * Every tier-down is recorded into a growable in-memory table keyed by
 * (site, target, m/x width, kind), tracking clean-return vs contained-bail counts
 * and the frame span. This is the WORKLIST the offline ingest tool
 * (tools/tier2_ingest.py, Phase 3) folds back into the cfg so the next regen
 * makes the discovered entries Tier-1 AOT. Recording is cheap and lives in
 * every config (Production included) — it is NOT gated behind SNESRECOMP_TRACE.
 *
 * Each tuple's first sighting is immediately appended and flushed to a JSONL
 * journal. A unique final manifest is written on normal exit; the journal is
 * the recovery source if the process cannot run its exit handlers.
 *
 * Tier2CoverageDumpJson embeds the table into the unified post-mortem report
 * (build/last_run_report.json), with a trailing comma like the other
 * dump_*_json sections. Tier2CoverageWriteManifest writes the slim standalone
 * manifest (schema "snesrecomp tier2 coverage v1") that the ingest tool reads. */
void Tier2CoverageDumpJson(FILE *f);

/* ── Interpreted vs AOT share of guest CPU execution (always-on) ───────────
 * Both tiers charge the same bus-cycle unit to g_cpu.cycles: generated C per
 * block, the interpreter per opcode (the S-CPU bridge's interp816_domain_cycles()). Their ratio is
 * the share of guest execution the interpreter carried since boot. The master
 * clock is a different unit (DMA/HDMA/idle time advance it too) and is
 * reported only for context. One computation serves the debug server's
 * interp_stats and the post-mortem report, so a release run's exit report and
 * a live query cannot disagree about what was measured. */
typedef struct {
    /* S-CPU terms (the SA-1 is separate; all in g_cpu.cycles units unless
     * noted):
     *   interp_insns/interp_cycles  opcodes the bridge interpreted and the
     *                               cycles charged for them;
     *   scpu_replayed_cycles        charged without running an opcode: declared
     *                               idle polls replayed to the deadline
     *                               (docs/IDLE_POLL.md), table wait loops
     *                               fast-forwarded (same doc, "Table
     *                               loops") and a synthesized wait loop;
     *   native_cycles               physical_cpu_cycles - interp - replayed (compiled remainder);
     *   native_resumes              compiled resumes taken from a record. */
    uint64_t interp_insns, interp_cycles, cpu_cycles, master_cycles;
    uint64_t scpu_replayed_cycles, native_cycles, native_resumes;
    uint64_t physical_cpu_cycles, accounted_cpu_cycles, cycle_rounding_excess;
    uint64_t clock_rebases, untracked_clock_rebases;
    /* SA-1 core's interpreted opcodes/cycles, on the SA-1 clock. */
    uint64_t sa1_interp_insns, sa1_interp_cycles;
    int frame;
    double interp_cycle_pct, aot_cycle_pct, idle_cycle_pct;
} InterpExecutionShare;
/* Call before replacing a guest clock, then rebase immediately after. */
void InterpExecutionObserveCpu(void);
void InterpExecutionRebaseCpu(void);
void InterpExecutionShareGet(InterpExecutionShare *out);
/* Post-mortem section "execution_share", with the trailing comma the other
 * dump_*_json sections use. */
void InterpExecutionShareDumpJson(FILE *f);
void Tier2CoverageReset(void);
void Tier2CoverageTick(int frame);
void Tier2CoverageWriteManifest(const char *path, const char *rom_title);
void Tier2CoverageWriteDefaultManifest(const char *rom_title);
#ifdef SNESRECOMP_TIER2_TEST
void Tier2CoverageTestRecord(uint32_t site, uint32_t target, uint8_t mx,
                             uint8_t kind, int clean);
#endif

#endif /* INTERP_BRIDGE_H */
