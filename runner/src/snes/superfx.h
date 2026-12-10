#ifndef SNESRECOMP_SUPERFX_H
#define SNESRECOMP_SUPERFX_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifndef SNESRECOMP_DEBUG_RINGS
#define SNESRECOMP_DEBUG_RINGS 0
#endif

typedef struct SuperFxReg {
  uint16_t data;
  bool modified;
} SuperFxReg;

typedef struct SuperFxPixelCache {
  uint16_t offset;
  uint8_t bitpend;
  uint8_t data[8];
} SuperFxPixelCache;

/* Streamed separately from the unchanged hardware-core range. The final
 * forward fetch belongs to STOP's atomic issue, after the >=6-credit check. */
typedef struct SuperFxSemanticProgress {
  uint64_t before_stop_clocks;
  uint32_t stop_fetch_clocks;
  uint32_t active;
  uint32_t entry_pc24; /* queued real R15 start, consumed before first opcode */
} SuperFxSemanticProgress;

typedef struct SuperFxTraceEntry {
  uint64_t sequence;
  uint16_t r15;
  uint16_t sfr;
  uint8_t pbr;
  uint8_t opcode;
} SuperFxTraceEntry;

/* Host-side presentation enhancements. The default is always the faithful
 * hardware execution path; enhanced modes must be selected explicitly by a
 * title and never change the authoritative GSU registers, RAM, or native
 * framebuffer. */
typedef enum SuperFxEnhancementMode {
  kSuperFxEnhancement_None = 0,
  kSuperFxEnhancement_WidescreenLinearProjection = 1,
  kSuperFxEnhancement_PresentationReplay = 2,
} SuperFxEnhancementMode;

struct SuperFx;
/* Shared semantic dispatch is independent of presentation PC hooks. A
 * provider queues a complete result or leaves the original core untouched. */
typedef void SuperFxSemanticProvider(struct SuperFx *fx, void *context);

/* Architectural state for the Nintendo GSU/Super FX coprocessor.  This is a
 * correctness-oriented LLE core: callers expose the real register and memory
 * buses and advance it from the shared SNES master-clock timeline. */
typedef struct SuperFx {
  uint8_t *rom;
  uint32_t rom_size, rom_mask;
  uint8_t *ram;
  uint32_t ram_size, ram_mask;

  SuperFxReg r[16];
  uint16_t sfr;
  uint8_t pbr, rombr, rambr;
  uint16_t cbr;
  uint8_t scbr, scmr, colr, por, bramr, vcr, cfgr, clsr;
  uint8_t pipeline;
  uint16_t ramaddr;
  uint8_t sreg, dreg;

  uint32_t romcl;
  uint8_t romdr;
  uint32_t ramcl;
  uint16_t ramar;
  uint8_t ramdr;

  uint8_t cache[512];
  bool cache_valid[32];
  SuperFxPixelCache pixel[2];

  uint64_t master_clock;
  int64_t clock_credit;
  bool irq_pending;

  uint64_t instruction_count;
  SuperFxTraceEntry trace[256];

  /* Address of the opcode in `pipeline` (PBR<<16 | R15 at fetch), so a PC
   * hook fires on the instruction actually executing -- including a branch
   * target entered after its delay slot. UINT32_MAX = unknown (after STOP,
   * reset). Host-only; not part of the save-state range. */
  uint32_t pipeline_pc;
  struct SuperFxPcHookSlot *pc_hooks;
  uint16_t pc_hook_count, pc_hook_cap;
  bool redirect_pending;
  uint16_t redirect_pc;

  /* Optional presentation-only enhancement state. Architectural GSU state
   * above remains authoritative and always follows native hardware behavior. */
  SuperFxEnhancementMode enhancement_mode;
  uint8_t *ws_pixels;
  uint8_t *ws_valid;
  uint8_t *ws_present_pixels;
  uint8_t *ws_present_valid;
  void *ws_task_state;
  uint8_t *ws_task_ram;
  uint16_t ws_width, ws_extra;
  uint8_t ws_height;
  bool ws_render_active, ws_replay_pending, ws_replay_mode, ws_frame_ready;
  bool ws_pending_ready;
  uint8_t ws_replay_zero_word_count;
  uint16_t ws_replay_zero_words[8];
  uint16_t ws_saved_center_x, ws_saved_max_x;
  uint16_t ws_last_task, ws_task_address;
  uint16_t ws_center_ram, ws_max_ram;
  uint8_t ws_task_pbr;
  struct SuperFxPresentationReplay *presentation;
  SuperFxSemanticProgress semantic_progress;
  struct SuperFxSemanticJob *semantic_job;
  uint8_t *semantic_written; /* private semantic RAM sink only, never streamed */
  SuperFxSemanticProvider *semantic_provider;
  void *semantic_context;
  uint32_t semantic_provider_pc24;
  bool semantic_unpaced; /* private presentation copy, never authoritative */
} SuperFx;

