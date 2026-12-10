/*
 * Nintendo GSU / Super FX LLE core.
 *
 * The instruction semantics and pixel/cache behavior were independently
 * adapted from the ISC-licensed ares implementation (ares team, Near et al),
 * commit 449b93716fb162632de2fd43bf2eba2064fa43f2.  This file is a C model
 * integrated with snesrecomp's cart bus and master-clock scheduler; it does
 * not include ares framework code.
 */
#include "superfx.h"
#include "saveload.h"
#include <stddef.h>

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef SNESRECOMP_SUPERFX_TASK_HLE
#define SNESRECOMP_SUPERFX_TASK_HLE 1
#endif

/* Physical execution totals, excluded from guest snapshots. */
static uint64_t s_superfx_instructions, s_superfx_native_hooks;
uint64_t superfx_interpreted_instructions(void) { return s_superfx_instructions; }
uint64_t superfx_native_hook_entries(void) { return s_superfx_native_hooks; }

enum { kSuperFxCoreStateBytes = 696 };
typedef struct SuperFxSemanticJob {
  SuperFx result;
  SuperFxSemanticOutput output;
  uint8_t *ram, *written;
  bool preparing;
} SuperFxSemanticJob;

static bool semantic_allocate(SuperFx *f) {
  SuperFxSemanticJob *job = calloc(1, sizeof(*job));
  if (!job) return false;
  job->ram = calloc(f->ram_size ? f->ram_size : 1u, 1);
  job->written = calloc(f->ram_size ? f->ram_size : 1u, 1);
  if (!job->ram || !job->written) {
    free(job->ram); free(job->written); free(job); return false;
  }
  job->output.core = &job->result;
  job->output.written = job->written;
  f->semantic_job = job;
  return true;
}

static void semantic_free(SuperFx *f) {
  if (!f || !f->semantic_job) return;
  free(f->semantic_job->ram);
  free(f->semantic_job->written);
  free(f->semantic_job);
  f->semantic_job = NULL;
  f->semantic_written = NULL;
}

void superfx_set_semantic_provider(SuperFx *f, uint32_t pc24,
                                   SuperFxSemanticProvider *provider,
                                   void *context) {
  if (!f) return;
  f->semantic_provider = provider;
  f->semantic_context = context;
  f->semantic_provider_pc24 = pc24 & 0xffffffu;
}

static void semantic_clear(SuperFx *f) {
  memset(&f->semantic_progress, 0, sizeof(f->semantic_progress));
  if (!f->semantic_job) return;
  SuperFxSemanticJob *job = f->semantic_job;
  job->preparing = false;
  memset(&job->result.r, 0, kSuperFxCoreStateBytes);
  memset(job->ram, 0, f->ram_size);
  memset(job->written, 0, f->ram_size);
}

bool superfx_semantic_progress_valid(const SuperFxSemanticProgress *p) {
  if (!p || p->active > 1u || p->entry_pc24 > 0xffffffu) return false;
  if (!p->active)
    return !p->before_stop_clocks && !p->stop_fetch_clocks;
  /* One fetch costs at most a cold sixteen-byte line plus a bus residual. */
  return p->before_stop_clocks <= INT64_MAX && p->stop_fetch_clocks &&
         p->stop_fetch_clocks <= 102u && !p->entry_pc24;
}

bool superfx_semantic_pending(const SuperFx *f) {
  return f && f->semantic_progress.active != 0;
}

SuperFxSemanticOutput *superfx_semantic_begin(SuperFx *f) {
#if !SNESRECOMP_SUPERFX_TASK_HLE
  (void)f;
  return NULL;
#else
  if (!f || !f->semantic_job || superfx_semantic_pending(f) ||
      !(f->sfr & (1u << 5)) || !f->semantic_progress.entry_pc24 ||
      f->semantic_progress.entry_pc24 != f->pipeline_pc) return NULL;
  SuperFxSemanticJob *job = f->semantic_job;
  if (job->preparing) return NULL;
  job->result = *f;
  memcpy(job->ram, f->ram, f->ram_size);
  memset(job->written, 0, f->ram_size);
  job->result.ram = job->ram;
  job->result.semantic_written = job->written;
  job->result.semantic_job = NULL;
  job->result.pc_hooks = NULL;
  job->result.pc_hook_count = job->result.pc_hook_cap = 0;
  job->result.presentation = NULL;
  job->preparing = true;
  return &job->output;
#endif
}

void superfx_semantic_store8(SuperFxSemanticOutput *out, uint32_t address,
                            uint8_t value) {
  if (!out || !out->core || !out->written || !out->core->ram_size) return;
  const uint32_t offset = address & out->core->ram_mask;
  out->core->ram[offset] = value;
  out->written[offset] = 1;
}

bool superfx_semantic_submit(SuperFx *f, uint64_t before_stop_clocks,
                            uint32_t stop_fetch_clocks) {
  SuperFxSemanticProgress progress;
  memset(&progress, 0, sizeof(progress));
  progress.before_stop_clocks = before_stop_clocks;
  progress.stop_fetch_clocks = stop_fetch_clocks;
  progress.active = 1;
  if (!f || !f->semantic_job || !f->semantic_job->preparing ||
      f->redirect_pending || !superfx_semantic_progress_valid(&progress)) return false;
  f->semantic_progress = progress;
  f->semantic_job->preparing = false;
  return true;
}

void superfx_semantic_decline(SuperFx *f) {
  if (f && !superfx_semantic_pending(f)) semantic_clear(f);
}

#ifndef SNESRECOMP_SUPERFX_IDLE_NATIVE
#define SNESRECOMP_SUPERFX_IDLE_NATIVE 0
#endif

enum { kSuperFxWsMaxExtra = 288, kSuperFxWsMaxWidth = 800 };

#if SNESRECOMP_PRIVATE_REVIEW
enum { kSfxHostNone, kSfxHostActive, kSfxHostOther, kSfxHostReplay };
/* One authoritative cart; private presentation copies do not inherit timers.
 * Keep this separate from SuperFx so source-level review flags cannot change
 * the struct ABI seen by a title or a serialized architectural range. */
static struct {
  SuperFx *owner;
  uint64_t (*clock_ns)(void);
  uint64_t pair_ns, sequence, span_sequence, span_start;
  uint32_t pc24, span_pc24;
  unsigned sync_depth, kind;
  bool valid, span_valid;
  SuperFxHostFrameCosts frame;
} s_host_cost;

static int host_entry(uint32_t pc24) {
  SuperFxHostFrameCosts *c = &s_host_cost.frame;
  for (uint32_t i = 0; i < c->entry_count; ++i)
    if (c->entries[i].pc24 == pc24) return (int)i;
  if (c->entry_count == kSuperFxHostCostEntries) return -1;
  c->entries[c->entry_count].pc24 = pc24;
  return (int)c->entry_count++;
}
static uint64_t host_clock(void) {
  ++s_host_cost.frame.clock_reads;
  return s_host_cost.clock_ns();
}
static void host_span(unsigned kind) {
  if (!s_host_cost.clock_ns) return;
  SuperFxHostFrameCosts *c = &s_host_cost.frame;
  if (s_host_cost.kind != kSfxHostNone) {
    const uint64_t raw = host_clock() - s_host_cost.span_start;
    const uint64_t ns = raw > s_host_cost.pair_ns ? raw - s_host_cost.pair_ns : 0;
    ++c->timed_spans;
    if (s_host_cost.kind == kSfxHostReplay) {
      c->replay_raw_ns += raw; c->replay_ns += ns; ++c->replay_batches;
    } else if (s_host_cost.kind == kSfxHostOther) {
      c->other_raw_ns += raw; c->other_ns += ns; ++c->other_batches;
    } else {
      c->raw_ns += raw; c->ns += ns;
      const bool matched = s_host_cost.span_valid && s_host_cost.valid &&
          s_host_cost.span_sequence == s_host_cost.sequence;
      if (!matched) {
        c->unmatched_raw_ns += raw; c->unmatched_ns += ns; ++c->unmatched_batches;
        if (s_host_cost.span_valid) ++c->identity_changes;
      } else {
        const int index = host_entry(s_host_cost.span_pc24);
        if (index < 0) {
          c->overflow_raw_ns += raw; c->overflow_ns += ns; ++c->overflow_batches;
        } else {
          SuperFxHostEntryCost *e = &c->entries[index];
          e->raw_ns += raw; e->ns += ns; ++e->batches;
        }
      }
    }
  }
  s_host_cost.kind = kind;
  if (kind != kSfxHostNone) {
    s_host_cost.span_sequence = s_host_cost.sequence;
    s_host_cost.span_pc24 = s_host_cost.pc24;
    s_host_cost.span_valid = s_host_cost.valid;
    s_host_cost.span_start = host_clock();
  }
}
void superfx_set_host_cost_clock(SuperFx *f, uint64_t (*clock_ns)(void),
                                uint64_t minimum_clock_pair_ns) {
  memset(&s_host_cost, 0, sizeof(s_host_cost));
  s_host_cost.owner = f;
  s_host_cost.clock_ns = f ? clock_ns : NULL;
  s_host_cost.pair_ns = minimum_clock_pair_ns;
}
void superfx_take_host_frame_costs(SuperFx *f, SuperFxHostFrameCosts *out) {
  memset(out, 0, sizeof(*out));
  if (!f || s_host_cost.owner != f) return;
  *out = s_host_cost.frame;
  out->clock_pair_ns = s_host_cost.pair_ns;
  memset(&s_host_cost.frame, 0, sizeof(s_host_cost.frame));
}
static void host_job_start(SuperFx *f, uint32_t pc24) {
  if (s_host_cost.owner != f || !s_host_cost.clock_ns) return;
  s_host_cost.valid = true;
  s_host_cost.pc24 = pc24;
  ++s_host_cost.sequence; ++s_host_cost.frame.starts;
  const int index = host_entry(pc24);
  if (index >= 0) ++s_host_cost.frame.entries[index].starts;
}
static void host_job_stop(SuperFx *f) {
  if (s_host_cost.owner != f || !s_host_cost.clock_ns) return;
  ++s_host_cost.frame.stops;
  if (s_host_cost.valid) {
    const int index = host_entry(s_host_cost.pc24);
    if (index >= 0) ++s_host_cost.frame.entries[index].stops;
  }
}
#endif