/* Private result for one whole semantic job. No reference instructions run
 * here. The allocation/handle is host ownership; progress/results are streamed
 * explicitly. Use store8 even for unchanged semantic writes. */
typedef struct SuperFxSemanticOutput {
  SuperFx *core;
  uint8_t *written;
} SuperFxSemanticOutput;
SuperFxSemanticOutput *superfx_semantic_begin(SuperFx *fx);
/* Read the live GSU ROM/RAM/unmapped bus without advancing clocks or a data
 * buffer. A semantic caller owns request-completion ordering around writes. */
uint8_t superfx_semantic_read8(const SuperFx *fx, uint32_t address);
void superfx_semantic_store8(SuperFxSemanticOutput *out, uint32_t address,
                            uint8_t value);
/* Materialize prior buffered accesses privately, without creating a second
 * output write. A semantic caller must first prove its prologue retires them;
 * its timing model still starts from the original latched residuals. */
void superfx_semantic_retire_inputs(SuperFxSemanticOutput *out);
/* Pack an already composited indexed rectangle into the current target's real
 * planar format. Each supplied pixel is a semantic write, including index0. */
bool superfx_semantic_pack_indices(SuperFxSemanticOutput *out,
                                  const uint8_t *pixels, size_t pitch,
                                  unsigned width, unsigned height,
                                  unsigned origin_x, unsigned origin_y);
void superfx_semantic_plot(SuperFxSemanticOutput *out, uint8_t colr,
                          uint8_t x, uint8_t y);
uint8_t superfx_semantic_rpix(SuperFxSemanticOutput *out, uint8_t x, uint8_t y);
/* The prepared core is at STOP after its forward fetch (R15 names that
 * fetched byte). Completion reuses STOP then its ordinary R15 retirement. */
bool superfx_semantic_submit(SuperFx *fx, uint64_t before_stop_clocks,
                            uint32_t stop_fetch_clocks);
void superfx_semantic_decline(SuperFx *fx);
bool superfx_semantic_pending(const SuperFx *fx);
bool superfx_semantic_progress_valid(const SuperFxSemanticProgress *progress);
void superfx_set_semantic_provider(SuperFx *fx, uint32_t pc24,
                                   SuperFxSemanticProvider *provider,
                                   void *context);

/* A title may edit only the private RAM supplied to prepare. Returning false
 * declines this task. Complete receives a temporary, read-only replay result,
 * or NULL if the bounded replay failed. Neither callback may drive the real
 * core. No snapshots are allocated or callbacks invoked in faithful mode. */
typedef bool SuperFxReplayPrepare(void *context, const SuperFx *source,
                                  uint8_t *private_ram);
typedef void SuperFxReplayComplete(void *context, const SuperFx *result);
/* Execute an additional private pass of an opted-in snapshot. private_ram
 * must be a distinct ram_size-byte buffer; result must not alias source.
 * The instruction limit is fixed, and no native state is updated. */
bool superfx_replay_snapshot(const SuperFx *source, uint8_t *private_ram,
                             SuperFx *result);
bool superfx_set_presentation_replay(SuperFx *fx, uint8_t task_bank,
                                     uint16_t task_address,
                                     SuperFxReplayPrepare *prepare,
                                     SuperFxReplayComplete *complete,
                                     void *context);

SuperFx *superfx_create(uint8_t *rom, uint32_t rom_size,
                        uint8_t *ram, uint32_t ram_size);
void superfx_destroy(SuperFx *fx);
void superfx_reset(SuperFx *fx);
struct SaveLoadInfo;
/* RTLS v9+: architectural state only. Cartridge RAM is streamed by cart. */
void superfx_saveload(SuperFx *fx, struct SaveLoadInfo *sli);

/* Host diagnostics are outside SuperFx's architectural/serialized ABI. */
void superfx_state_restored(SuperFx *fx);
#ifndef SNESRECOMP_PRIVATE_REVIEW
#define SNESRECOMP_PRIVATE_REVIEW 0
#endif
#if SNESRECOMP_PRIVATE_REVIEW
enum { kSuperFxHostCostEntries = 32 };
typedef struct SuperFxHostEntryCost {
  uint32_t pc24;
  uint64_t raw_ns, ns, batches, starts, stops;
} SuperFxHostEntryCost;
typedef struct SuperFxHostFrameCosts {
  SuperFxHostEntryCost entries[kSuperFxHostCostEntries];
  uint32_t entry_count;
  uint64_t raw_ns, ns;
  uint64_t other_raw_ns, other_ns, other_batches;
  uint64_t replay_raw_ns, replay_ns, replay_batches;
  uint64_t unmatched_raw_ns, unmatched_ns, unmatched_batches;
  uint64_t overflow_raw_ns, overflow_ns, overflow_batches;
  uint64_t timed_batches, timed_spans, clock_reads, clock_pair_ns;
  uint64_t starts, stops, nested_batches, identity_changes, identity_invalidations;
} SuperFxHostFrameCosts;
void superfx_set_host_cost_clock(SuperFx *fx, uint64_t (*clock_ns)(void),
                                uint64_t minimum_clock_pair_ns);
/* Drain field accumulators only; a real in-flight start identity survives. */
void superfx_take_host_frame_costs(SuperFx *fx, SuperFxHostFrameCosts *out);
#endif

/* Synchronize to the S-CPU's monotonically increasing SNES master clock. */
void superfx_sync(SuperFx *fx, uint64_t master_clock);
/* True while the GSU is executing (SFR.G). A frame-model host whose CPU has
 * parked polling SFR uses this to decide whether advancing time can change
 * what that poll reads. */
bool superfx_is_running(const SuperFx *fx);

/* GSU PC hooks: title policy run immediately before the GSU executes the
 * instruction at `pc24` (PBR<<16 | address, as in the disassembly). The GSU is
 * always interpreted, so a hook here fires whatever tier the 65816 side runs
 * on -- unlike an interpreter pre-opcode hook, it cannot be bypassed by an AOT
 * promotion. The hook may read and write registers (superfx_reg /
 * superfx_set_reg) and Game Pak RAM (fx->ram), and may ask for the
 * instruction at another address of the same bank to execute instead
 * (superfx_hook_redirect). Nothing is armed by default; with no hooks the
 * core pays one counter test per instruction. Passing hook=NULL disarms
 * `pc24`. A hook changes guest execution: a title arms one only while its
 * feature is on, and must leave it inert (or disarmed) otherwise. */
typedef void SuperFxPcHook(SuperFx *fx, uint32_t pc24, void *context);
/* Explicit hooks for an additional private presentation pass. Native hooks
 * are never inherited. Callbacks may edit only the private core/registers
 * and RAM; ROM and any external authoritative state remain read-only. */
typedef struct SuperFxReplayPcHook {
  uint32_t pc24;
  SuperFxPcHook *hook;
  void *context;
} SuperFxReplayPcHook;
/* Same opt-in and instruction bound as superfx_replay_snapshot. Hook storage
 * is private to this call and released before returning, including failure.
 * The result is a borrowed architectural snapshot, not an owned core: do not
 * pass it to superfx_destroy. A nonzero hook_count requires non-NULL hooks. */