void superfx_state_restored(SuperFx *f) {
  if (f && f->semantic_job) {
    /* The pending result/progress was streamed. Discard only a transient
     * preparation, never a queued completion or its real-start latch. */
    f->semantic_job->preparing = false;
    f->semantic_job->result.rom = f->rom;
    f->semantic_job->result.ram = f->semantic_job->ram;
    f->semantic_job->result.semantic_written = f->semantic_job->written;
    f->semantic_job->result.rom_size = f->rom_size;
    f->semantic_job->result.rom_mask = f->rom_mask;
    f->semantic_job->result.ram_size = f->ram_size;
    f->semantic_job->result.ram_mask = f->ram_mask;
  }
#if SNESRECOMP_PRIVATE_REVIEW
  if (f && s_host_cost.owner == f) {
    s_host_cost.valid = false;
    ++s_host_cost.frame.identity_invalidations;
  }
#else
  (void)f;
#endif
}

void superfx_saveload(SuperFx *fx, SaveLoadInfo *sli) {
  /* ROM/RAM pointers precede r; diagnostics and private presentation replay
   * follow irq_pending. Neither belongs to the emulated GSU state. */
  _Static_assert(offsetof(SuperFx, instruction_count) - offsetof(SuperFx, r) == 696,
                 "Super FX state layout changed: bump RTL_SAV_VERSION");
  /* pipeline_pc is not in the saved range. A save must not touch it (a run
   * that snapshots every frame for rewind has to execute exactly like one
   * that does not), so it is rebuilt only when the call actually replaced the
   * state -- i.e. a load. A running core's pipeline byte came from R15-1 in
   * straight-line code; an idle core's is the post-STOP NOP. */
  uint8_t before[696];
  memcpy(before, &fx->r, sizeof(before));
  sli->func(sli, &fx->r, 696);
  if (memcmp(before, &fx->r, sizeof(before)) != 0) {
    fx->pipeline_pc = (fx->sfr & (1u << 5))
        ? (((uint32_t)fx->pbr << 16) | (uint16_t)(fx->r[15].data - 1u))
        : UINT32_MAX;
    fx->redirect_pending = false;
  }
  /* Fixed per-cart size keeps rewind/rollback snapshots stable across idle,
   * preparation and pending completion. SAVE is strictly a stream operation. */
  sli->func(sli, &fx->semantic_progress, sizeof(fx->semantic_progress));
  sli->func(sli, &fx->semantic_job->result.r, kSuperFxCoreStateBytes);
  sli->func(sli, fx->semantic_job->ram, fx->ram_size);
  sli->func(sli, fx->semantic_job->written, fx->ram_size);
}

typedef struct SuperFxPresentationReplay {
  SuperFx clone;
  uint8_t *ram;
  uint8_t bank;
  uint16_t address;
  bool active, pending;
  SuperFxReplayPrepare *prepare;
  SuperFxReplayComplete *complete;
  void *context;
} SuperFxPresentationReplay;

enum {
  SFR_Z = 1u << 1, SFR_CY = 1u << 2, SFR_S = 1u << 3,
  SFR_OV = 1u << 4, SFR_G = 1u << 5, SFR_R = 1u << 6,
  SFR_ALT1 = 1u << 8, SFR_ALT2 = 1u << 9, SFR_B = 1u << 12,
  SFR_IRQ = 1u << 15,
};

static bool bit(uint16_t v, unsigned b) { return (v >> b) & 1; }
static void flag(SuperFx *f, uint16_t m, bool v) {
  if (v) f->sfr |= m; else f->sfr &= (uint16_t)~m;
}
static uint16_t rv(SuperFx *f, unsigned n) { return f->r[n & 15].data; }
static void wr(SuperFx *f, unsigned n, uint32_t v) {
  f->r[n & 15].data = (uint16_t)v;
  f->r[n & 15].modified = true;
}
static uint16_t sr(SuperFx *f) { return rv(f, f->sreg); }
static void wd(SuperFx *f, uint32_t v) { wr(f, f->dreg, v); }
static unsigned alt(SuperFx *f) { return (f->sfr >> 8) & 3; }
static unsigned scmr_md(const SuperFx *f) { return f->scmr & 3; }
static unsigned scmr_ht(SuperFx *f) {
  return ((f->scmr >> 5) & 1) * 2 + ((f->scmr >> 2) & 1);
}
static bool scmr_ron(SuperFx *f) { return f->scmr & 0x10; }
static bool scmr_ran(SuperFx *f) { return f->scmr & 0x08; }

static void reset_prefix(SuperFx *f) {
  f->sfr &= (uint16_t)~(SFR_B | SFR_ALT1 | SFR_ALT2);
  f->sreg = f->dreg = 0;
}

static void step_clocks(SuperFx *f, unsigned clocks);
static void job_start(SuperFx *f);
static void job_stop(SuperFx *f);
static uint8_t gsu_read(const SuperFx *f, uint32_t address);
static void gsu_write(SuperFx *f, uint32_t address, uint8_t data);

static void step_clocks(SuperFx *f, unsigned clocks) {
  if (f->romcl) {
    unsigned n = clocks < f->romcl ? clocks : f->romcl;
    f->romcl -= n;
    if (!f->romcl) {
      f->sfr &= (uint16_t)~SFR_R;
      f->romdr = gsu_read(f, ((uint32_t)f->rombr << 16) | rv(f, 14));
    }
  }
  if (f->ramcl) {
    unsigned n = clocks < f->ramcl ? clocks : f->ramcl;
    f->ramcl -= n;
    if (!f->ramcl)
      gsu_write(f, 0x700000u + ((uint32_t)f->rambr << 16) + f->ramar,
                f->ramdr);
  }
  f->clock_credit -= clocks;
}

static uint8_t gsu_read(const SuperFx *f, uint32_t a) {
  if ((a & 0xc00000u) == 0) {
    uint32_t p = (((a & 0x3f0000u) >> 1) | (a & 0x7fffu)) & f->rom_mask;
    return f->rom[p];
  }
  if ((a & 0xe00000u) == 0x400000u)
    return f->rom[a & f->rom_mask];
  if ((a & 0xfe0000u) == 0x700000u)
    return f->ram[a & f->ram_mask];
  return 0;
}

uint8_t superfx_semantic_read8(const SuperFx *f, uint32_t address) {
  return f ? gsu_read(f, address) : 0;
}

static void gsu_write(SuperFx *f, uint32_t a, uint8_t v) {
  if ((a & 0xfe0000u) == 0x700000u) {
    const uint32_t at = a & f->ram_mask;
    f->ram[at] = v;
    if (f->semantic_written) f->semantic_written[at] = 1;
  }
}

void superfx_semantic_retire_inputs(SuperFxSemanticOutput *out) {
  if (!out || !out->core) return;
  SuperFx *f = out->core;
  if (f->ramcl && f->ram_size) {
    const uint32_t at = (((uint32_t)f->rambr << 16) + f->ramar) & f->ram_mask;
    /* This input store also retires on the live bus while the job waits.
     * Marking it in written[] would incorrectly issue it again at STOP. */
    f->ram[at] = f->ramdr;
    f->ramcl = 0;
  }
  if (f->romcl) {
    f->romdr = gsu_read(f, ((uint32_t)f->rombr << 16) | rv(f, 14));
    f->romcl = 0;
    f->sfr &= (uint16_t)~SFR_R;
  }
}

static void sync_rom(SuperFx *f) { if (f->romcl) step_clocks(f, f->romcl); }
static uint8_t read_rom_buffer(SuperFx *f) { sync_rom(f); return f->romdr; }
static void update_rom_buffer(SuperFx *f) {
  f->sfr |= SFR_R;
  f->romcl = f->clsr ? 5 : 6;
}
static void sync_ram(SuperFx *f) { if (f->ramcl) step_clocks(f, f->ramcl); }
static uint8_t read_ram_buffer(SuperFx *f, uint16_t a) {
  sync_ram(f);
  return gsu_read(f, 0x700000u + ((uint32_t)f->rambr << 16) + a);
}
static void write_ram_buffer(SuperFx *f, uint16_t a, uint8_t v) {
  sync_ram(f);
  f->ramcl = f->clsr ? 5 : 6;
  f->ramar = a;
  f->ramdr = v;
}

static void flush_cache(SuperFx *f) { memset(f->cache_valid, 0, sizeof(f->cache_valid)); }
static uint8_t read_cache(SuperFx *f, uint16_t a) {
  return f->cache[(uint16_t)(a + f->cbr) & 511];
}
static void write_cache(SuperFx *f, uint16_t a, uint8_t v) {
  a = (uint16_t)(a + f->cbr) & 511;
  f->cache[a] = v;
  if ((a & 15) == 15) f->cache_valid[a >> 4] = true;
}

static uint8_t read_opcode(SuperFx *f, uint16_t a) {
  uint16_t off = (uint16_t)(a - f->cbr);
  if (off < 512) {
    if (!f->cache_valid[off >> 4]) {
      uint16_t dp = off & 0xfff0;
      uint32_t sp = ((uint32_t)f->pbr << 16) | ((f->cbr + dp) & 0xfff0);
      for (unsigned n = 0; n < 16; n++) {
        step_clocks(f, f->clsr ? 5 : 6);
        f->cache[dp++] = gsu_read(f, sp++);
      }
      f->cache_valid[off >> 4] = true;
    } else step_clocks(f, f->clsr ? 1 : 2);
    return f->cache[off];
  }
  if (f->pbr <= 0x5f) {
    sync_rom(f);
    step_clocks(f, f->clsr ? 5 : 6);
    return gsu_read(f, ((uint32_t)f->pbr << 16) | a);
  }
  sync_ram(f);
  step_clocks(f, f->clsr ? 5 : 6);
  return gsu_read(f, ((uint32_t)f->pbr << 16) | a);
}

static uint8_t pipe(SuperFx *f) {
  uint8_t out = f->pipeline;
  wr(f, 15, rv(f, 15) + 1);
  f->pipeline_pc = ((uint32_t)f->pbr << 16) | rv(f, 15);
  f->pipeline = read_opcode(f, rv(f, 15));
  f->r[15].modified = false;
  return out;
}

static unsigned bpp(SuperFx *f) {
  static const uint8_t k[4] = {2, 4, 4, 8};
  return k[scmr_md(f)];
}
static uint32_t pixel_character(SuperFx *f, uint8_t x, uint8_t y) {
  switch ((f->por & 0x10) ? 3 : scmr_ht(f)) {
    case 0: return ((x & 0xf8) << 1) + ((y & 0xf8) >> 3);
    case 1: return ((x & 0xf8) << 1) + ((x & 0xf8) >> 1) + ((y & 0xf8) >> 3);
    case 2: return ((x & 0xf8) << 1) + (x & 0xf8) + ((y & 0xf8) >> 3);
    default:return ((y & 0x80) << 2) + ((x & 0x80) << 1) +
                  ((y & 0x78) << 1) + ((x & 0x78) >> 3);
  }
}
static uint32_t pixel_address(SuperFx *f, uint8_t x, uint8_t y) {
  return 0x700000u + pixel_character(f, x, y) * (bpp(f) << 3) +
         ((uint32_t)f->scbr << 10) + ((y & 7) * 2);
}
bool superfx_semantic_pack_indices(SuperFxSemanticOutput *out,
                                  const uint8_t *pixels, size_t pitch,
                                  unsigned width, unsigned height,
                                  unsigned origin_x, unsigned origin_y) {
  if (!out || !out->core || !pixels || !out->core->ram_size || pitch < width ||
      origin_x > 256u || origin_y > 256u || width > 256u - origin_x ||
      height > 256u - origin_y) return false;
  SuperFx *f = out->core;
  for (unsigned y = 0; y < height; ++y) {
    for (unsigned x = 0; x < width;) {
      const unsigned px = origin_x + x;
      const unsigned count = width - x < 8u - (px & 7u)
          ? width - x : 8u - (px & 7u);
      const uint32_t address = pixel_address(f, (uint8_t)px,
                                             (uint8_t)(origin_y + y));
      for (unsigned plane = 0; plane < bpp(f); ++plane) {
        uint8_t bits = 0, mask = 0;
        for (unsigned i = 0; i < count; ++i) {
          const unsigned bit = 7u - ((px + i) & 7u);
          mask |= (uint8_t)(1u << bit);
          bits |= (uint8_t)(((pixels[(size_t)y * pitch + x + i] >> plane) & 1u) << bit);
        }
        const uint32_t at = (address + ((plane >> 1) << 4) + (plane & 1u)) & f->ram_mask;
        superfx_semantic_store8(out, at, (f->ram[at] & (uint8_t)~mask) | bits);
      }
      x += count;
    }
  }
  return true;
}
static void flush_pixel(SuperFx *f, SuperFxPixelCache *p) {
  if (!p->bitpend) return;
  uint8_t x0 = (uint8_t)(p->offset << 3), y = (uint8_t)(p->offset >> 5);
  uint32_t a = pixel_address(f, x0, y);
  for (unsigned n = 0; n < bpp(f); n++) {
    uint32_t by = ((n >> 1) << 4) + (n & 1);
    uint8_t d = 0;
    for (unsigned x = 0; x < 8; x++) d |= ((p->data[x] >> n) & 1) << x;
    if (p->bitpend != 0xff) {
      step_clocks(f, f->clsr ? 5 : 6);
      d = (d & p->bitpend) | (gsu_read(f, a + by) & (uint8_t)~p->bitpend);
    }
    step_clocks(f, f->clsr ? 5 : 6);
    gsu_write(f, a + by, d);
  }
  p->bitpend = 0;
}
static uint8_t color(SuperFx *f, uint8_t s) {
  if (f->por & 4) return (f->colr & 0xf0) | (s >> 4);
  if (f->por & 8) return (f->colr & 0xf0) | (s & 15);
  return s;
}
static bool plot_transparent(const SuperFx *f) {
  if (!(f->por & 1)) {
    if (scmr_md(f) == 3) {
      if ((f->por & 8) ? !(f->colr & 15) : !f->colr) return true;
    } else if (!(f->colr & 15)) return true;
  }
  return false;
}

static uint8_t plot_color(const SuperFx *f, uint16_t x, uint8_t y) {
  uint8_t c = f->colr;
  if ((f->por & 2) && scmr_md(f) != 3) {
    if ((x ^ y) & 1) c >>= 4;
    c &= 15;
  }
  return c;
}

static void plot_native(SuperFx *f, uint8_t x, uint8_t y, uint8_t c) {
  uint16_t off = (uint16_t)((y << 5) + (x >> 3));
  if (off != f->pixel[0].offset) {
    flush_pixel(f, &f->pixel[1]);
    f->pixel[1] = f->pixel[0];
    f->pixel[0].bitpend = 0;
    f->pixel[0].offset = off;
  }
  x = (x & 7) ^ 7;
  f->pixel[0].data[x] = c;
  f->pixel[0].bitpend |= 1u << x;
  if (f->pixel[0].bitpend == 0xff) {
    flush_pixel(f, &f->pixel[1]);
    f->pixel[1] = f->pixel[0];
    f->pixel[0].bitpend = 0;
  }
}

static void plot(SuperFx *f, uint8_t x, uint8_t y) {
  if (plot_transparent(f)) return;
  plot_native(f, x, y, plot_color(f, x, y));
}

void superfx_semantic_plot(SuperFxSemanticOutput *out, uint8_t colr,
                          uint8_t x, uint8_t y) {
  if (!out || !out->core) return;
  out->core->colr = colr;
  plot(out->core, x, y);
}

static void enhanced_plot(SuperFx *f, uint16_t x, uint8_t y) {
  if (plot_transparent(f)) return;
  if (x < f->ws_width && y < f->ws_height) {
    const size_t offset = (size_t)y * f->ws_width + x;
    /* Preserve the native framebuffer's dither phase. The wider replay's
     * x=extra is the original viewport's x=0. */
    const uint8_t pixel = plot_color(f, (uint16_t)(x - f->ws_extra), y);
    f->ws_pixels[offset] = pixel;
    /* The PPU treats color index zero as transparent even when the GSU's POR
     * setting allowed PLOT to erase an older framebuffer pixel. */
    f->ws_valid[offset] = pixel != 0;
  }
}

static uint8_t rpix(SuperFx *f, uint8_t x, uint8_t y) {
  flush_pixel(f, &f->pixel[1]); flush_pixel(f, &f->pixel[0]);
  uint32_t a = pixel_address(f, x, y);
  uint8_t d = 0; x = (x & 7) ^ 7;
  for (unsigned n = 0; n < bpp(f); n++) {
    uint32_t by = ((n >> 1) << 4) + (n & 1);
    step_clocks(f, f->clsr ? 5 : 6);
    d |= ((gsu_read(f, a + by) >> x) & 1) << n;
  }
  return d;
}

uint8_t superfx_semantic_rpix(SuperFxSemanticOutput *out, uint8_t x, uint8_t y) {
  return out && out->core ? rpix(out->core, x, y) : 0;
}

static uint8_t enhanced_rpix(SuperFx *f, uint16_t x, uint8_t y) {
  return x < f->ws_width && y < f->ws_height
             ? f->ws_pixels[(size_t)y * f->ws_width + x]
             : 0;
}

static void set_sz(SuperFx *f, uint16_t v) {
  flag(f, SFR_S, v & 0x8000); flag(f, SFR_Z, v == 0);
}