bool superfx_replay_snapshot_with_hooks(const SuperFx *source,
                                        uint8_t *private_ram, SuperFx *result,
                                        const SuperFxReplayPcHook *hooks,
                                        unsigned hook_count);
bool superfx_set_pc_hook(SuperFx *fx, uint32_t pc24, SuperFxPcHook *hook,
                         void *context);
void superfx_clear_pc_hooks(SuperFx *fx);
uint16_t superfx_reg(const SuperFx *fx, unsigned n);
/* Game Pak RAM (in the current RAMBR bank) as the GSU sees it now, including a
 * store it issued that has not completed yet. Reading fx->ram directly from a
 * hook right after a store sees the OLD byte. Does not advance the core. */
uint8_t superfx_ram_peek(const SuperFx *fx, uint16_t address);
void superfx_set_reg(SuperFx *fx, unsigned n, uint16_t value);
/* From inside a hook: execute the instruction at `address` (same PBR) next,
 * instead of the hooked one. Branch delay slots are not modelled across a
 * redirect, so do not redirect from, or into, a delay slot. */
void superfx_hook_redirect(SuperFx *fx, uint16_t address);

/* Always-on ring of GSU jobs: one entry per start (the S-CPU's R15 high-byte
 * write) with the master clock it started and stopped at (0 while still
 * running). The GSU-side half of a timing comparison against an oracle: a
 * job that runs longer here than on hardware is a GSU timing fault; a job of
 * the same length that starts later is the S-CPU's. */
typedef struct SuperFxJob {
  uint64_t start_master, stop_master;
  uint32_t pc24;     /* PBR:R15 the job was started at */
} SuperFxJob;
/* Copies up to `cap` most recent jobs, oldest first. */
int superfx_job_log(SuperFxJob *out, int cap);

uint8_t superfx_cpu_read_io(SuperFx *fx, uint16_t address);
void superfx_cpu_write_io(SuperFx *fx, uint16_t address, uint8_t data);
uint8_t superfx_cpu_read_rom(SuperFx *fx, uint32_t address, uint8_t open_bus);
uint8_t superfx_cpu_read_ram(SuperFx *fx, uint32_t address, uint8_t open_bus);
void superfx_cpu_write_ram(SuperFx *fx, uint32_t address, uint8_t data);

/* Select a host-side presentation enhancement. Newly created cores default
 * to None. Changing modes discards all queued/presented enhanced frames. */
void superfx_set_enhancement_mode(SuperFx *fx,
                                  SuperFxEnhancementMode mode);
SuperFxEnhancementMode superfx_get_enhancement_mode(const SuperFx *fx);

/* Configure a presentation-only wider replay for a GSU rendering task.
 * Configuration is inert unless WidescreenLinearProjection was explicitly
 * selected above. The task's projection center and maximum X are supplied as
 * GSU RAM offsets, keeping title-specific addresses out of the LLE core.
 * `extra` is the added projected width per side; zero disables it. */
void superfx_set_widescreen(SuperFx *fx, uint16_t extra, uint8_t task_pbr,
                            uint16_t task_address, uint16_t center_x_ram,
                            uint16_t max_x_ram, uint8_t height);
/* Clear title-selected word flags only in the presentation replay. This lets
 * callers exclude screen-space HUD/effect subpasses from a task while keeping
 * the authoritative native task unchanged. */
void superfx_set_widescreen_replay_zero_words(SuperFx *fx,
                                              const uint16_t *ram_offsets,
                                              unsigned count);
bool superfx_get_widescreen_frame(const SuperFx *fx, const uint8_t **pixels,
                                  const uint8_t **valid, unsigned *width,
                                  unsigned *height);
/* Promote the most recently completed replay after the current PPU picture
 * has consumed the previously presented generation. */
void superfx_latch_widescreen_frame(SuperFx *fx);

/* Physical process totals, including speculative/presentation execution. */
uint64_t superfx_interpreted_instructions(void);
uint64_t superfx_native_hook_entries(void);

#endif