static void instruction(SuperFx *f, uint8_t op) {
  unsigned n = op & 15, a = alt(f);
  if (op == 0x00) {
    if (f->presentation && f->presentation->active) {
      f->presentation->active = false;
      f->presentation->pending = true;
    }
    if (f->ws_render_active) {
      f->ws_render_active = false;
      if (f->enhancement_mode ==
          kSuperFxEnhancement_WidescreenLinearProjection)
        f->ws_replay_pending = true;
    }
    if (!(f->cfgr & 0x80)) { f->sfr |= SFR_IRQ; f->irq_pending = true; }
    job_stop(f);
    f->sfr &= (uint16_t)~SFR_G; f->pipeline = 1; f->pipeline_pc = UINT32_MAX;
    reset_prefix(f); return;
  }
  if (op == 0x01) { reset_prefix(f); return; }
  if (op == 0x02) {
    uint16_t c = rv(f,15) & 0xfff0; if (f->cbr != c) { f->cbr=c; flush_cache(f); }
    reset_prefix(f); return;
  }
  if (op == 0x03) { flag(f,SFR_CY,sr(f)&1); wd(f,sr(f)>>1); set_sz(f,rv(f,f->dreg)); reset_prefix(f); return; }
  if (op == 0x04) { bool c=sr(f)&0x8000; wd(f,(sr(f)<<1)|bit(f->sfr,2)); set_sz(f,rv(f,f->dreg)); flag(f,SFR_CY,c); reset_prefix(f); return; }
  if (op >= 0x05 && op <= 0x0f) {
    bool take = op==5 || (op==6 && bit(f->sfr,3)==bit(f->sfr,4)) ||
      (op==7 && bit(f->sfr,3)!=bit(f->sfr,4)) || (op==8 && !bit(f->sfr,1)) ||
      (op==9 && bit(f->sfr,1)) || (op==0x0a && !bit(f->sfr,3)) ||
      (op==0x0b && bit(f->sfr,3)) || (op==0x0c && !bit(f->sfr,2)) ||
      (op==0x0d && bit(f->sfr,2)) || (op==0x0e && !bit(f->sfr,4)) ||
      (op==0x0f && bit(f->sfr,4));
    int8_t d=(int8_t)pipe(f); if(take) wr(f,15,rv(f,15)+d); return;
  }
  if (op >= 0x10 && op <= 0x1f) { if (!(f->sfr&SFR_B)) f->dreg=n; else { wr(f,n,sr(f)); reset_prefix(f); } return; }
  if (op >= 0x20 && op <= 0x2f) { f->sreg=f->dreg=n; f->sfr|=SFR_B; return; }
  if (op >= 0x30 && op <= 0x3b) { f->ramaddr=rv(f,n); write_ram_buffer(f,f->ramaddr,(uint8_t)sr(f)); if(!(f->sfr&SFR_ALT1)) write_ram_buffer(f,f->ramaddr^1,(uint8_t)(sr(f)>>8)); reset_prefix(f); return; }
  if (op == 0x3c) { wr(f,12,rv(f,12)-1); set_sz(f,rv(f,12)); if(!bit(f->sfr,1)) wr(f,15,rv(f,13)); reset_prefix(f); return; }
  if (op == 0x3d) { f->sfr=(f->sfr&~SFR_B)|SFR_ALT1; return; }
  if (op == 0x3e) { f->sfr=(f->sfr&~SFR_B)|SFR_ALT2; return; }
  if (op == 0x3f) { f->sfr=(f->sfr&~SFR_B)|SFR_ALT1|SFR_ALT2; return; }
  if (op >= 0x40 && op <= 0x4b) { f->ramaddr=rv(f,n); uint16_t v=read_ram_buffer(f,f->ramaddr); if(!(f->sfr&SFR_ALT1)) v|=(uint16_t)read_ram_buffer(f,f->ramaddr^1)<<8; wd(f,v); reset_prefix(f); return; }
  if (op == 0x4c) {
    const bool enhanced_replay =
        f->ws_replay_mode &&
        f->enhancement_mode ==
            kSuperFxEnhancement_WidescreenLinearProjection;
    if (!(f->sfr & SFR_ALT1)) {
      if (enhanced_replay)
        enhanced_plot(f, rv(f, 1), (uint8_t)rv(f, 2));
      else
        plot(f, (uint8_t)rv(f, 1), (uint8_t)rv(f, 2));
      wr(f, 1, rv(f, 1) + 1);
    } else {
      const uint8_t pixel =
          enhanced_replay
              ? enhanced_rpix(f, rv(f, 1), (uint8_t)rv(f, 2))
              : rpix(f, (uint8_t)rv(f, 1), (uint8_t)rv(f, 2));
      wd(f, pixel);
      set_sz(f, rv(f, f->dreg));
    }
    reset_prefix(f);
    return;
  }
  if (op == 0x4d) { wd(f,(sr(f)>>8)|(sr(f)<<8)); set_sz(f,rv(f,f->dreg)); reset_prefix(f); return; }
  if (op == 0x4e) { if(!(f->sfr&SFR_ALT1)) f->colr=color(f,(uint8_t)sr(f)); else f->por=(uint8_t)sr(f)&0x1f; reset_prefix(f); return; }
  if (op == 0x4f) { wd(f,~sr(f)); set_sz(f,rv(f,f->dreg)); reset_prefix(f); return; }
  if (op >= 0x50 && op <= 0x5f) { uint16_t q=(f->sfr&SFR_ALT2)?n:rv(f,n); uint32_t z=(uint32_t)sr(f)+q+((f->sfr&SFR_ALT1)&&bit(f->sfr,2)); flag(f,SFR_OV,(~(sr(f)^q)&(q^z)&0x8000)!=0); flag(f,SFR_CY,z>=0x10000); wd(f,z); set_sz(f,rv(f,f->dreg)); reset_prefix(f); return; }
  if (op >= 0x60 && op <= 0x6f) { uint16_t q=(!(f->sfr&SFR_ALT2)||(f->sfr&SFR_ALT1))?rv(f,n):n; int32_t z=(int32_t)sr(f)-q-((!(f->sfr&SFR_ALT2)&&(f->sfr&SFR_ALT1)&&!bit(f->sfr,2))?1:0); flag(f,SFR_OV,((sr(f)^q)&(sr(f)^z)&0x8000)!=0); flag(f,SFR_CY,z>=0); flag(f,SFR_S,z&0x8000); flag(f,SFR_Z,(uint16_t)z==0); if(!(f->sfr&SFR_ALT2)||!(f->sfr&SFR_ALT1)) wd(f,z); reset_prefix(f); return; }
  if (op == 0x70) { wd(f,(rv(f,7)&0xff00)|(rv(f,8)>>8)); uint16_t v=rv(f,f->dreg); flag(f,SFR_OV,v&0xc0c0); flag(f,SFR_S,v&0x8080); flag(f,SFR_CY,v&0xe0e0); flag(f,SFR_Z,v&0xf0f0); reset_prefix(f); return; }
  if (op >= 0x71 && op <= 0x7f) { uint16_t q=(f->sfr&SFR_ALT2)?n:rv(f,n); wd(f,sr(f)&((f->sfr&SFR_ALT1)?~q:q)); set_sz(f,rv(f,f->dreg)); reset_prefix(f); return; }
  if (op >= 0x80 && op <= 0x8f) { uint16_t q=(f->sfr&SFR_ALT2)?n:rv(f,n); uint16_t z=(f->sfr&SFR_ALT1)?(uint8_t)sr(f)*(uint8_t)q:(int8_t)sr(f)*(int8_t)q; wd(f,z); set_sz(f,z); reset_prefix(f); if(!(f->cfgr&0x20)) step_clocks(f,f->clsr?1:2); return; }
  if (op == 0x90) { write_ram_buffer(f,f->ramaddr,(uint8_t)sr(f)); write_ram_buffer(f,f->ramaddr^1,(uint8_t)(sr(f)>>8)); reset_prefix(f); return; }
  if (op >= 0x91 && op <= 0x94) { wr(f,11,rv(f,15)+n); reset_prefix(f); return; }
  if (op == 0x95) { wd(f,(int8_t)sr(f)); set_sz(f,rv(f,f->dreg)); reset_prefix(f); return; }
  if (op == 0x96) { flag(f,SFR_CY,sr(f)&1); wd(f,(uint16_t)((int16_t)sr(f)>>1)+((f->sfr&SFR_ALT1)?((sr(f)+1)>>16):0)); set_sz(f,rv(f,f->dreg)); reset_prefix(f); return; }
  if (op == 0x97) { bool c=sr(f)&1; wd(f,(bit(f->sfr,2)<<15)|(sr(f)>>1)); set_sz(f,rv(f,f->dreg)); flag(f,SFR_CY,c); reset_prefix(f); return; }
  if (op >= 0x98 && op <= 0x9d) { if(!(f->sfr&SFR_ALT1)) wr(f,15,rv(f,n)); else { f->pbr=rv(f,n)&0x7f; wr(f,15,sr(f)); f->cbr=rv(f,15)&0xfff0; flush_cache(f); } reset_prefix(f); return; }
  if (op == 0x9e) { wd(f,sr(f)&0xff); flag(f,SFR_S,rv(f,f->dreg)&0x80); flag(f,SFR_Z,rv(f,f->dreg)==0); reset_prefix(f); return; }
  if (op == 0x9f) { int32_t z=(int16_t)sr(f)*(int16_t)rv(f,6); if(f->sfr&SFR_ALT1) wr(f,4,z); wd(f,z>>16); set_sz(f,rv(f,f->dreg)); flag(f,SFR_CY,z&0x8000); reset_prefix(f); step_clocks(f,((f->cfgr&0x20)?3:7)*(f->clsr?1:2)); return; }
  if (op >= 0xa0 && op <= 0xaf) { if(f->sfr&SFR_ALT1){ f->ramaddr=(uint16_t)pipe(f)<<1; wr(f,n,read_ram_buffer(f,f->ramaddr)|((uint16_t)read_ram_buffer(f,f->ramaddr^1)<<8)); } else if(f->sfr&SFR_ALT2){ f->ramaddr=(uint16_t)pipe(f)<<1; write_ram_buffer(f,f->ramaddr,(uint8_t)rv(f,n)); write_ram_buffer(f,f->ramaddr^1,(uint8_t)(rv(f,n)>>8)); } else wr(f,n,(int8_t)pipe(f)); reset_prefix(f); return; }
  if (op >= 0xb0 && op <= 0xbf) { if(!(f->sfr&SFR_B)) f->sreg=n; else { wd(f,rv(f,n)); flag(f,SFR_OV,rv(f,f->dreg)&0x80); set_sz(f,rv(f,f->dreg)); reset_prefix(f); } return; }
  if (op == 0xc0) { wd(f,sr(f)>>8); flag(f,SFR_S,rv(f,f->dreg)&0x80); flag(f,SFR_Z,rv(f,f->dreg)==0); reset_prefix(f); return; }
  if (op >= 0xc1 && op <= 0xcf) { uint16_t q=(f->sfr&SFR_ALT2)?n:rv(f,n); wd(f,(f->sfr&SFR_ALT1)?(sr(f)^q):(sr(f)|q)); set_sz(f,rv(f,f->dreg)); reset_prefix(f); return; }
  if (op >= 0xd0 && op <= 0xde) { wr(f,n,rv(f,n)+1); set_sz(f,rv(f,n)); reset_prefix(f); return; }
  if (op == 0xdf) { if(!(f->sfr&SFR_ALT2)) f->colr=color(f,read_rom_buffer(f)); else if(!(f->sfr&SFR_ALT1)){ sync_ram(f); f->rambr=sr(f)&1; } else { sync_rom(f); f->rombr=sr(f)&0x7f; } reset_prefix(f); return; }
  if (op >= 0xe0 && op <= 0xee) { wr(f,n,rv(f,n)-1); set_sz(f,rv(f,n)); reset_prefix(f); return; }
  if (op == 0xef) { uint8_t q=read_rom_buffer(f); switch(a){case 0:wd(f,q);break;case 1:wd(f,(q<<8)|(uint8_t)sr(f));break;case 2:wd(f,(sr(f)&0xff00)|q);break;default:wd(f,(int8_t)q);break;} reset_prefix(f); return; }
  if (op >= 0xf0) { if(f->sfr&SFR_ALT1){ f->ramaddr=pipe(f); f->ramaddr|=(uint16_t)pipe(f)<<8; wr(f,n,read_ram_buffer(f,f->ramaddr)|((uint16_t)read_ram_buffer(f,f->ramaddr^1)<<8)); } else if(f->sfr&SFR_ALT2){ f->ramaddr=pipe(f); f->ramaddr|=(uint16_t)pipe(f)<<8; write_ram_buffer(f,f->ramaddr,(uint8_t)rv(f,n)); write_ram_buffer(f,f->ramaddr^1,(uint8_t)(rv(f,n)>>8)); } else { uint8_t lo=pipe(f); wr(f,n,lo|((uint16_t)pipe(f)<<8)); } reset_prefix(f); return; }
}

struct SuperFxPcHookSlot {
  uint32_t pc24;
  SuperFxPcHook *hook;
  void *context;
};

/* Run the title hook for the instruction about to execute, if one is armed.
 * Returns true when the hook redirected: the pipeline then holds the
 * redirect target, R15 points past it, and the hooked opcode is dropped. */
static bool run_pc_hook(SuperFx *f) {
  const uint32_t pc = f->pipeline_pc;
  if (pc == UINT32_MAX) return false;
  for (unsigned i = 0; i < f->pc_hook_count; i++) {
    const struct SuperFxPcHookSlot *s = &f->pc_hooks[i];
    if (s->pc24 != pc) continue;
    f->redirect_pending = false;
    s->hook(f, pc, s->context);
    if (!f->redirect_pending) return false;
    f->redirect_pending = false;
    const uint16_t target = f->redirect_pc;
    f->pipeline_pc = ((uint32_t)f->pbr << 16) | target;
    f->pipeline = read_opcode(f, target);
    wr(f, 15, (uint16_t)(target + 1u));
    f->r[15].modified = false;
    return true;
  }
  return false;
}

bool superfx_set_pc_hook(SuperFx *f, uint32_t pc24, SuperFxPcHook *hook,
                         void *context) {
  if (!f) return false;
  pc24 &= 0xFFFFFFu;
  for (unsigned i = 0; i < f->pc_hook_count; i++) {
    if (f->pc_hooks[i].pc24 != pc24) continue;
    if (hook) {
      f->pc_hooks[i].hook = hook;
      f->pc_hooks[i].context = context;
    } else {
      f->pc_hooks[i] = f->pc_hooks[--f->pc_hook_count];
    }
    return true;
  }
  if (!hook) return true;
  if (f->pc_hook_count == f->pc_hook_cap) {
    unsigned cap = f->pc_hook_cap ? f->pc_hook_cap * 2u : 8u;
    struct SuperFxPcHookSlot *grown =
        realloc(f->pc_hooks, cap * sizeof(*grown));
    if (!grown) return false;
    f->pc_hooks = grown;
    f->pc_hook_cap = (uint16_t)cap;
  }
  f->pc_hooks[f->pc_hook_count++] =
      (struct SuperFxPcHookSlot){pc24, hook, context};
  return true;
}

void superfx_clear_pc_hooks(SuperFx *f) { if (f) f->pc_hook_count = 0; }
uint8_t superfx_ram_peek(const SuperFx *f, uint16_t address) {
  /* A GSU store completes a few clocks after the instruction that issued it
   * (write_ram_buffer); until then it lives in ramar/ramdr, and fx->ram still
   * holds the old byte. Only the most recent store can be pending. */
  if (f->ramcl && f->ramar == address) return f->ramdr;
  uint32_t a = ((uint32_t)(f->rambr & 1) << 16) | address;
  return f->ram[a & f->ram_mask];
}
uint16_t superfx_reg(const SuperFx *f, unsigned n) { return f->r[n & 15].data; }
void superfx_set_reg(SuperFx *f, unsigned n, uint16_t value) {
  f->r[n & 15].data = value;
  if ((n & 15) == 14) update_rom_buffer(f);
}
void superfx_hook_redirect(SuperFx *f, uint16_t address) {
  f->redirect_pending = true;
  f->redirect_pc = address;
}

static bool run_semantic_job(SuperFx *f) {
  if (!superfx_semantic_pending(f)) return false;
  SuperFxSemanticProgress *p = &f->semantic_progress;
  if (f->semantic_unpaced) {
    /* A private presentation result has no CPU status-read timeline. Retire
     * the same semantic result without running its replaced instructions. */
    f->clock_credit = p->before_stop_clocks < (uint64_t)INT64_MAX - 6u
        ? (int64_t)p->before_stop_clocks + 6 : INT64_MAX;
  }
  if (p->before_stop_clocks) {
    const uint64_t available = f->clock_credit > 0
        ? (uint64_t)f->clock_credit : 0;
    const uint64_t work = p->before_stop_clocks < available
        ? p->before_stop_clocks : available;
    /* step_clocks takes unsigned quanta; retain very large progress safely. */
    const unsigned quantum = work > UINT_MAX ? UINT_MAX : (unsigned)work;
    step_clocks(f, quantum);
    p->before_stop_clocks -= quantum;
    if (p->before_stop_clocks || f->clock_credit < 6) return true;
  }
  if (f->clock_credit < 6) return true;
  step_clocks(f, p->stop_fetch_clocks);
  SuperFxSemanticJob *job = f->semantic_job;
  for (uint32_t i = 0; i < f->ram_size; ++i)
    if (job->written[i]) f->ram[i] = job->ram[i];
  const uint64_t master = f->master_clock;
  const int64_t credit = f->clock_credit;
  /* These registers are CPU-owned: no GSU instruction can produce a new
   * value for them. A pending private result must not restore stale config,
   * nor resurrect an IRQ that a real CPU status read acknowledged. */
  const uint8_t bramr=f->bramr, scbr=f->scbr, scmr=f->scmr;
  const uint8_t cfgr=f->cfgr, clsr=f->clsr;
  const uint16_t live_irq=f->sfr&SFR_IRQ;
  const bool irq_pending=f->irq_pending;
  memcpy(&f->r, &job->result.r, kSuperFxCoreStateBytes);
  f->master_clock = master;
  f->clock_credit = credit;
  f->bramr=bramr;f->scbr=scbr;f->scmr=scmr;f->cfgr=cfgr;f->clsr=clsr;
  f->sfr=(uint16_t)((f->sfr&~SFR_IRQ)|live_irq);
  f->irq_pending=irq_pending;
  f->sfr |= SFR_G;
  /* Reuse the actual STOP ownership/IRQ path; do not execute a guest opcode
   * or count its final fetch as interpreted work. */
  instruction(f, 0x00);
  /* STOP's final forward fetch is already priced, but run_one normally
   * retires its R15 increment AFTER STOP/job_stop. Preserve both observed
   * addresses without executing/counting a reference instruction. */
  f->r[15].data = (uint16_t)(f->r[15].data + 1u);
  f->r[15].modified = false;
  semantic_clear(f);
  return true;
}

static void run_one(SuperFx *f) {
  if (!(f->sfr & SFR_G)) { step_clocks(f, 6); return; }
  if (run_semantic_job(f)) return;
  const uint32_t hook_pc = f->pipeline_pc;
  if (f->pc_hook_count && run_pc_hook(f)) {
    if (f->semantic_progress.entry_pc24 == hook_pc)
      f->semantic_progress.entry_pc24 = 0;
    s_superfx_native_hooks++;
    return;
  }
#if SNESRECOMP_SUPERFX_TASK_HLE
  if (f->semantic_provider &&
      f->pipeline_pc == f->semantic_provider_pc24 &&
      f->semantic_progress.entry_pc24 == f->pipeline_pc)
    f->semantic_provider(f, f->semantic_context);
#endif
  if (superfx_semantic_pending(f)) {
    ++s_superfx_native_hooks;
    (void)run_semantic_job(f);
    return;
  }
  if (f->semantic_progress.entry_pc24 == f->pipeline_pc)
    f->semantic_progress.entry_pc24 = 0;
  uint8_t op=f->pipeline;
  s_superfx_instructions++;
  ++f->instruction_count;
#if SNESRECOMP_DEBUG_RINGS
  uint64_t sequence=f->instruction_count;
  SuperFxTraceEntry *trace=&f->trace[sequence&255];
  trace->sequence=sequence;
  trace->r15=rv(f,15);
  trace->sfr=f->sfr;
  trace->pbr=f->pbr;
  trace->opcode=op;
#endif
  f->pipeline_pc=((uint32_t)f->pbr<<16)|rv(f,15);
  f->pipeline=read_opcode(f,rv(f,15));
  f->r[15].modified=false;
  instruction(f,op);
  if(f->r[14].modified){ f->r[14].modified=false; update_rom_buffer(f); }
  if(f->r[15].modified) f->r[15].modified=false; else wr(f,15,rv(f,15)+1), f->r[15].modified=false;
}

static bool render_widescreen_frame(SuperFx *f) {
  if (f->enhancement_mode !=
      kSuperFxEnhancement_WidescreenLinearProjection)
    return false;
  SuperFx clone;
  uint8_t *work_ram = (uint8_t *)malloc(f->ram_size);
  if (!work_ram) return false;

  memcpy(&clone, f->ws_task_state, sizeof(clone));
  memcpy(work_ram, f->ws_task_ram, f->ram_size);
  clone.ram = work_ram;
  /* Borrowed private cores never own the authoritative pending allocation. */
  clone.semantic_job = NULL;
  clone.semantic_written = NULL;
  clone.semantic_unpaced = true;
  if (!semantic_allocate(&clone)) { free(work_ram); return false; }
  clone.ws_pixels = f->ws_pixels;
  clone.ws_valid = f->ws_valid;
  clone.ws_width = f->ws_width;
  clone.ws_height = f->ws_height;
  clone.ws_extra = f->ws_extra;
  clone.ws_saved_center_x = f->ws_saved_center_x;
  clone.ws_saved_max_x = f->ws_saved_max_x;
  clone.ws_render_active = false;
  clone.ws_replay_pending = false;
  clone.ws_replay_mode = true;
  clone.pc_hook_count = 0;   /* a replay never runs title policy */
  for (unsigned i = 0; i < clone.ws_replay_zero_word_count; i++) {
    const unsigned address = clone.ws_replay_zero_words[i];
    if (address + 1u < clone.ram_size) {
      clone.ram[address] = 0;
      clone.ram[address + 1u] = 0;
    }
  }

  /* Materialize any pixels still in the task snapshot's two hardware caches
   * before using its framebuffer as the RPIX seed for the wider replay. */
  flush_pixel(&clone, &clone.pixel[1]);
  flush_pixel(&clone, &clone.pixel[0]);

  /* Seed the native picture at its matching location in the wide coordinate
   * system. It is intentionally not marked valid: only pixels actually
   * plotted by this replay may be composited into the new side columns. */
  const unsigned native_width = (unsigned)f->ws_saved_max_x + 1u;
  for (unsigned y = 0; y < f->ws_height; y++) {
    for (unsigned native_x = 0; native_x < native_width; native_x++) {
      const uint32_t a =
          pixel_address(&clone, (uint8_t)native_x, (uint8_t)y);
      const unsigned bit_index = (native_x & 7) ^ 7;
      uint8_t pixel = 0;
      for (unsigned n = 0; n < bpp(&clone); n++) {
        const uint32_t plane = ((n >> 1) << 4) + (n & 1);
        pixel |= ((gsu_read(&clone, a + plane) >> bit_index) & 1) << n;
      }
      f->ws_pixels[(size_t)y * f->ws_width + f->ws_extra + native_x] =
          pixel;
    }
  }

  /* One coherent camera spans the native framebuffer plus both margins.
   * Camera-bound objects therefore remain centered, while the game's own
   * polygon clipper receives the true output bounds instead of two shifted
   * 224-pixel substitutes. PLOT and RPIX use the linear host surface above,
   * avoiding the hardware framebuffer's 8-bit X/tile addressing limit. */
  const uint16_t center =
      (uint16_t)(f->ws_saved_center_x + f->ws_extra);
  const uint16_t max_x =
      (uint16_t)(f->ws_saved_max_x + 2u * f->ws_extra);
  clone.ram[f->ws_center_ram] = (uint8_t)center;
  clone.ram[f->ws_center_ram + 1] = (uint8_t)(center >> 8);
  clone.ram[f->ws_max_ram] = (uint8_t)max_x;
  clone.ram[f->ws_max_ram + 1] = (uint8_t)(max_x >> 8);

  unsigned guard = 0;
  while ((clone.sfr & SFR_G) && guard++ < 20000000)
    run_one(&clone);
  bool complete = !(clone.sfr & SFR_G);
  if (!complete)
    fprintf(stderr, "[superfx] widescreen replay exceeded guard\n");

  free(work_ram);
  semantic_free(&clone);
  return complete;
}

bool superfx_replay_snapshot(const SuperFx *source, uint8_t *private_ram,
                             SuperFx *result) {
  return superfx_replay_snapshot_with_hooks(source, private_ram, result, NULL, 0);
}

bool superfx_replay_snapshot_with_hooks(const SuperFx *source,
                                        uint8_t *private_ram, SuperFx *result,
                                        const SuperFxReplayPcHook *hooks,
                                        unsigned hook_count) {
  if (!source || !private_ram || !result || source == result ||
      private_ram == source->ram ||
      (hook_count && !hooks) || hook_count > UINT16_MAX ||
      source->enhancement_mode != kSuperFxEnhancement_PresentationReplay ||
      superfx_semantic_pending(source))
    return false;
  struct SuperFxPcHookSlot *private_hooks = NULL;
  if (hook_count) {
    private_hooks = malloc(hook_count * sizeof(*private_hooks));
    if (!private_hooks) return false;
    for (unsigned i = 0; i < hook_count; ++i) {
      if (!hooks[i].hook) { free(private_hooks); return false; }
      private_hooks[i] = (struct SuperFxPcHookSlot){
          hooks[i].pc24 & 0xFFFFFFu, hooks[i].hook, hooks[i].context};
    }
  }
#if SNESRECOMP_PRIVATE_REVIEW
  const unsigned prior_span = s_host_cost.kind;
  const bool time_replay = s_host_cost.clock_ns && prior_span != kSfxHostReplay;
  if (time_replay) host_span(kSfxHostReplay);
#endif
  *result = *source;
  result->ram = private_ram;
  result->semantic_job = NULL;
  result->semantic_written = NULL;
  result->semantic_unpaced = true;
  if (!semantic_allocate(result)) {
    free(private_hooks);
#if SNESRECOMP_PRIVATE_REVIEW
    if (time_replay) host_span(prior_span);
#endif
    return false;
  }
  result->presentation = NULL;
  result->enhancement_mode = kSuperFxEnhancement_None;
  result->ws_render_active = result->ws_replay_pending = result->ws_replay_mode = false;
  result->pc_hooks = private_hooks;
  result->pc_hook_count = result->pc_hook_cap = (uint16_t)hook_count;
  result->redirect_pending = false;
  unsigned guard = 0;
  while ((result->sfr & SFR_G) && guard++ < 20000000)
    run_one(result);
  free(result->pc_hooks);
  semantic_free(result);
  result->pc_hooks = NULL;
  result->pc_hook_count = result->pc_hook_cap = 0;
#if SNESRECOMP_PRIVATE_REVIEW
  if (time_replay) host_span(prior_span);
#endif
  return !(result->sfr & SFR_G);
}

static void finish_presentation_replay(SuperFx *f) {
  SuperFxPresentationReplay *p = f->presentation;
  p->pending = false;
  unsigned guard = 0;
  while ((p->clone.sfr & SFR_G) && guard++ < 20000000)
    run_one(&p->clone);
  if (p->complete)
    p->complete(p->context, (p->clone.sfr & SFR_G) ? NULL : &p->clone);
}

bool superfx_set_presentation_replay(SuperFx *f, uint8_t bank,
                                     uint16_t address,
                                     SuperFxReplayPrepare *prepare,
                                     SuperFxReplayComplete *complete,
                                     void *context) {
  if (!f || f->enhancement_mode != kSuperFxEnhancement_PresentationReplay)
    return false;
  if (!f->presentation) {
    SuperFxPresentationReplay *p = calloc(1, sizeof(*p));
    if (!p) return false;
    p->ram = malloc(f->ram_size);
    if (!p->ram) { free(p); return false; }
    f->presentation = p;
  }
  SuperFxPresentationReplay *p = f->presentation;
  if (p->bank != bank || p->address != address || p->prepare != prepare ||
      p->complete != complete || p->context != context)
    p->active = p->pending = false;
  p->bank = bank; p->address = address;
  p->prepare = prepare; p->complete = complete; p->context = context;
  return true;
}

static void finish_widescreen_replay(SuperFx *f) {
  f->ws_replay_pending = false;
  memset(f->ws_pixels, 0, (size_t)kSuperFxWsMaxWidth * 192);
  memset(f->ws_valid, 0, (size_t)kSuperFxWsMaxWidth * 192);
  f->ws_pending_ready = render_widescreen_frame(f);
}

SuperFx *superfx_create(uint8_t *rom, uint32_t rom_size, uint8_t *ram, uint32_t ram_size) {
  SuperFx *f=(SuperFx*)calloc(1,sizeof(*f)); if(!f) return NULL;
  f->rom=rom; f->rom_size=rom_size; f->rom_mask=rom_size-1;
  f->ram=ram; f->ram_size=ram_size; f->ram_mask=ram_size-1;
  superfx_reset(f);
  if (!semantic_allocate(f)) { free(f); return NULL; }
  return f;
}
void superfx_destroy(SuperFx *f) {
  if (!f) return;
#if SNESRECOMP_PRIVATE_REVIEW
  if (s_host_cost.owner == f) superfx_set_host_cost_clock(NULL, NULL, 0);
#endif
  free(f->ws_pixels);
  free(f->ws_valid);
  free(f->ws_present_pixels);
  free(f->ws_present_valid);
  free(f->ws_task_state);
  free(f->ws_task_ram);
  if (f->presentation) {
    semantic_free(&f->presentation->clone);
    free(f->presentation->ram);
    free(f->presentation);
  }
  free(f->pc_hooks);
  semantic_free(f);
  free(f);
}
void superfx_reset(SuperFx *f) {
  superfx_state_restored(f);
  semantic_clear(f);
  SuperFxSemanticJob *semantic_job = f->semantic_job;
  SuperFxSemanticProvider *semantic_provider = f->semantic_provider;
  void *semantic_context = f->semantic_context;
  uint32_t semantic_provider_pc24 = f->semantic_provider_pc24;
  /* PC hooks are host policy, not GSU state: they survive a reset. */
  struct SuperFxPcHookSlot *pc_hooks = f->pc_hooks;
  uint16_t pc_hook_count = f->pc_hook_count, pc_hook_cap = f->pc_hook_cap;
  uint8_t *rom=f->rom,*ram=f->ram; uint32_t rs=f->rom_size,rm=f->ram_size;
  uint8_t *ws_pixels=f->ws_pixels,*ws_valid=f->ws_valid;
  uint8_t *ws_present_pixels=f->ws_present_pixels;
  uint8_t *ws_present_valid=f->ws_present_valid;
  void *ws_task_state=f->ws_task_state; uint8_t *ws_task_ram=f->ws_task_ram;
  SuperFxEnhancementMode enhancement_mode=f->enhancement_mode;
  SuperFxPresentationReplay *presentation=f->presentation;
  uint16_t ws_extra=f->ws_extra;
  memset(f,0,sizeof(*f)); f->rom=rom;f->rom_size=rs;f->rom_mask=rs-1;f->ram=ram;f->ram_size=rm;f->ram_mask=rm-1;
  f->ws_pixels=ws_pixels;f->ws_valid=ws_valid;f->ws_task_state=ws_task_state;
  f->ws_present_pixels=ws_present_pixels;
  f->ws_present_valid=ws_present_valid;
  f->ws_task_ram=ws_task_ram;f->ws_extra=ws_extra;
  f->enhancement_mode=enhancement_mode;
  f->presentation=presentation;
  if (presentation) presentation->active=presentation->pending=false;
  f->vcr=4; f->pipeline=1; f->pixel[0].offset=f->pixel[1].offset=UINT16_MAX;
  f->pipeline_pc=UINT32_MAX;
  f->pc_hooks=pc_hooks; f->pc_hook_count=pc_hook_count; f->pc_hook_cap=pc_hook_cap;
  f->semantic_job = semantic_job;
  f->semantic_provider = semantic_provider;
  f->semantic_context = semantic_context;
  f->semantic_provider_pc24 = semantic_provider_pc24;
}
bool superfx_is_running(const SuperFx *f) { return f && (f->sfr & SFR_G) != 0; }

#define SUPERFX_JOB_CAP 4096u
static SuperFxJob s_jobs[SUPERFX_JOB_CAP];
static uint32_t s_job_head;   /* total jobs ever started */
static const SuperFx *s_job_owner;

static void job_start(SuperFx *f) {
  semantic_clear(f);
  f->semantic_progress.entry_pc24 = ((uint32_t)f->pbr << 16) | rv(f, 15);
  s_job_owner = f;
  SuperFxJob *j = &s_jobs[s_job_head++ & (SUPERFX_JOB_CAP - 1)];
  j->start_master = f->master_clock;
  j->stop_master = 0;
  j->pc24 = ((uint32_t)f->pbr << 16) | rv(f, 15);
#if SNESRECOMP_PRIVATE_REVIEW
  host_job_start(f, j->pc24);
#endif
}
static void job_stop(SuperFx *f) {
  /* Private presentation clones execute STOP too. Only the core that began
   * the recorded job may finish it; a replay must not truncate its timing. */
  if (!s_job_head || s_job_owner != f) return;
#if SNESRECOMP_PRIVATE_REVIEW
  host_job_stop(f);
#endif
  SuperFxJob *j = &s_jobs[(s_job_head - 1) & (SUPERFX_JOB_CAP - 1)];
  if (!j->stop_master)
    j->stop_master = f->master_clock - (uint64_t)(f->clock_credit > 0 ? f->clock_credit : 0);
}
int superfx_job_log(SuperFxJob *out, int cap) {
  uint32_t n = s_job_head < SUPERFX_JOB_CAP ? s_job_head : SUPERFX_JOB_CAP;
  if (cap < 0) cap = 0;
  if (n > (uint32_t)cap) n = (uint32_t)cap;
  for (uint32_t i = 0; i < n; i++)
    out[i] = s_jobs[(s_job_head - n + i) & (SUPERFX_JOB_CAP - 1)];
  return (int)n;
}

void superfx_sync(SuperFx *f, uint64_t master) {
  if(!f) return;
  if(master < f->master_clock){ f->master_clock=master; f->clock_credit=0; return; }
  f->clock_credit += (int64_t)(master-f->master_clock); f->master_clock=master;
#if SNESRECOMP_PRIVATE_REVIEW
  const bool observed = s_host_cost.owner == f && s_host_cost.clock_ns;
  const bool outer = observed && s_host_cost.sync_depth++ == 0;
  if (observed) {
    if (outer) {
      if (f->clock_credit >= 6) {
        ++s_host_cost.frame.timed_batches;
        host_span((f->sfr & SFR_G) ? kSfxHostActive : kSfxHostOther);
      }
    } else ++s_host_cost.frame.nested_batches;
  }
#endif
  /* Six clocks is the longest idle quantum and the normal uncached access. */
  unsigned guard=0; while(f->clock_credit>=6 && guard++<2000000) {
#if SNESRECOMP_SUPERFX_IDLE_NATIVE
    /* A stopped GSU has no observers between idle quanta. Retire buffered
     * accesses and pending replay callbacks through the scalar path first;
     * once empty, only clock credit changes. Count skipped quanta against
     * the same guard and retain the sub-six-clock remainder. */
    if (!(f->sfr & SFR_G) && !f->romcl && !f->ramcl &&
        !(f->presentation && f->presentation->pending) &&
        !f->ws_replay_pending) {
      int64_t quanta = f->clock_credit / 6;
      unsigned budget = 2000001u - guard;
      if (quanta > budget) quanta = budget;
      f->clock_credit -= quanta * 6;
      guard += (unsigned)quanta - 1u;
      continue;
    }
#endif
    run_one(f);
#if SNESRECOMP_PRIVATE_REVIEW
    /* The STOP instruction and its post-instruction bookkeeping belong to
     * the job; the stopped idle tail and private replays do not. */
    if (outer && s_host_cost.kind == kSfxHostActive && !(f->sfr & SFR_G))
      host_span(kSfxHostOther);
    const bool pending_replay = (f->presentation && f->presentation->pending) ||
                                f->ws_replay_pending;
    if (outer && pending_replay) host_span(kSfxHostReplay);
#endif
    if (f->presentation && f->presentation->pending)
      finish_presentation_replay(f);
    if (f->ws_replay_pending)
      finish_widescreen_replay(f);
#if SNESRECOMP_PRIVATE_REVIEW
    if (outer && pending_replay)
      host_span((f->sfr & SFR_G) ? kSfxHostActive : kSfxHostOther);
#endif
  }
#if SNESRECOMP_PRIVATE_REVIEW
  if (outer) host_span(kSfxHostNone);
  if (observed) --s_host_cost.sync_depth;
#endif
}

uint8_t superfx_cpu_read_io(SuperFx *f, uint16_t a) {
  a=0x3000|(a&0x3ff);
  if(a>=0x3100) return read_cache(f,a-0x3100);
  if(a<=0x301f) return (uint8_t)(rv(f,(a>>1)&15)>>((a&1)*8));
  switch(a){
    case 0x3030:return (uint8_t)f->sfr;
    case 0x3031:{uint8_t v=(uint8_t)(f->sfr>>8);f->sfr&=~SFR_IRQ;f->irq_pending=false;return v;}
    case 0x3034:return f->pbr; case 0x3036:return f->rombr; case 0x303b:return f->vcr;
    case 0x303c:return f->rambr; case 0x303e:return (uint8_t)f->cbr; case 0x303f:return (uint8_t)(f->cbr>>8);
    default:return 0;
  }
}
void superfx_cpu_write_io(SuperFx *f, uint16_t a, uint8_t v) {
  a=0x3000|(a&0x3ff);
  if(a>=0x3100){write_cache(f,a-0x3100,v);return;}
  if(a<=0x301f){unsigned n=(a>>1)&15;uint16_t q=rv(f,n);wr(f,n,(a&1)?((q&255)|(v<<8)):((q&0xff00)|v));if(n==14)update_rom_buffer(f);if(a==0x301f){
    f->ws_last_task=rv(f,15);
    f->sfr|=SFR_G;
    job_start(f);
    SuperFxPresentationReplay *p = f->presentation;
    if (f->enhancement_mode == kSuperFxEnhancement_PresentationReplay && p &&
        p->prepare && p->bank == f->pbr && p->address == rv(f,15)) {
      semantic_free(&p->clone);
      p->clone = *f;
      memcpy(p->ram, f->ram, f->ram_size);
      p->clone.ram = p->ram;
      p->clone.semantic_job = NULL;
      p->clone.semantic_written = NULL;
      p->clone.semantic_unpaced = true;
      if (!semantic_allocate(&p->clone)) {
        p->active = p->pending = false;
        fprintf(stderr, "[superfx] private semantic allocation failed\n");
        return;
      }
      p->clone.presentation = NULL;
      p->clone.enhancement_mode = kSuperFxEnhancement_None;
      p->clone.ws_render_active = p->clone.ws_replay_pending = false;
      p->clone.ws_replay_mode = false;
      p->clone.pc_hook_count = 0;
      p->active = p->prepare(p->context, f, p->ram);
      p->pending = false;
    }
    /* Snapshot the configured rendering task so presentation-only side
     * passes can replay it after the authoritative native pass. */
    if(f->enhancement_mode ==
           kSuperFxEnhancement_WidescreenLinearProjection &&
       f->ws_extra && f->pbr==f->ws_task_pbr &&
       rv(f,15)==f->ws_task_address && f->ws_pixels &&
       f->ws_task_state && f->ws_task_ram){
      f->ws_saved_center_x=f->ram[f->ws_center_ram]|
          ((uint16_t)f->ram[f->ws_center_ram+1]<<8);
      f->ws_saved_max_x=f->ram[f->ws_max_ram]|
          ((uint16_t)f->ram[f->ws_max_ram+1]<<8);
      unsigned base_width=(unsigned)f->ws_saved_max_x+1;
      unsigned width=base_width+2u*f->ws_extra;
      if(width<=kSuperFxWsMaxWidth &&
         f->ws_saved_center_x<=f->ws_saved_max_x){
        f->ws_width=(uint16_t)width;
        memcpy(f->ws_task_state,f,sizeof(*f));
        memcpy(f->ws_task_ram,f->ram,f->ram_size);
        /* Keep presenting the last completed wide frame while this native
         * task and its replay are in flight. */
        f->ws_render_active=true;
      }
    }
  }return;}
  switch(a){
    case 0x3030:{bool g=f->sfr&SFR_G;f->sfr=(f->sfr&0xff00)|v;if(g&&!(f->sfr&SFR_G)){f->cbr=0;flush_cache(f);semantic_clear(f);}
#if SNESRECOMP_PRIVATE_REVIEW
      /* A CPU GO toggle without the R15 start does not prove a new entry. */
      if (g != ((f->sfr & SFR_G) != 0)) superfx_state_restored(f);
#endif
    }break;
    case 0x3031:f->sfr=(f->sfr&0x00ff)|((uint16_t)v<<8);break;
    case 0x3033:f->bramr=v&1;break; case 0x3034:
      f->pbr=v&0x7f;flush_cache(f);
      if (superfx_semantic_pending(f)) {
        /* PBR is also GSU-writable, so preserve an actual CPU write in the
         * queued result rather than blindly retaining the old live bank. */
        f->semantic_job->result.pbr=f->pbr;
        flush_cache(&f->semantic_job->result);
      }
      break;
    case 0x3037:f->cfgr=v&0xa0;break; case 0x3038:f->scbr=v;break;
    case 0x3039:f->clsr=v&1;break; case 0x303a:f->scmr=v&0x3f;break;
  }
}
uint8_t superfx_cpu_read_rom(SuperFx *f,uint32_t a,uint8_t open){
  (void)open;
  if((f->sfr&SFR_G)&&scmr_ron(f)){static const uint8_t v[16]={0,1,0,1,4,1,0,1,0,1,8,1,0,1,12,1};return v[a&15];}
  return f->rom[a&f->rom_mask];
}
uint8_t superfx_cpu_read_ram(SuperFx *f,uint32_t a,uint8_t open){return ((f->sfr&SFR_G)&&scmr_ran(f))?open:f->ram[a&f->ram_mask];}
void superfx_cpu_write_ram(SuperFx *f,uint32_t a,uint8_t v){f->ram[a&f->ram_mask]=v;}

void superfx_set_enhancement_mode(SuperFx *f,
                                  SuperFxEnhancementMode mode) {
  if (!f) return;
  if (mode != kSuperFxEnhancement_None &&
      mode != kSuperFxEnhancement_WidescreenLinearProjection &&
      mode != kSuperFxEnhancement_PresentationReplay)
    mode = kSuperFxEnhancement_None;
  if (f->enhancement_mode == mode)
    return;

  f->enhancement_mode = mode;
  if (f->presentation)
    f->presentation->active = f->presentation->pending = false;
  f->ws_extra = 0;
  f->ws_width = 0;
  f->ws_height = 0;
  f->ws_render_active = false;
  f->ws_replay_pending = false;
  f->ws_replay_mode = false;
  f->ws_frame_ready = false;
  f->ws_pending_ready = false;
  f->ws_replay_zero_word_count = 0;
}

SuperFxEnhancementMode superfx_get_enhancement_mode(const SuperFx *f) {
  return f ? f->enhancement_mode : kSuperFxEnhancement_None;
}

void superfx_set_widescreen(SuperFx *f, uint16_t extra, uint8_t task_pbr,
                            uint16_t task_address, uint16_t center_x_ram,
                            uint16_t max_x_ram, uint8_t height) {
  if (!f) return;
  if (f->enhancement_mode !=
      kSuperFxEnhancement_WidescreenLinearProjection) {
    f->ws_extra = 0;
    return;
  }
  if (extra > kSuperFxWsMaxExtra) extra = kSuperFxWsMaxExtra;
  /* The architectural framebuffer persists until the game replaces it, so
   * its presentation-only wide replay must persist as well. Clearing this
   * on every host frame made objects disappear whenever RenderObjects did
   * not finish a fresh task between two adjacent PPU draws. */
  if (!extra || extra != f->ws_extra) {
    f->ws_frame_ready = false;
    f->ws_pending_ready = false;
  }
  if (!extra) {
    f->ws_render_active = false;
    f->ws_replay_pending = false;
    f->ws_replay_mode = false;
  }
  f->ws_extra = extra;
  f->ws_task_pbr = task_pbr;
  f->ws_task_address = task_address;
  f->ws_center_ram = center_x_ram;
  f->ws_max_ram = max_x_ram;
  f->ws_height = height > 192 ? 192 : height;
  if (extra && !f->ws_pixels) {
    f->ws_pixels =
        (uint8_t *)calloc((size_t)kSuperFxWsMaxWidth * 192, 1);
    f->ws_valid =
        (uint8_t *)calloc((size_t)kSuperFxWsMaxWidth * 192, 1);
    f->ws_present_pixels =
        (uint8_t *)calloc((size_t)kSuperFxWsMaxWidth * 192, 1);
    f->ws_present_valid =
        (uint8_t *)calloc((size_t)kSuperFxWsMaxWidth * 192, 1);
    f->ws_task_state = calloc(1, sizeof(*f));
    f->ws_task_ram = (uint8_t *)malloc(f->ram_size);
    if (!f->ws_pixels || !f->ws_valid || !f->ws_present_pixels ||
        !f->ws_present_valid || !f->ws_task_state || !f->ws_task_ram) {
      free(f->ws_pixels); free(f->ws_valid);
      free(f->ws_present_pixels); free(f->ws_present_valid);
      free(f->ws_task_state); free(f->ws_task_ram);
      f->ws_pixels = f->ws_valid = NULL;
      f->ws_present_pixels = f->ws_present_valid = NULL;
      f->ws_task_state = NULL; f->ws_task_ram = NULL;
      f->ws_extra = 0;
    }
  }
}

void superfx_set_widescreen_replay_zero_words(SuperFx *f,
                                              const uint16_t *ram_offsets,
                                              unsigned count) {
  if (!f) return;
  if (f->enhancement_mode !=
      kSuperFxEnhancement_WidescreenLinearProjection)
    count = 0;
  if (!ram_offsets) count = 0;
  if (count > 8) count = 8;
  f->ws_replay_zero_word_count = (uint8_t)count;
  if (count && ram_offsets)
    memcpy(f->ws_replay_zero_words, ram_offsets,
           count * sizeof(f->ws_replay_zero_words[0]));
}

bool superfx_get_widescreen_frame(const SuperFx *f, const uint8_t **pixels,
                                  const uint8_t **valid, unsigned *width,
                                  unsigned *height) {
  if (!f ||
      f->enhancement_mode !=
          kSuperFxEnhancement_WidescreenLinearProjection ||
      !f->ws_frame_ready || !f->ws_present_pixels ||
      !f->ws_present_valid) return false;
  if (pixels) *pixels = f->ws_present_pixels;
  if (valid) *valid = f->ws_present_valid;
  if (width) *width = f->ws_width;
  if (height) *height = f->ws_height;
  return true;
}

void superfx_latch_widescreen_frame(SuperFx *f) {
  if (!f ||
      f->enhancement_mode !=
          kSuperFxEnhancement_WidescreenLinearProjection ||
      !f->ws_pending_ready) return;
  uint8_t *pixels = f->ws_present_pixels;
  uint8_t *valid = f->ws_present_valid;
  f->ws_present_pixels = f->ws_pixels;
  f->ws_present_valid = f->ws_valid;
  f->ws_pixels = pixels;
  f->ws_valid = valid;
  f->ws_pending_ready = false;
  f->ws_frame_ready = true;
}
