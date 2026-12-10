#include "superfx_semantic_timing.h"
#include "superfx_starfox_hud.h"
#include "superfx_starfox_geometry.h"
#include "superfx_starfox_material.h"
#include "superfx_starfox_clip3d.h"
#include "superfx_starfox_clip_attr.h"

#include <limits.h>
#include <string.h>

/* Shared logical composition used by the whole semantic summaries below. */
static unsigned bus_cost(const SuperFxSemanticTiming *t);
static unsigned cache_cost(const SuperFxSemanticTiming *t);
static bool advance(SuperFxSemanticTiming *t, uint64_t clocks);
static bool fetch_span(SuperFxSemanticTiming *t, uint16_t address, unsigned bytes);
static void rebase_cache(SuperFxSemanticTiming *t, uint16_t address);
static bool fetch_line_count(SuperFxSemanticTiming *t, uint16_t line, uint64_t count);
static unsigned planes(const SuperFxSemanticTiming *t);
static bool flush_pixel(SuperFxSemanticTiming *t, unsigned which);
static bool plot_span(SuperFxSemanticTiming *t, unsigned x, uint8_t y, unsigned count);
static bool publish_word(SuperFxSemanticTiming *t);

/* Whole semantic original matrix operations. Actual enclosing CACHE84EE
 * prefetches84EF and therefore setsCBR84E0, NOT84F0. None of these callees
 * changes CBR; their entire source-code footprints are uncached.
 * UNBUILT, source-derived algebra only. */
static bool matrix_code_uncached(const SuperFxSemanticTiming *t,
                                 uint16_t first, uint16_t last) {
  const uint16_t a = (uint16_t)(first - t->cbr);
  const uint16_t b = (uint16_t)(last - t->cbr);
  /* Each bounded footprint does not wrapPC.
   * a>b means this span crossed the start of the current cache window. */
  return a >= 512u && b >= 512u && a <= b;
}

bool superfx_semantic_timing_create_object_matrix(SuperFxSemanticTiming *t) {
  if (!t || !t->valid || t->pbr != 1 ||
      !matrix_code_uncached(t, 0x829f, 0x83bf)) return false;
  const uint64_t d = bus_cost(t);
  const uint64_t multiply = ((t->cfgr & 0x20u) ? 3u : 7u) * cache_cost(t);
  /* Actual829F..83BF is289encoded bytes, straight-line through JMP R11/NOP.
   * Entry829F is already prefetched, leaving288source-byte fetches.
   *
   * 18long products:6sine-interpolation products,4temporary products,
   * 8matrix products. The source still runs all6fraction products when
   * object setup made their input fraction0; the host semantic output need
   * not calculate those zero products to preserve this logical cost.
   *
   * 28real R14 requests:18INCrements,3IWT R14 #4000,6lookup-address ADDs,
   * 1temporary T4 write. Every next UNCACHED code fetch synchronizes that
   * request BEFORE charging d, so each contributes one whole d with no
   * hidden overlap. The last request occurs long before return.
   *
   * Nine word publications each serialize low->high for d. Their remaining
   * high-byte request retires in the next d-cost code fetch, before a read.
   * Thus the whole operation is a closed form, not a code-byte walker. */
  if (!fetch_span(t, 0x82a0, 288) ||
      !advance(t, 37u * d + 18u * multiply)) return false;
  t->rombr = 0;
  t->rambr = 0;
  t->rom_wait = t->ram_wait = 0;
  return fetch_span(t, 0x85e6, 1);
}

bool superfx_semantic_timing_transpose_object_matrix(SuperFxSemanticTiming *t) {
  if (!t || !t->valid || t->pbr != 1 ||
      !matrix_code_uncached(t, 0x94fe, 0x952d)) return false;
  /* Actual48byte straight-line offdiagonal swaps:47remaining fetches,
   * six word publications, no ROM requests/products/CACHE. A d-cost fetch
   * separates stores and subsequent reads, retiring every high-byte wait. */
  if (!fetch_span(t, 0x94ff, 47) || !advance(t, 6u * bus_cost(t))) return false;
  t->ram_wait = t->rom_wait = 0;
  return fetch_span(t, 0x85ee, 1);
}

bool superfx_semantic_timing_multiply_object_matrix(SuperFxSemanticTiming *t,
                                                  uint16_t return_pc) {
  if (!t || !t->valid || t->pbr != 1 ||
      (return_pc != 0x8609 && return_pc != 0x8615) ||
      !matrix_code_uncached(t, 0x952e, 0x9629)) return false;
  const uint64_t d = bus_cost(t);
  const uint64_t multiply = ((t->cfgr & 0x20u) ? 3u : 7u) * cache_cost(t);
  /* Actual252byte straight-line3x3 composition, entered952Eprefetched:
   * 251remaining fetches,27long products,9word serializations. NoR14/CACHE.
   * Each output sums source-Q15-rounded products; timing does not execute
   * or reinterpret the original data path to determine these counts. */
  if (!fetch_span(t, 0x952f, 251) || !advance(t, 9u * d + 27u * multiply))
    return false;
  t->ram_wait = t->rom_wait = 0;
  return fetch_span(t, return_pc, 1);
}

/* Whole original fast endpoint8A4B ->8B57prefetched. Semantic inputs come
 * from the original ordered RAM batch, not generic9263 or host projection.
 * Include superfx_starfox_geometry.h. UNBUILT, private proposal for review. */
static bool fast_near_axis(SuperFxSemanticTiming *t, uint16_t base,
                           uint8_t branch) {
  const bool negative = (branch & 2u) != 0, clamped = (branch & 1u) != 0;
  if (!fetch_span(t, (uint16_t)(base + 1u), 4) ||
      !fetch_span(t, (uint16_t)(base + (negative ? 0x13u : 5u)), 1)) return false;
  if (negative) {
    if (!fetch_span(t, (uint16_t)(base + 0x14u), 7) ||
        !fetch_span(t, (uint16_t)(base + (clamped ? 0x1bu : 0x1eu)), 1)) return false;
    return !clamped || fetch_span(t, (uint16_t)(base + 0x1cu), 3);
  }
  if (!fetch_span(t, (uint16_t)(base + 6u), 7) ||
      !fetch_span(t, (uint16_t)(base + (clamped ? 0x0du : 0x1eu)), 1)) return false;
  return !clamped || (fetch_span(t, (uint16_t)(base + 0x0eu), 5) &&
                      fetch_span(t, (uint16_t)(base + 0x1eu), 1));
}

static bool fast_endpoint_point(SuperFxSemanticTiming *t,
                                const SuperFxStarFoxFastProjectedPoint *p,
                                bool last) {
  const uint64_t d = bus_cost(t);
  const uint64_t multiply = ((t->cfgr & 0x20u) ? 3u : 7u) * cache_cost(t);
  if (!fetch_span(t, 0x8a6c, 1) || !advance(t, t->ram_wait) ||
      !fetch_span(t, 0x8a6d, 22) ||
      !fetch_span(t, p->far_clamped ? 0x8a83 : 0x8a86, 1)) return false;
  if (p->far_clamped && !fetch_span(t, 0x8a84, 3)) return false;
  if (!fetch_span(t, 0x8a87, 6) ||
      !fetch_span(t, p->near_path ? 0x8a8d : 0x8a91, 1)) return false;
  if (p->near_path) {
    if (!fetch_span(t, 0x8a8e, 3) || !fetch_span(t, 0x8af5, 1) ||
        !fetch_span(t, 0x8af6, 4) ||
        !fetch_span(t, p->near_behind ? 0x8afa : 0x8b05, 1)) return false;
    if (p->near_behind && !fetch_span(t, 0x8afb, 11)) return false;
    if (!fetch_span(t, 0x8b06, 6) ||
        !fast_near_axis(t, 0x8b0b, p->near_x_case) ||
        !fast_near_axis(t, 0x8b29, p->near_y_case) ||
        !fetch_span(t, 0x8b48, 15) || !fetch_span(t, 0x8a91, 1)) return false;
  }
  if (!fetch_span(t, 0x8a92, 8)) return false;
  t->rom_wait = (uint32_t)d;
  if (!fetch_span(t, 0x8a9a, 2) || !advance(t, t->rom_wait) ||
      !fetch_span(t, 0x8a9c, 1)) return false;
  t->rom_wait = (uint32_t)d;
  if (!fetch_span(t, 0x8a9d, 3) || !advance(t, t->rom_wait) ||
      !fetch_span(t, 0x8aa0, 2)) return false;
  /* Actual WITH4/TO14 uses R14 as outcode temporary and issues a real
   * ROM request too; it retires concurrently during projection work. */
  t->rom_wait = (uint32_t)d;
  if (!fetch_span(t, 0x8aa2, 2) || !advance(t, multiply) ||
      !fetch_span(t, 0x8aa4, 8) || !publish_word(t) ||
      !fetch_span(t, 0x8aac, 4) || !advance(t, multiply) ||
      !fetch_span(t, 0x8ab0, 8) || !publish_word(t) ||
      !fetch_span(t, 0x8ab8, 3) ||
      !fetch_span(t, 0x8abb, 5) ||
      !fetch_span(t, p->x_outcode == 1 ? 0x8ac8 : 0x8ac0, 1)) return false;
  if (p->x_outcode == 1) {
    if (!fetch_span(t, 0x8ac9, 1)) return false;
  } else {
    if (!fetch_span(t, 0x8ac1, 6) ||
        !fetch_span(t, p->x_outcode == 2 ? 0x8ac7 : 0x8ac9, 1)) return false;
    if (p->x_outcode == 2 && !fetch_span(t, 0x8ac8, 2)) return false;
  }
  if (!fetch_span(t, 0x8aca, 3) ||
      !advance(t, (t->cfgr & 0x20u) ? 0 : cache_cost(t)) ||
      !fetch_span(t, 0x8acd, 4) ||
      !fetch_span(t, p->y_outcode == 1 ? 0x8ad9 : 0x8ad1, 1)) return false;
  if (p->y_outcode == 1) {
    if (!fetch_span(t, 0x8ada, 1)) return false;
  } else {
    if (!fetch_span(t, 0x8ad2, 6) ||
        !fetch_span(t, p->y_outcode == 2 ? 0x8ad8 : 0x8ada, 1)) return false;
    if (p->y_outcode == 2 && !fetch_span(t, 0x8ad9, 2)) return false;
  }
  return fetch_span(t, 0x8adb, 7) && publish_word(t) &&
      fetch_span(t, 0x8ae2, 5) && advance(t, t->ram_wait) &&
      fetch_span(t, 0x8ae7, 2) &&
      fetch_span(t, last ? 0x8ae9 : 0x8a6b, 1) && publish_word(t);
}

bool superfx_semantic_timing_project_fast_batch(
    SuperFxSemanticTiming *t, const SuperFxStarFoxFastProjectedPoint *points,
    uint32_t count, const SuperFxStarFoxFastBatchResult *result) {
  if (!t || !t->valid || t->pbr != 1 || !points || !result ||
      !count || count > 65536u || result->shape_bank > 0x7fu) return false;
  for (uint32_t i = 0; i < count; ++i) {
    const SuperFxStarFoxFastProjectedPoint *p = &points[i];
    if (p->near_x_case > 3 || p->near_y_case > 3 ||
        p->x_outcode > 2 || p->y_outcode > 2 ||
        (!p->near_path && (p->near_behind || p->near_x_case || p->near_y_case)))
      return false;
  }
  /* Original translations are captured before bank selection. Pending
   * stores from the point stream synchronize at the first LMS read. */
  if (!fetch_span(t, 0x8a4c, 3) || !advance(t, t->ram_wait) ||
      !fetch_span(t, 0x8a4f, 10) || !advance(t, t->rom_wait)) return false;
  t->rombr = 0x14;
  if (!fetch_span(t, 0x8a59, 4) || !publish_word(t) ||
      !fetch_span(t, 0x8a5d, 9) || !publish_word(t) ||
      !fetch_span(t, 0x8a66, 3) || !advance(t, t->ram_wait) ||
      !fetch_span(t, 0x8a69, 1)) return false;
  rebase_cache(t, 0x8a60);
  if (!fetch_span(t, 0x8a6a, 2)) return false;
  for (uint32_t i = 0; i < count; ++i)
    if (!fast_endpoint_point(t, &points[i], i + 1u == count)) return false;
  if (!fetch_span(t, 0x8aea, 3) || !advance(t, t->ram_wait) ||
      !fetch_span(t, 0x8aed, 2) || !advance(t, t->rom_wait)) return false;
  t->rombr = result->shape_bank;
  if (!fetch_span(t, 0x8aef, 3) || !advance(t, t->ram_wait)) return false;
  t->rom_wait = bus_cost(t);
  /* A hot8B57 line can retain d-4h of this final shape-pointer request;
   * a cold line fills before the following face-handoff observation. */
  return fetch_span(t, 0x8af2, 3) && fetch_span(t, 0x8b57, 1);
}

/* Whole original BSP collection and replay. Source-derived phase summaries;
 * no ISA execution or asset parser. The existing decoder supplies commands.
 * All list/stack accesses use live private RAM:0B02 overlaps projected
 * endpoints144+, and a replayed face may change a later list word or0056.
 * UNBUILT source proposal; include declarations in semantic_timing.h. */
typedef struct BspTimingContext {
  const SuperFxBspTimingCallbacks *cb;
  void *context;
  uint16_t sp;
  uint32_t remaining;
} BspTimingContext;

static bool bsp_store(SuperFxSemanticTiming *t, BspTimingContext *b,
                      uint16_t address, uint16_t value) {
  return publish_word(t) && b->cb->store_word(b->context, address, value);
}

static bool bsp_read(SuperFxSemanticTiming *t, BspTimingContext *b,
                     uint16_t address, uint16_t *value) {
  return advance(t, t->ram_wait) &&
      b->cb->read_word(b->context, address, value);
}

static bool bsp_push(SuperFxSemanticTiming *t, BspTimingContext *b,
                     uint16_t value) {
  if (!bsp_store(t, b, b->sp, value)) return false;
  b->sp = (uint16_t)(b->sp + 2u);
  return true;
}

static bool bsp_pop(SuperFxSemanticTiming *t, BspTimingContext *b,
                    uint16_t *value) {
  b->sp = (uint16_t)(b->sp - 2u);
  return bsp_read(t, b, b->sp, value);
}

/* entry is the already-prefetched plain POP_PC body. Return contents are
 * read from actual RAM; an unsupported modified continuation declines before
 * publication, rather than treating a saved expected word as authoritative. */
static bool bsp_return(SuperFxSemanticTiming *t, BspTimingContext *b,
                       uint16_t entry, uint16_t expected) {
  uint16_t actual;
  return fetch_span(t, (uint16_t)(entry + 1u), 4) &&
      bsp_pop(t, b, &actual) && actual == expected &&
      fetch_span(t, actual, 1);
}

/* Common original append:ALT1/LMS1 bspptr;STW1;INC1;INC1;
 * ALT2/SMS1 bspptr. Entry is8B96 (leaf) or8BEC (visible node). */
static bool bsp_append(SuperFxSemanticTiming *t, BspTimingContext *b,
                       uint16_t entry, uint16_t batch) {
  uint16_t pointer;
  return fetch_span(t, (uint16_t)(entry + 1u), 3) &&
      bsp_read(t, b, 0x0056, &pointer) &&
      fetch_span(t, (uint16_t)(entry + 4u), 1) &&
      bsp_store(t, b, pointer, batch) &&
      fetch_span(t, (uint16_t)(entry + 5u), 5) &&
      bsp_store(t, b, 0x0056, (uint16_t)(pointer + 2u));
}

static bool bsp_collect(SuperFxSemanticTiming *t, BspTimingContext *b,
                        uint16_t address, uint16_t consume,
                        uint16_t return_pc, unsigned depth) {
  /* Finite decoded-data/depth bounds protect host preparation. A decline is
   * a counted unsupported whole job; it is never a ban on writable mods. */
  if (depth > 64u) return false;
next_command:
  if (!b->remaining) return false;
  --b->remaining;
  SuperFxBspTimingCommand c;
  if (!b->cb->command(b->context, address, &c) ||
      !superfx_semantic_timing_shape_command(t, consume, c.opcode)) return false;
  const uint32_t d = bus_cost(t);
  switch (c.opcode) {
    case 0x00: {
      uint16_t actual;
      b->sp = (uint16_t)(b->sp - 2u);
      return b->cb->finish_pixels(b->context) &&
          b->cb->read_word(b->context, b->sp, &actual) && actual == return_pc &&
          superfx_semantic_timing_finish_object(t, actual);
    }
    case 0x40:
      return bsp_return(t, b, 0x8b9f, return_pc);
    case 0x48:
      return bsp_return(t, b, 0x86e7, return_pc);
    case 0x44:
      /* GETB low;INC14;ALT1/GETBH;ADD14. The high byte follows INC14. */
      if (!fetch_span(t, 0x8b92, 1) || !advance(t, t->rom_wait) ||
          !fetch_span(t, 0x8b93, 1)) return false;
      t->rom_wait = d;
      if (!fetch_span(t, 0x8b94, 2) || !advance(t, t->rom_wait) ||
          !fetch_span(t, 0x8b96, 1) ||
          !bsp_append(t, b, 0x8b96, c.face_batch)) return false;
      return bsp_return(t, b, 0x8b9f, return_pc);
    case 0x28:
      break;
    default:
      return false;
  }

  /* Shared node visibility-index read and LDB of the actual0E72 cache byte.
   * Its sign, supplied by the same live output path, selects both traversal
   * and this source phase. No host geometric visibility estimate is used. */
  if (!fetch_span(t, 0x8ba5, 1) || !advance(t, t->rom_wait) ||
      !fetch_span(t, 0x8ba6, 1)) return false;
  t->rom_wait = d;
  if (!fetch_span(t, 0x8ba7, 6) || !advance(t, t->ram_wait) ||
      !fetch_span(t, 0x8bad, 5) ||
      !fetch_span(t, c.visible ? 0x8bd0 : 0x8bb2, 1)) return false;

  if (!c.visible) {
    /* Preserve the alternate-slot cursor before optional alternate call. */
    if (!fetch_span(t, 0x8bb3, 1)) return false;
    t->rom_wait = d;
    if (!fetch_span(t, 0x8bb4, 1)) return false;
    t->rom_wait = d;
    if (!fetch_span(t, 0x8bb5, 2) ||
        !bsp_push(t, b, (uint16_t)(address + 4u)) ||
        !fetch_span(t, 0x8bb7, 3) || !advance(t, t->rom_wait) ||
        !fetch_span(t, 0x8bba, 3) ||
        !fetch_span(t, c.has_alternate ? 0x8bbd : 0x8bc8, 1)) return false;
    if (c.has_alternate) {
      if (!fetch_span(t, 0x8bbe, 2)) return false;
      t->rom_wait = d;
      if (!fetch_span(t, 0x8bc0, 4) || !bsp_push(t, b, 0x8bc7) ||
          !fetch_span(t, 0x8bc4, 2) ||
          !bsp_collect(t, b, c.alternate, 0x8bc5, 0x8bc7, depth + 1u) ||
          !fetch_span(t, 0x8bc8, 1)) return false;
      t->rom_wait = d; /* Returned INC14 is executed again. */
    }
    uint16_t alternate_slot;
    if (!fetch_span(t, 0x8bc9, 4) ||
        !bsp_pop(t, b, &alternate_slot)) return false;
    t->rom_wait = d; /* TO14/LDW overwrites the ROM cursor. */
    if (!fetch_span(t, 0x8bcd, 1)) return false;
    t->rom_wait = d; /* Skip alternate byte with INC14. */
    address = (uint16_t)(alternate_slot + 1u);
    consume = 0x8bcd;
    goto next_command; /* Source tail dispatch does not consume stack depth. */
  }

  /* Visible:fallthrough call, append own face pointer, alternate tailcall. */
  if (!fetch_span(t, 0x8bd1, 1) || !advance(t, t->rom_wait) ||
      !fetch_span(t, 0x8bd2, 1)) return false;
  t->rom_wait = d;
  if (!fetch_span(t, 0x8bd3, 2) || !advance(t, t->rom_wait) ||
      !fetch_span(t, 0x8bd5, 3)) return false;
  t->rom_wait = d;
  if (!fetch_span(t, 0x8bd8, 2) ||
      !bsp_push(t, b, (uint16_t)(address + 4u)) ||
      !fetch_span(t, 0x8bda, 3)) return false;
  t->rom_wait = d;
  if (!fetch_span(t, 0x8bdd, 2) || !bsp_push(t, b, c.face_batch) ||
      !fetch_span(t, 0x8bdf, 6) || !bsp_push(t, b, 0x8be8) ||
      !fetch_span(t, 0x8be5, 2) ||
      !bsp_collect(t, b, c.fallthrough, 0x8be6, 0x8be8, depth + 1u) ||
      !fetch_span(t, 0x8be9, 1)) return false;
  t->rom_wait = d; /* Returned INC14 is executed again. */
  uint16_t batch, alternate_slot;
  if (!fetch_span(t, 0x8bea, 3) || !bsp_pop(t, b, &batch) ||
      !bsp_append(t, b, 0x8bec, batch) ||
      !fetch_span(t, 0x8bf6, 4) ||
      !bsp_pop(t, b, &alternate_slot)) return false;
  /* The cached decoded alternate describes this exact source data slot.
   * If an aliased source write changed its saved cursor, that new data path
   * needs fresh decoding; never use the old has_alternate decision. */
  if (alternate_slot != (uint16_t)(address + 4u)) return false;
  t->rom_wait = d;
  if (!fetch_span(t, 0x8bfa, 1) || !advance(t, t->rom_wait) ||
      !fetch_span(t, 0x8bfb, 3) ||
      !fetch_span(t, c.has_alternate ? 0x8bfe : 0x8c03, 1)) return false;
  if (!c.has_alternate) return bsp_return(t, b, 0x8c03, return_pc);
  if (!fetch_span(t, 0x8bff, 2)) return false;
  t->rom_wait = d;
  address = c.alternate;
  consume = 0x8c00;
  goto next_command;
}

bool superfx_semantic_timing_bsp(
    SuperFxSemanticTiming *t, uint16_t root, uint16_t *stack_pointer,
    uint32_t command_budget, const SuperFxBspTimingCallbacks *cb, void *context) {
  if (!t || !t->valid || t->pbr != 1 || !stack_pointer || !command_budget ||
      !cb || !cb->command || !cb->read_word || !cb->store_word ||
      !cb->finish_pixels || !cb->face_batch) return false;
  BspTimingContext b = {cb, context, *stack_pointer, command_budget};
  if (!fetch_span(t, 0x8b82, 6) || !bsp_store(t, &b, 0x0056, 0x0b02) ||
      !fetch_span(t, 0x8b88, 4) || !bsp_push(t, &b, 0x8c08) ||
      !fetch_span(t, 0x8b8c, 3)) goto incomplete;
  rebase_cache(t, 0x8b80);
  if (!bsp_collect(t, &b, root, 0x8b8e, 0x8c08, 0) ||
      !fetch_span(t, 0x8c09, 4)) goto incomplete;
  uint16_t pointer;
  if (!bsp_read(t, &b, 0x0056, &pointer) ||
      !fetch_span(t, 0x8c0d, 1) || !bsp_store(t, &b, pointer, 0) ||
      !fetch_span(t, 0x8c0e, 6) ||
      !bsp_store(t, &b, 0x0056, 0x0b02)) goto incomplete;

  /* Replay reads the actual list afresh every iteration. This is essential
   * when face output/list/stack addresses alias; no immutable batch vector. */
  for (;;) {
    uint16_t batch;
    if (!b.remaining) goto incomplete;
    --b.remaining;
    if (!fetch_span(t, 0x8c14, 3) ||
        !bsp_read(t, &b, 0x0056, &pointer) ||
        !fetch_span(t, 0x8c17, 2) ||
        !bsp_read(t, &b, pointer, &batch)) goto incomplete;
    t->rom_wait = bus_cost(t); /* TO14/LDW1. */
    if (!fetch_span(t, 0x8c19, 5) ||
        !bsp_store(t, &b, 0x0056, (uint16_t)(pointer + 2u)) ||
        !fetch_span(t, 0x8c1e, 4) ||
        !fetch_span(t, batch ? 0x8c22 : 0x8c2d, 1)) goto incomplete;
    if (!batch) {
      uint16_t actual;
      if (!fetch_span(t, 0x8c2e, 3) ||
          !fetch_span(t, 0x8ebc, 1) ||
          !cb->finish_pixels(context)) goto incomplete;
      /* The BSP command's8C08 and replay8C29 returns are already popped.
       * The original object-stream marker8EBC remains:FinishModel performs
       * RPIX and returns to itself once before8456's final outer return. */
      b.sp = (uint16_t)(b.sp - 2u);
      if (!cb->read_word(context, b.sp, &actual) || actual != 0x8ebc ||
          !superfx_semantic_timing_finish_object(t, actual)) goto incomplete;
      *stack_pointer = b.sp;
      return true;
    }
    if (!fetch_span(t, 0x8c23, 3) || !bsp_push(t, &b, 0x8c29) ||
        !fetch_span(t, 0x8c26, 2)) goto incomplete;
    const uint64_t before = t->clocks;
    if (!cb->face_batch(context, t, batch, &b.sp) || !t->valid ||
        t->pbr != 1 || t->clocks <= before ||
        !fetch_span(t, 0x8c2a, 1)) goto incomplete;
    t->rom_wait = bus_cost(t); /* Returned INC14 executes again. */
    if (!fetch_span(t, 0x8c2b, 2) ||
        !fetch_span(t, 0x8c13, 1)) goto incomplete;
  }
incomplete:
  t->valid = false;
  return false;
}

/* Include superfx_starfox_material.h. Whole904F..9199 material operation,
 * not a descriptor/ISA interpreter. The existing semantic output supplies
 * nested animation selections and the final material/light branch.
 * UNBUILT source-derived closed forms, actual retail331-byte footprint. */
bool superfx_semantic_timing_material(
    SuperFxSemanticTiming *t, const SuperFxStarFoxMaterialStep *steps,
    uint32_t count, const SuperFxStarFoxMaterial *m, uint16_t return_pc) {
  if (!t || !t->valid || t->pbr != 1 || !m ||
      (return_pc != 0x8d59 && return_pc != 0x8f42 && return_pc != 0xcd06 &&
       return_pc != 0x8cd3) ||
      (m->direct_colour != (return_pc == 0xcd06)) ||
      m->shape_bank >= 0x40u ||
      !matrix_code_uncached(t, 0x904f, 0x9199)) return false;
  const bool shadow = !m->direct_colour && (m->source_flags & 0x2000u) &&
                      !(m->source_flags & 0x1000u);
  uint64_t bytes, requests, stores, products = 0;
  if (shadow) {
    if (count || m->kind != kSuperFxMaterialShadow) return false;
    /*38encoded prefix/shadow bytes +9common footer bytes. Final MOV14
     * issues one ROM request; two original word publications serialize. */
    bytes = 47; requests = 1; stores = 2;
  } else {
    if (!steps || !count || count > 32768u ||
        m->kind == kSuperFxMaterialShadow) return false;
    /* Common prefix13 or20, colour/table selection12, terminal descriptor
     * read/classification11, common footer9. Each animated descriptor adds
     * one complete34-byte selection (11+5+18), with three R14 requests:
     * descriptor highbyte, animation-count address, selected-frame address.
     * The final descriptor contributes one highbyte request; initial colour
     * table selection and final shape-pointer restoration contribute oneeach.
     * Actual frame values do not change this complete animation phase. */
    /* Direct9076 starts at ADD0 and has exactly11 source bytes through
     * the table-address ADD14 at9080. It omits904F's complete shadow test
     * AND9075's colour GETB. The shared descriptor/footer work is unchanged. */
    bytes = m->direct_colour ? 11u
        : ((m->source_flags & 0x2000u) ? 20u : 13u) + 12u;
    bytes += 11u + 9u;
    requests = 3; stores = 2;
    for (uint32_t i = 0; i + 1u < count; ++i) {
      if ((steps[i].descriptor & 0xc000u) != 0x8000u) return false;
      bytes += 34u;
      requests += 3u;
    }
    const uint16_t descriptor = steps[count - 1u].descriptor;
    if (descriptor != m->descriptor ||
        (descriptor & 0xc000u) == 0x8000u) return false;
    if ((descriptor & 0xc000u) == 0xc000u) {
      if (m->kind != kSuperFxMaterialSmooth) return false;
      bytes += 5u + 25u; /* second sign test + whole smooth publication */
    } else if (descriptor & 0x4000u) {
      if (m->kind != kSuperFxMaterialTexture ||
          m->high_texture_nibble != ((descriptor & 0x80u) != 0)) return false;
      /* Positive choice16 (includes DEC0), nibble test5, optional high mode6,
       * complete texture descriptor/data/bank/coordinates58. Seven R14
       * requests, four further word publications and one unsigned8 product. */
      bytes += 16u + 5u + 58u;
      requests += 7u; stores += 4u; products = 1;
      if (m->high_texture_nibble) { bytes += 6u; ++stores; }
    } else {
      bytes += 15u; /* positive untextured choice skips the DEC0 byte */
      const uint8_t type = (uint8_t)(descriptor >> 8);
      if (type == 63u) {
        if (m->kind != kSuperFxMaterialFlat) return false;
        bytes += 16u; /*9fixed test +4long branch +3COLR*/
      } else if (type == 62u) {
        if (m->kind != kSuperFxMaterialDepth) return false;
        bytes += 26u; /*9fixed test +5depth test +12depth lookup*/
        ++requests;
      } else {
        if (m->kind != kSuperFxMaterialDiffuse ||
            m->light_enabled != ((m->source_flags & 0x8000u) != 0)) return false;
        /*9fixed test +5depth test +4long branch +12light-enabled test. */
        bytes += 30u;
        if (!m->light_enabled) {
          bytes += 3u; /* source uses the type byte directly for COLR */
        } else {
          if (m->light_clamp < -1 || m->light_clamp > 1) return false;
          /* Whole shadetable/normal-dot body52, actual clamp5/7/9,
           * then13bytes of intensity-indexed lookup and bank selection.
           * Seven R14 requests:shadeptr/highbyte, source normalptr, three
           * normal advances, final shaded-colour pointer. Three signed8
           * products; no full-precision or host-normal lighting substitute. */
          bytes += 52u + (m->light_clamp < 0 ? 5u :
                          m->light_clamp > 0 ? 9u : 7u) + 13u;
          requests += 7u; products = 3;
        }
      }
    }
  }
  const uint64_t d = bus_cost(t);
  const uint64_t multiply = (t->cfgr & 0x20u) ? 0u : cache_cost(t);
  /* Every source fetch here is uncached. A newly issued R14 request is
   * synchronized by the next ROM code fetch, costing exactlyd beforethat
   * fetch. Word low->high serialization addsd; the subsequent code fetch
   * retires the pending highbyte before another publication/read. All source
   * stores are >=9uncached footer fetches before return, leaving no residual.
   * The entry904F byte was already prefetched, so bytes-1 remain here;
   * the actual caller fetch (possibly cached under BSP8B80) is separate. */
  if (!advance(t, t->rom_wait) ||
      !advance(t, (bytes - 1u + requests + stores) * d + products * multiply))
    goto incomplete;
  t->rom_wait = t->ram_wait = 0;
  t->rombr = m->shape_bank;
  t->colr = m->colr;
  t->por = m->por;
  if (!fetch_span(t, return_pc, 1)) goto incomplete;
  return true;
incomplete:
  t->valid = false;
  return false;
}

/* Include superfx_starfox_clip3d.h. Whole original9728 geometry controller;
 * selected source copies/edges/projections are chronological whole semantic
 * operations. No ISA or asset stream is interpreted by this timing model.
 * UNBUILT source proposal; outputs are generated separately on live RAM. */
static bool clip3d_load(SuperFxSemanticTiming *t, uint16_t base, bool increment) {
  return fetch_span(t, (uint16_t)(base + 1u), 2) &&
      advance(t, t->ram_wait) &&
      (!increment || fetch_span(t, (uint16_t)(base + 3u), 2));
}

static bool clip3d_store_point(SuperFxSemanticTiming *t, uint16_t base) {
  /* Three source FROM/STW/INC/INC words, with real pending serialization. */
  for (unsigned axis = 0; axis < 3; ++axis) {
    const uint16_t at = (uint16_t)(base + 4u * axis);
    if (!fetch_span(t, (uint16_t)(at + 1u), 2) || !publish_word(t) ||
        !fetch_span(t, (uint16_t)(at + 3u), 2)) return false;
  }
  return true;
}

static bool clip3d_count(SuperFxSemanticTiming *t, uint16_t base) {
  return fetch_span(t, (uint16_t)(base + 1u), 3) &&
      advance(t, t->ram_wait) &&
      fetch_span(t, (uint16_t)(base + 4u), 2) && publish_word(t);
}

static bool clip3d_jump(SuperFxSemanticTiming *t, uint16_t base, uint16_t target) {
  return fetch_span(t, (uint16_t)(base + 1u), 3) && fetch_span(t, target, 1);
}

static bool clip3d_line_call(SuperFxSemanticTiming *t, uint16_t link,
                             const SuperFxStarFoxLineClip3d *line) {
  SuperFxCameraWordPoint points[2] = {
    {line->before[0].x, line->before[0].y, line->before[0].z},
    {line->before[1].x, line->before[1].y, line->before[1].z}
  };
  int status;
  return fetch_span(t, (uint16_t)(link + 1u), 4) &&
      fetch_span(t, 0x966b, 1) &&
      superfx_semantic_timing_clip_line3d(t, points,
                                         (uint16_t)(link + 5u), &status) &&
      status == line->status;
}

static bool clip3d_return(SuperFxSemanticTiming *t, bool zero) {
  if (zero) return fetch_span(t, 0x9886, 5) && advance(t, t->ram_wait) &&
                   fetch_span(t, 0x8e6b, 1);
  return fetch_span(t, 0x987d, 4) && advance(t, t->ram_wait) &&
      fetch_span(t, 0x9881, 4) && advance(t, t->ram_wait) &&
      fetch_span(t, 0x8e6b, 1);
}

bool superfx_semantic_timing_clip3d(SuperFxSemanticTiming *t,
                                   const SuperFxStarFoxClip3d *c) {
  if (!t || !t->valid || t->pbr != 1 || !c || c->source_count < 2u ||
      c->source_count > kSuperFxClip3dMaxSourcePoints ||
      c->clipped_count > kSuperFxClip3dMaxOutputPoints ||
      c->line != (c->source_count == 2u) ||
      c->edge_count != (c->line ? 1u : c->source_count) ||
      c->project_count > c->clipped_count) return false;
  if (!fetch_span(t, 0x9729, 2) || !publish_word(t) ||
      !fetch_span(t, 0x972b, 7) || !advance(t, t->ram_wait) ||
      !fetch_span(t, 0x9732, 3) || !advance(t, t->ram_wait) ||
      !fetch_span(t, 0x9735, 3) || !advance(t, t->ram_wait) ||
      !fetch_span(t, 0x9738, 7)) goto incomplete;
  const uint64_t multiply = (t->cfgr & 0x20u) ? 0u : cache_cost(t);
  for (uint16_t i = 0; i < c->source_count; ++i) {
    if (!fetch_span(t, 0x973f, 1) || !advance(t, t->rom_wait) ||
        !fetch_span(t, 0x9740, 1)) goto incomplete;
    t->rom_wait = bus_cost(t);
    if (!fetch_span(t, 0x9741, 2) || !advance(t, multiply) ||
        !fetch_span(t, 0x9743, 6) || !advance(t, t->ram_wait) ||
        !fetch_span(t, 0x9749, 4) || !publish_word(t) ||
        !fetch_span(t, 0x974d, 3) || !advance(t, t->ram_wait) ||
        !fetch_span(t, 0x9750, 4) || !publish_word(t) ||
        !fetch_span(t, 0x9754, 3) || !advance(t, t->ram_wait) ||
        !fetch_span(t, 0x9757, 2) || !publish_word(t) ||
        !fetch_span(t, 0x9759, 2) ||
        !fetch_span(t, i + 1u == c->source_count ? 0x975b : 0x973e, 1))
      goto incomplete;
  }
  if (!fetch_span(t, 0x975c, 6) || !publish_word(t) ||
      !fetch_span(t, 0x9762, 11) ||
      !fetch_span(t, c->line ? 0x976d : 0x97a9, 1)) goto incomplete;
  if (c->line) {
    const SuperFxStarFoxClip3dEdge *e = &c->edges[0];
    if (!e->called || c->clipped_count != 2u || c->project_count != 2u)
      goto incomplete;
    for (unsigned word = 0; word < 6; ++word)
      if (!clip3d_load(t, (uint16_t)(0x976du + 4u * word), word != 5u))
        goto incomplete;
    if (!clip3d_line_call(t, 0x9783, &e->line)) goto incomplete;
    for (unsigned word = 0; word < 6; ++word) {
      const uint16_t at = (uint16_t)(0x9788u + 4u * word);
      if (!fetch_span(t, (uint16_t)(at + 1u), 2) || !publish_word(t) ||
          !fetch_span(t, (uint16_t)(at + 3u), 2)) goto incomplete;
    }
    if (!fetch_span(t, 0x97a1, 4) || !publish_word(t) ||
        !clip3d_jump(t, 0x97a5, 0x983b)) goto incomplete;
  } else {
    for (uint16_t i = 0; i < c->edge_count; ++i) {
      const SuperFxStarFoxClip3dEdge *e = &c->edges[i];
      const bool first = e->line.before[0].z < 0;
      const bool second = e->line.before[1].z < 0;
      if (e->wrapped != (i + 1u == c->edge_count) ||
          e->called != (first != second)) goto incomplete;
      for (unsigned axis = 0; axis < 3; ++axis)
        if (!clip3d_load(t, (uint16_t)(0x97a9u + 4u * axis), true)) goto incomplete;
      if (!fetch_span(t, 0x97b6, 5) ||
          !fetch_span(t, e->wrapped ? 0x97bb : 0x97be, 1) ||
          (e->wrapped && !fetch_span(t, 0x97bc, 3))) goto incomplete;
      for (unsigned axis = 0; axis < 3; ++axis)
        if (!clip3d_load(t, (uint16_t)(0x97beu + 4u * axis), axis != 2u))
          goto incomplete;
      if (!fetch_span(t, 0x97c9, 7) ||
          !fetch_span(t, first && second ? 0x97d0 : 0x97d4, 1)) goto incomplete;
      if (first && second) {
        if (!clip3d_jump(t, 0x97d0, 0x9827)) goto incomplete;
      } else {
        if (!fetch_span(t, 0x97d5, 4) ||
            !fetch_span(t, first ? 0x97d9 : 0x97dd, 1)) goto incomplete;
        if (first) {
          if (!clip3d_jump(t, 0x97d9, 0x9811) ||
              !clip3d_line_call(t, 0x9811, &e->line) ||
              !clip3d_store_point(t, 0x9816) || !clip3d_count(t, 0x9822))
            goto incomplete;
        } else {
          if (!clip3d_store_point(t, 0x97dd) || !clip3d_count(t, 0x97e9) ||
              !fetch_span(t, 0x97ef, 4) ||
              !fetch_span(t, second ? 0x97f7 : 0x97f3, 1)) goto incomplete;
          if (second) {
            if (!clip3d_line_call(t, 0x97f7, &e->line) ||
                !clip3d_store_point(t, 0x97fc) || !clip3d_count(t, 0x9808) ||
                !clip3d_jump(t, 0x980d, 0x9827)) goto incomplete;
          } else if (!clip3d_jump(t, 0x97f3, 0x9827)) goto incomplete;
        }
      }
      const bool last = i + 1u == c->edge_count;
      if (!fetch_span(t, 0x9828, 3) ||
          !fetch_span(t, last ? 0x982f : 0x982b, 1) ||
          (!last && !clip3d_jump(t, 0x982b, 0x97a9))) goto incomplete;
    }
    if (!fetch_span(t, 0x9830, 3) || !advance(t, t->ram_wait) ||
        !fetch_span(t, 0x9833, 4) ||
        !fetch_span(t, c->clipped_count >= 3u ? 0x983b : 0x9837, 1))
      goto incomplete;
    if (c->clipped_count < 3u) {
      if (c->project_count || c->returned_count ||
          !clip3d_jump(t, 0x9837, 0x9885) || !clip3d_return(t, true))
        goto incomplete;
      return true;
    }
  }
  if (c->project_count != c->clipped_count ||
      !fetch_span(t, 0x983c, 3) || !advance(t, t->ram_wait) ||
      !fetch_span(t, 0x983f, 6) || !publish_word(t) ||
      !fetch_span(t, 0x9845, 6)) goto incomplete;
  for (uint16_t i = 0; i < c->project_count; ++i) {
    const SuperFxStarFoxClip3dProjection *p = &c->projections[i];
    for (unsigned axis = 0; axis < 3; ++axis)
      if (!clip3d_load(t, (uint16_t)(0x984au + 4u * axis), true)) goto incomplete;
    const SuperFxProjectPointTimingInput input = {
      p->camera.x, p->camera.y, p->camera.z, p->vanish_x, p->vanish_y,
      p->bounds.left, p->bounds.right, p->bounds.top, p->bounds.bottom, 0x985b
    };
    if (!fetch_span(t, 0x9857, 4) || !fetch_span(t, 0x9263, 1) ||
        !superfx_semantic_timing_project_point(t, &input)) goto incomplete;
    for (unsigned axis = 0; axis < 2; ++axis) {
      const uint16_t at = (uint16_t)(0x985bu + 4u * axis);
      if (!fetch_span(t, (uint16_t)(at + 1u), 2) || !publish_word(t) ||
          !fetch_span(t, (uint16_t)(at + 3u), 2)) goto incomplete;
    }
    if (!fetch_span(t, 0x9864, 3) || !advance(t, t->ram_wait) ||
        !fetch_span(t, 0x9867, 2) || !publish_word(t) ||
        !fetch_span(t, 0x9869, 3) ||
        !fetch_span(t, i + 1u == c->project_count ? 0x986c : 0x984a, 1))
      goto incomplete;
  }
  const bool accepted = (c->aggregate_outcode & 0x0f00u) == 0x0f00u;
  if (c->returned_count != (accepted ? c->clipped_count : 0) ||
      !fetch_span(t, 0x986d, 3) || !advance(t, t->ram_wait) ||
      !fetch_span(t, 0x9870, 8) ||
      !fetch_span(t, accepted ? 0x987c : 0x9878, 1) ||
      (!accepted && !clip3d_jump(t, 0x9878, 0x9885)) ||
      !clip3d_return(t, !accepted)) goto incomplete;
  return true;
incomplete:
  t->valid = false;
  return false;
}

/* Include superfx_starfox_clip_attr.h. Whole original XYUV clip operation.
 * All four retail planes are enabled. Declared reference conditional source
 * is insufficient here; actual988B..9D39 bytes supply these closed forms.
 * UNBUILT source model, no ISA/data parser and no per-instruction walk. */
bool superfx_semantic_timing_clip_attr(
    SuperFxSemanticTiming *t, const SuperFxStarFoxAttrClipSummary *c,
    const SuperFxStarFoxAttrClipEdge *edges, uint32_t edge_count) {
  if (!t || !t->valid || t->pbr != 1 || !c || c->source_count > 63u ||
      c->phase_count > 4u || (edge_count && !edges) ||
      !matrix_code_uncached(t, 0x988b, 0x9d39)) return false;
  uint64_t bytes, stores, byte_products = 0, long_products = 0, divisions = 0;
  if (c->source_count < 3u) {
    if (c->phase_count || edge_count || c->returned_count) return false;
    /* Source push4, count test7, zero-branch4 and SUB0/POP/NOP6. */
    bytes = 21; stores = 1;
  } else {
    if (!c->phase_count) return false;
    /* Source push/count test11, then total-count publication3. */
    bytes = 14; stores = 2;
    uint32_t next_edge = 0;
    uint16_t input_count = c->source_count;
    for (unsigned plane = 0; plane < c->phase_count; ++plane) {
      const SuperFxStarFoxAttrClipPhase *p = &c->phases[plane];
      if (p->input_count != input_count || p->first_edge != next_edge ||
          p->edge_count != input_count || p->first_edge > edge_count ||
          p->edge_count > edge_count - p->first_edge) return false;
      /* First plane setup46; later setup48 includes restoration ADD#3.
       * SMS remaining +four-word closing-first-record copy =5stores.
       * Tail offset uses signed8(countlow)*8; its ONE original product runs
       * regardless of whether this data address aliases previous records. */
      bytes += plane ? 48u : 46u;
      stores += 5u;
      ++byte_products;
      for (uint32_t i = 0; i < p->edge_count; ++i) {
        const SuperFxStarFoxAttrClipEdge *e = &edges[p->first_edge + i];
        if (e->plane != plane || e->emits_first != e->first_inside ||
            e->intersects != (e->first_inside != e->second_inside)) return false;
        /* Whole pair load20, low-plane two8-byte comparisons or high-plane
         * two10-byte comparisons (each adds original SUB#1). Each inside
         * endpoint takes a source four-byte long branch. Equality therefore
         * stays inside the high plane, exactly as its actual output trace. */
        bytes += (plane & 1u) ? 40u : 36u;
        bytes += 4u * ((unsigned)e->first_inside + (unsigned)e->second_inside);
        if (!e->first_inside && !e->second_inside) {
          bytes += 9u; ++stores; /*decrementtotal5 +longbranch4*/
        } else if (e->first_inside && e->second_inside) {
          bytes += 23u; stores += 4u; /*whole original XYUV copy*/
        } else {
          if (e->first_inside) { bytes += 28u; stores += 5u; }
          /* Whole vertical intersection98, horizontal105. Both perform
           * three LMULT/divide operations. STW resets source prefixes, so
           * X clipping publishes boundX then default R0=calculated Y.
           * Horizontal also preserves divisor scratch0084 (one wordstore).
           * Later U/V operands come from live reads AFTER XY publication. */
          bytes += plane < 2u ? 98u : 105u;
          stores += plane < 2u ? 4u : 5u;
          long_products += 3u;
          divisions += 3u;
        }
        bytes += 8u + (i + 1u == p->edge_count ? 0u : 4u);
        ++stores; /*whole remaining-count decrement/branch tail*/
      }
      next_edge += p->edge_count;
      bytes += 8u; /*whole final total-count SUB#3/BPL test*/
      const bool last = plane + 1u == c->phase_count;
      if (p->output_count < 3u) {
        if (!last || c->returned_count) return false;
        bytes += 10u; /*longbranch4 +SUB0/POP/NOP6*/
      } else if (last) {
        if (c->phase_count != 4u || c->returned_count != p->output_count)
          return false;
        bytes += 7u; /*restore ADD#3 two +POP/NOPfive*/
      }
      input_count = p->output_count;
    }
    if (next_edge != edge_count) return false;
  }
  const uint64_t d = bus_cost(t), h = cache_cost(t);
  const uint64_t byte_multiply = (t->cfgr & 0x20u) ? 0u : h;
  const uint64_t long_multiply = ((t->cfgr & 0x20u) ? 3u : 7u) * h;
  /* No outer CACHE, R14 write, PLOT or ROMB exists in this bounded routine.
   * The whole outer footprint is uncached under the admitted entry CBR, and
   * every called814D CACHE leaves8140, also disjoint from this footprint.
   * Hence its work can be folded independently of the division sequence:
   * each source wordstore addsd low->high serialization; the following
   * uncached fetch retires its highbyte, before a read or another store.
   * All stores retire before the next call/return. No RAM/ROM residual is
   * hidden by this fold. Callee cache-line fills remain chronological below.
   * Entry988B and each division's caller-return byte are already fetched
   * outside the outer fold: subtract1+divisions, then price outer return. */
  if (!advance(t, t->rom_wait) ||
      !advance(t, (bytes - 1u - divisions + stores) * d +
                   byte_products * byte_multiply + long_products * long_multiply))
    goto incomplete;
  t->rom_wait = t->ram_wait = 0;
  static const uint16_t returns[4][3] = {
    {0x993a, 0x9962, 0x9981}, {0x9a5e, 0x9a86, 0x9aa5},
    {0x9b85, 0x9bac, 0x9bca}, {0x9cb0, 0x9cd7, 0x9cf5}
  };
  for (uint32_t i = 0; i < edge_count; ++i) {
    const SuperFxStarFoxAttrClipEdge *e = &edges[i];
    if (!e->intersects) continue;
    for (unsigned component = 0; component < 3; ++component)
      if (!fetch_span(t, 0x814d, 1) ||
          !superfx_semantic_timing_divide_signed(t, e->numerator[component],
                e->divisor[component], returns[e->plane][component]))
        goto incomplete;
  }
  if (!fetch_span(t, 0x8e9c, 1)) goto incomplete;
  return true;
incomplete:
  t->valid = false;
  return false;
}

static bool timing_hud_rotation(SuperFxSemanticTiming *t, uint16_t return_pc) {
  const uint64_t d = bus_cost(t);
  const uint64_t multiply = ((t->cfgr & 0x20u) ? 3u : 7u) * cache_cost(t);
  if (!fetch_span(t, 0x962b, 2) || !publish_word(t) ||
      !fetch_span(t, 0x962d, 7)) return false;
  t->rom_wait = (uint32_t)d;
  if (!fetch_span(t, 0x9634, 1) || !advance(t, t->rom_wait) ||
      !fetch_span(t, 0x9635, 7)) return false;
  t->rom_wait = (uint32_t)d;
  return fetch_span(t, 0x963c, 1) && advance(t, t->rom_wait) &&
      fetch_span(t, 0x963d, 8) && advance(t, multiply) &&
      fetch_span(t, 0x9645, 7) && advance(t, multiply) &&
      fetch_span(t, 0x964c, 12) && advance(t, multiply) &&
      fetch_span(t, 0x9658, 7) && advance(t, multiply) &&
      fetch_span(t, 0x965f, 12) && advance(t, t->ram_wait) &&
      fetch_span(t, return_pc, 1);
}

typedef struct HudLineTimingContext {
  SuperFxSemanticTiming *timing;
  bool x_major;
  uint32_t index, count;
} HudLineTimingContext;

static bool timing_hud_line_point(void *opaque, uint8_t x, uint8_t y,
                                  bool minor_step) {
  HudLineTimingContext *c = opaque;
  SuperFxSemanticTiming *t = c->timing;
  const bool last = c->index + 1u == c->count;
  if (c->x_major) {
    if (!fetch_span(t, 0xd8dd, 2) ||
        !fetch_span(t, minor_step ? 0xd8df : 0xd8e2, 1) ||
        !plot_span(t, x, y, 1)) return false;
    if (minor_step && !fetch_span(t, 0xd8e0, 3)) return false;
    if (!fetch_span(t, 0xd8e3, 4) ||
        !fetch_span(t, last ? 0xd8e7 : 0xd8dc, 1)) return false;
  } else {
    if (!fetch_span(t, 0xd8f5, 2) ||
        !fetch_span(t, minor_step ? 0xd8f7 : 0xd8fa, 1) ||
        !plot_span(t, x, y, 1)) return false;
    if (minor_step && !fetch_span(t, 0xd8f8, 3)) return false;
    if (!fetch_span(t, 0xd8fb, 4) ||
        !fetch_span(t, last ? 0xd8ff : 0xd8f4, 1)) return false;
  }
  ++c->index;
  return true;
}

static bool timing_hud_draw_line(SuperFxSemanticTiming *t,
                                 const SuperFxStarFoxHudLine *line,
                                 uint16_t return_pc) {
  uint16_t dx = (uint16_t)(line->x1 - line->x0);
  uint16_t dy = (uint16_t)(line->y1 - line->y0);
  const bool negative_x = (dx & 0x8000u) != 0;
  const bool negative_y = (dy & 0x8000u) != 0;
  if (negative_x) dx = (uint16_t)(0u - dx);
  if (negative_y) dy = (uint16_t)(0u - dy);
  const bool x_major = !((uint16_t)(dx - dy) & 0x8000u);
  const uint16_t encoded = (uint16_t)((x_major ? dx : dy) + 1u);
  if (!fetch_span(t, 0xd8b4, 2) || !publish_word(t) ||
      !fetch_span(t, 0xd8b6, 2) || !fetch_span(t, 0xd8b8, 1)) return false;
  rebase_cache(t, 0xd8b0);
  if (!fetch_span(t, 0xd8b9, 6) ||
      !fetch_span(t, negative_x ? 0xd8bf : 0xd8c4, 1)) return false;
  if (negative_x && !fetch_span(t, 0xd8c0, 5)) return false;
  if (!fetch_span(t, 0xd8c5, 6) ||
      !fetch_span(t, negative_y ? 0xd8cb : 0xd8d0, 1)) return false;
  if (negative_y && !fetch_span(t, 0xd8cc, 5)) return false;
  if (!fetch_span(t, 0xd8d1, 4) ||
      !fetch_span(t, x_major ? 0xd8d5 : 0xd8eb, 1) ||
      !fetch_span(t, x_major ? 0xd8d6 : 0xd8ec, x_major ? 7 : 9)) return false;
  HudLineTimingContext context = {t, x_major, 0, encoded ? encoded : 65536u};
  if (!superfx_starfox_hud_line_points(line, timing_hud_line_point, &context) ||
      context.index != context.count) return false;
  if (x_major &&
      (!fetch_span(t, 0xd8e8, 3) || !fetch_span(t, 0xd8ff, 1))) return false;
  return fetch_span(t, 0xd900, 4) && advance(t, t->ram_wait) &&
      fetch_span(t, return_pc, 1);
}

static bool timing_hud_line_pair(SuperFxSemanticTiming *t,
                                 const SuperFxStarFoxHudInputs *in,
                                 unsigned pair, uint16_t return_pc) {
  const SuperFxStarFoxHudLine *line = &in->lines[pair * 2u];
  if (!fetch_span(t, 0xd829, 2) || !publish_word(t) ||
      !fetch_span(t, 0xd82b, 6) || !advance(t, t->ram_wait)) return false;
  t->colr = line[0].colour;
  if (!fetch_span(t, 0xd831, 17) || !fetch_span(t, 0x962a, 1) ||
      !timing_hud_rotation(t, 0xd842) ||
      !fetch_span(t, 0xd843, 3) || !publish_word(t) ||
      !fetch_span(t, 0xd846, 3) || !publish_word(t) ||
      !fetch_span(t, 0xd849, 3) || !advance(t, t->ram_wait) ||
      !fetch_span(t, 0xd84c, 13) || !fetch_span(t, 0x962a, 1) ||
      !timing_hud_rotation(t, 0xd859) ||
      !fetch_span(t, 0xd85a, 3) || !publish_word(t) ||
      !fetch_span(t, 0xd85d, 3) || !publish_word(t) ||
      !fetch_span(t, 0xd860, 30) || !fetch_span(t, 0xd8b3, 1) ||
      !timing_hud_draw_line(t, &line[0], 0xd87e) ||
      !fetch_span(t, 0xd87f, 4) || !advance(t, t->ram_wait)) return false;
  t->colr = line[1].colour;
  return fetch_span(t, 0xd883, 43) && fetch_span(t, 0xd8b3, 1) &&
      timing_hud_draw_line(t, &line[1], 0xd8ae) &&
      fetch_span(t, 0xd8af, 4) && advance(t, t->ram_wait) &&
      fetch_span(t, return_pc, 1);
}

/* Whole four endpoint-word publications and original LINK/delay call.
 * Each fixed semantic parameter write has6contiguous code fetches. */
static bool timing_hud_make_line(SuperFxSemanticTiming *t,
                                 const SuperFxStarFoxHudInputs *in,
                                 unsigned pair, uint16_t start) {
  for (unsigned endpoint_word = 0; endpoint_word < 4; ++endpoint_word)
    if (!fetch_span(t, (uint16_t)(start + 1u + endpoint_word * 6u), 6) ||
        !publish_word(t)) return false;
  return fetch_span(t, (uint16_t)(start + 25u), 4) &&
      fetch_span(t, 0xd828, 1) &&
      timing_hud_line_pair(t, in, pair, (uint16_t)(start + 29u));
}

bool superfx_semantic_timing_hud(SuperFxSemanticTiming *t,
                                const SuperFxStarFoxHudInputs *in) {
  if (!t || !t->valid || t->pbr != 1 || !in) return false;
  if (!fetch_span(t, 0xd76c, 2) || !publish_word(t) ||
      !fetch_span(t, 0xd76e, 6) || !advance(t, t->ram_wait) ||
      !fetch_span(t, 0xd774, 4) ||
      !fetch_span(t, in->active ? 0xd77c : 0xd778, 1)) return false;
  if (!in->active) {
    if (!fetch_span(t, 0xd779, 3) || !fetch_span(t, 0xd823, 1)) return false;
  } else {
    if (!fetch_span(t, 0xd77d, 4) || !advance(t, t->rom_wait)) return false;
    t->rombr = 0;
    if (!fetch_span(t, 0xd781, 7) || !advance(t, t->ram_wait)) return false;
    t->por = 0;
    if (!fetch_span(t, 0xd788, 4) || !publish_word(t) ||
        !fetch_span(t, 0xd78c, 4) || !publish_word(t) ||
        !timing_hud_make_line(t, in, 0, 0xd78f) ||
        !fetch_span(t, 0xd7ad, 4) || !advance(t, t->ram_wait) ||
        !fetch_span(t, 0xd7b1, 5) ||
        !fetch_span(t, (in->flags_word & 1u) ? 0xd7b6 : 0xd7bc, 1)) return false;
    if ((in->flags_word & 1u) &&
        (!fetch_span(t, 0xd7b7, 6) || !publish_word(t))) return false;
    if (!fetch_span(t, 0xd7bd, 4) || !advance(t, t->ram_wait) ||
        !fetch_span(t, 0xd7c1, 5) ||
        !fetch_span(t, (in->flags_word & 2u) ? 0xd7c6 : 0xd7cc, 1)) return false;
    if ((in->flags_word & 2u) &&
        (!fetch_span(t, 0xd7c7, 6) || !publish_word(t))) return false;
    if (!timing_hud_make_line(t, in, 1, 0xd7cc) ||
        !timing_hud_make_line(t, in, 2, 0xd7e9) ||
        !timing_hud_make_line(t, in, 3, 0xd806)) return false;
  }
  return fetch_span(t, 0xd824, 4) && advance(t, t->ram_wait) &&
      fetch_span(t, 0xac85, 1);
}

static bool timing_hud_solid(SuperFxSemanticTiming *t, uint16_t x, uint16_t y,
                             uint16_t width, uint16_t height, uint8_t colour,
                             uint16_t return_address) {
  if (!fetch_span(t, 0xb054, 4) ||
      !fetch_span(t, width ? 0xb058 : 0xb06a, 1)) return false;
  t->colr = colour; /* COLOR is the width-branch delay, including width0 */
  if (width) {
    if (!fetch_span(t, 0xb059, 4) ||
        !fetch_span(t, height ? 0xb05d : 0xb06a, 1)) return false;
    if (height) {
      if (!fetch_span(t, 0xb05e, 1)) return false;
      rebase_cache(t, 0xb050);
      for (unsigned row = 0; row < height; ++row) {
        if (!fetch_span(t, 0xb05f, 4) ||
            !fetch_line_count(t, 0xb060, 2u * width) ||
            !plot_span(t, x, (uint8_t)(y + row), width) ||
            !fetch_span(t, 0xb065, 5) ||
            !fetch_span(t, row + 1u == height ? 0xb06a : 0xb05e, 1))
          return false;
      }
    }
  }
  return fetch_span(t, 0xb06b, 1) && fetch_span(t, return_address, 1);
}

static bool timing_hud_border(SuperFxSemanticTiming *t, uint16_t x, uint16_t y,
                              uint16_t width, uint16_t height, uint8_t colour,
                              uint16_t return_address) {
  /* All callers supply nonzero width and height>=6. The general zero-count
   * hardware LOOP contract is not silently interpreted as an empty border. */
  if (!width || height < 3 || x + width > 256u || y + height > 256u) return false;
  if (!fetch_span(t, 0xb06d, 1)) return false;
  rebase_cache(t, 0xb060);
  t->colr = colour;
  if (!fetch_span(t, 0xb06e, 5) ||
      !fetch_line_count(t, 0xb070, 2u * width) ||
      !plot_span(t, x, (uint8_t)y, width) ||
      !fetch_span(t, 0xb075, 6)) return false;
  for (unsigned row = 1; row + 1u < height; ++row) {
    if (!fetch_span(t, 0xb07b, 4) ||
        !plot_span(t, x, (uint8_t)(y + row), 1) ||
        !fetch_span(t, 0xb07f, 5) ||
        !fetch_span(t, row + 2u == height ? 0xb084 : 0xb07a, 1) ||
        !plot_span(t, x + width - 1u, (uint8_t)(y + row), 1)) return false;
  }
  return fetch_span(t, 0xb085, 7) &&
      fetch_line_count(t, 0xb080, 2u * width) &&
      plot_span(t, x, (uint8_t)(y + height - 1u), width) &&
      fetch_span(t, 0xb08e, 1) && fetch_span(t, return_address, 1);
}

bool superfx_semantic_timing_boost_meter(
    SuperFxSemanticTiming *t, const SuperFxStarFoxMeterInputs *in) {
  if (!t || !t->valid || t->pbr != 1 || !in) return false;
  if (!fetch_span(t, 0xaf82, 2) || !publish_word(t) ||
      !fetch_span(t, 0xaf84, 18) || !fetch_span(t, 0xb06c, 1) ||
      !timing_hud_border(t, 176, 176, 40, 8, 13, 0xaf96) ||
      !fetch_span(t, 0xaf97, 3) || !advance(t, t->ram_wait) ||
      !fetch_span(t, 0xaf9a, 8) ||
      !fetch_span(t, in->boost > 36 ? 0xafa2 : 0xafa4, 1)) return false;
  if (in->boost > 36 && !fetch_span(t, 0xafa3, 2)) return false;
  const uint16_t width = in->boost > 36 ? 36 : in->boost;
  return fetch_span(t, 0xafa5, 14) && fetch_span(t, 0xb053, 1) &&
      timing_hud_solid(t, 178, 178, width, 4, 7, 0xafb3) &&
      fetch_span(t, 0xafb4, 4) && advance(t, t->ram_wait) &&
      fetch_span(t, 0xac76, 1);
}

bool superfx_semantic_timing_damage_meter(
    SuperFxSemanticTiming *t, const SuperFxStarFoxMeterInputs *in) {
  if (!t || !t->valid || t->pbr != 1 || !in) return false;
  if (!fetch_span(t, 0xafb9, 2) || !publish_word(t) ||
      !fetch_span(t, 0xafbb, 17) || !fetch_span(t, 0xb06c, 1) ||
      !timing_hud_border(t, 8, 176, 40, 8, 13, 0xafcc) ||
      !fetch_span(t, 0xafcd, 3) || !advance(t, t->ram_wait) ||
      !fetch_span(t, 0xafd0, 8) ||
      !fetch_span(t, in->damage > 36 ? 0xafd8 : 0xafda, 1)) return false;
  if (in->damage > 36 && !fetch_span(t, 0xafd9, 2)) return false;
  const uint16_t width = in->damage > 36 ? 36 : in->damage;
  return fetch_span(t, 0xafdb, 13) && fetch_span(t, 0xb053, 1) &&
      timing_hud_solid(t, 10, 178, width, 4, 4, 0xafe8) &&
      fetch_span(t, 0xafe9, 4) && advance(t, t->ram_wait) &&
      fetch_span(t, 0xac7b, 1);
}

bool superfx_semantic_timing_boss_meter(
    SuperFxSemanticTiming *t, const SuperFxStarFoxMeterInputs *in) {
  if (!t || !t->valid || t->pbr != 1 || !in) return false;
  if (!fetch_span(t, 0xafee, 2) || !publish_word(t) ||
      !fetch_span(t, 0xaff0, 5) || !advance(t, t->ram_wait) ||
      !fetch_span(t, 0xaff5, 7) || !advance(t, t->ram_wait) ||
      !fetch_span(t, 0xaffc, 5) ||
      !fetch_span(t, in->boss_clamped ? 0xb001 : 0xb006, 1)) return false;
  if (in->boss_clamped &&
      (!fetch_span(t, 0xb002, 5) || !publish_word(t))) return false;
  if (!fetch_span(t, 0xb007, 3) || !advance(t, t->ram_wait) ||
      !fetch_span(t, 0xb00a, 4) ||
      !fetch_span(t, in->boss_max ? 0xb00e : 0xb04a, 1)) return false;
  if (in->boss_max) {
    const bool half = in->boss_max >= 128;
    if (!fetch_span(t, 0xb00f, 2) ||
        !fetch_span(t, half ? 0xb011 : 0xb013, 1)) return false;
    if (half && !fetch_span(t, 0xb012, 2)) return false;
    const uint16_t width = (half ? in->boss_max >> 1 : in->boss_max) + 4u;
    const uint16_t x = 222u - width;
    if (!fetch_span(t, 0xb014, 23) || !fetch_span(t, 0xb06c, 1) ||
        !timing_hud_border(t, x, 2, width, 6, 14, 0xb02b) ||
        !fetch_span(t, 0xb02c, 11) || !advance(t, t->ram_wait) ||
        !fetch_span(t, 0xb037, 5) || !advance(t, t->ram_wait) ||
        !fetch_span(t, 0xb03c, 3) ||
        !fetch_span(t, half ? 0xb03f : 0xb041, 1)) return false;
    if (half && !fetch_span(t, 0xb040, 2)) return false;
    const uint16_t value = in->boss_clamped ? 0 : in->boss_current;
    if (!fetch_span(t, 0xb042, 8) || !fetch_span(t, 0xb053, 1) ||
        !timing_hud_solid(t, x + 2u, 4, half ? value >> 1 : value,
                          2, 2, 0xb04a)) return false;
  }
  return fetch_span(t, 0xb04b, 4) && publish_word(t) &&
      fetch_span(t, 0xb04f, 4) && advance(t, t->ram_wait) &&
      fetch_span(t, 0xac80, 1);
}

static unsigned bus_cost(const SuperFxSemanticTiming *t) {
  return t->clsr ? 5u : 6u;
}

static unsigned cache_cost(const SuperFxSemanticTiming *t) {
  return t->clsr ? 1u : 2u;
}

/* Device buffers advance concurrently, exactly as step_clocks in superfx.c.
 * Semantic summaries include their internal waits; this composition preserves
 * the residuals shared by two neighboring semantic operations. */
static bool advance(SuperFxSemanticTiming *t, uint64_t clocks) {
  if (!t || !t->valid) return false;
  if (UINT64_MAX - t->clocks < clocks) {
    t->valid = false;
    return false;
  }
  t->clocks += clocks;
  t->rom_wait = clocks >= t->rom_wait ? 0 : t->rom_wait - (uint32_t)clocks;
  t->ram_wait = clocks >= t->ram_wait ? 0 : t->ram_wait - (uint32_t)clocks;
  return true;
}

/* Compose a source-proven contiguous CODE FETCH SPAN, not instructions.
 * Work is coalesced by 16-byte cache line. No opcode bytes are read, decoded,
 * translated or walked. Uncached fetches drain their bus buffer once; cached
 * line fills do not drain it separately (superfx.c270-292). */
static bool fetch_span(SuperFxSemanticTiming *t, uint16_t address,
                       unsigned bytes) {
  while (bytes) {
    const unsigned count = bytes < 16u - (address & 15u)
        ? bytes : 16u - (address & 15u);
    const uint16_t offset = (uint16_t)(address - t->cbr);
    if (offset < 512u) {
      const uint32_t mask = UINT32_C(1) << (offset >> 4);
      uint64_t cost = (uint64_t)count * cache_cost(t);
      if (!(t->cache_valid & mask)) {
        cost += 16u * bus_cost(t) - cache_cost(t);
        t->cache_valid |= mask;
      }
      if (!advance(t, cost)) return false;
    } else {
      const uint32_t wait = t->pbr <= 0x5f ? t->rom_wait : t->ram_wait;
      if (!advance(t, wait) ||
          !advance(t, (uint64_t)count * bus_cost(t))) return false;
    }
    address = (uint16_t)(address + count);
    bytes -= count;
  }
  return true;
}

static void rebase_cache(SuperFxSemanticTiming *t, uint16_t address) {
  const uint16_t aligned = address & 0xfff0u;
  if (t->cbr != aligned) {
    t->cbr = aligned;
    t->cache_valid = 0;
    t->cache_discarded = true;
  }
}

static unsigned popcount32(uint32_t value) {
  unsigned result = 0;
  while (value) {
    value &= value - 1u;
    ++result;
  }
  return result;
}

/* A semantic kernel's closed-form fetch multiplicity on ONE code line.
 * This is a count, not a sequence of original instructions. No data buffer
 * is issued within the kernels that use this helper, so the first uncached
 * access retires the only incoming ROM/RAM residual. */
static bool fetch_line_count(SuperFxSemanticTiming *t, uint16_t line,
                             uint64_t count) {
  if (!count) return true;
  const uint16_t offset = (uint16_t)(line - t->cbr);
  if (offset < 512u) {
    const uint32_t mask = UINT32_C(1) << (offset >> 4);
    uint64_t cost = count * cache_cost(t);
    if (!(t->cache_valid & mask)) {
      cost += 16u * bus_cost(t) - cache_cost(t);
      t->cache_valid |= mask;
    }
    return advance(t, cost);
  }
  return advance(t, t->pbr <= 0x5f ? t->rom_wait : t->ram_wait) &&
      advance(t, count * bus_cost(t));
}

static unsigned planes(const SuperFxSemanticTiming *t) {
  static const uint8_t counts[4] = {2, 4, 4, 8};
  return counts[t->scmr & 3u];
}

static bool flush_pixel(SuperFxSemanticTiming *t, unsigned which) {
  const uint8_t mask = t->pixel[which].mask;
  if (!mask) return true;
  if (!advance(t, (uint64_t)planes(t) * bus_cost(t) *
                  (mask == 0xffu ? 1u : 2u))) return false;
  t->pixel[which].mask = 0;
  return true;
}

/* Fold contiguous original PLOTs into <=8-pixel cache chunks. A cache mask
 * can already contain later pixels from an earlier overlapping span; split
 * at its FIRST completion instead of losing the later duplicate writes. */
static bool plot_span(SuperFxSemanticTiming *t, unsigned x, uint8_t y,
                      unsigned count) {
  if (!(t->por & 1u)) {
    const bool transparent = (t->scmr & 3u) == 3u
        ? ((t->por & 8u) ? !(t->colr & 15u) : !t->colr)
        : !(t->colr & 15u);
    if (transparent) return true;
  }
  while (count) {
    const uint16_t offset = (uint16_t)(((unsigned)y << 5) + (x >> 3));
    if (offset != t->pixel[0].offset) {
      if (!flush_pixel(t, 1)) return false;
      t->pixel[1] = t->pixel[0];
      t->pixel[0].offset = offset;
      t->pixel[0].mask = 0;
    }
    unsigned chunk = count < 8u - (x & 7u) ? count : 8u - (x & 7u);
    const unsigned available = ((1u << chunk) - 1u) << (8u - (x & 7u) - chunk);
    const unsigned missing = (unsigned)(uint8_t)~t->pixel[0].mask;
    if (!missing) {
      chunk = 1;
    } else if (!(missing & ~available)) {
      unsigned last = 0;
      while (!(missing & (1u << last))) ++last;
      chunk = 8u - (x & 7u) - last;
    }
    t->pixel[0].mask |= (uint8_t)(((1u << chunk) - 1u) <<
                                (8u - (x & 7u) - chunk));
    if (t->pixel[0].mask == 0xffu) {
      if (!flush_pixel(t, 1)) return false;
      t->pixel[1] = t->pixel[0];
      t->pixel[0].mask = 0;
    }
    x += chunk;
    count -= chunk;
  }
  return true;
}

bool superfx_semantic_timing_init(SuperFxSemanticTiming *out,
                                 const SuperFx *latched) {
  if (!out || !latched) return false;
  memset(out, 0, sizeof(*out));
  /* A pending access may retain the previous CLSR rate after a CPU write.
   * Six is the largest legal residual, independent of the current rate. */
  if (latched->romcl > 6u || latched->ramcl > 6u) return false;
  out->rom_wait = latched->romcl;
  out->ram_wait = latched->ramcl;
  out->cbr = latched->cbr;
  out->pbr = latched->pbr;
  out->rombr = latched->rombr;
  out->rambr = latched->rambr;
  out->clsr = latched->clsr;
  out->cfgr = latched->cfgr;
  out->scmr = latched->scmr;
  out->colr = latched->colr;
  out->por = latched->por;
  for (unsigned i = 0; i < 32; ++i)
    if (latched->cache_valid[i]) out->cache_valid |= UINT32_C(1) << i;
  for (unsigned i = 0; i < 2; ++i) {
    out->pixel[i].offset = latched->pixel[i].offset;
    out->pixel[i].mask = latched->pixel[i].bitpend;
  }
  out->valid = true;
  return true;
}

bool superfx_semantic_timing_particles(
    SuperFxSemanticTiming *t, const SuperFxParticleTimingCounts *c) {
  if (!t || !t->valid || !c || t->pbr != 1 ||
      (unsigned)c->dead + c->live != 300u || c->live_alive > c->live ||
      (unsigned)c->fade_below_32 + c->fade_at_least_32 > c->live) return false;

  /* Entry setup before the operation's CACHE. The split preserves ROMB's
   * incoming buffer synchronization. Its bank is the verified retail14. */
  if (!fetch_span(t, 0xd625, 4) || !advance(t, t->rom_wait)) return false;
  t->rombr = 0x14;
  if (!fetch_span(t, 0xd629, 12)) return false;
  rebase_cache(t, 0xd630);
  if (!fetch_span(t, 0xd635, 2)) return false;

  const uint64_t h = cache_cost(t), d = bus_cost(t);
  /* Every path touches D630/D660/D670. Only live records reach D640;
   * fade records reach D650; renewed records reach D680. The CACHE window
   * contains the entire loop, so no line is evicted during its 300 records. */
  uint32_t touched = UINT32_C(0x19);
  if (c->live) touched |= UINT32_C(0x02);
  if (c->fade_below_32 || c->fade_at_least_32) touched |= UINT32_C(0x04);
  if (c->live_alive) touched |= UINT32_C(0x20);
  const uint64_t fills = popcount32(touched & ~t->cache_valid);

  /* Closed-form semantic categories, including original delayed-branch
   * paths. A word clear waits d between its low/high stores. All other RAM
   * dependencies have at least five/six cached fetches to retire the byte.
   * A fading particle's table read waits exactly d-h after its address is
   * issued; its code line was filled before that address issue. Therefore
   * cold fills add independently and cannot erase a counted wait. */
  const uint64_t fetches = 16u * c->dead + 46u * c->live +
      3u * c->live_alive + 7u * c->fade_at_least_32 + 20u * c->fade_below_32;
  const uint64_t word_clears = (unsigned)c->dead + c->live - c->live_alive;
  const uint64_t cost = h * fetches + d * word_clears +
      (d - h) * c->fade_below_32 + (16u * d - h) * fills;
  t->cache_valid |= touched;
  if (!advance(t, cost)) return false;

  /* The last loop's sequential delay-slot fetch replaces its backedge fetch
   * at the same cached cost already counted above. One further cached fetch
   * and the uncached return-opcode prefetch remain. All data buffers have
   * retired by the return on every category. */
  return advance(t, h) && fetch_span(t, 0xac93, 1);
}

bool superfx_semantic_timing_clear_bitmap_tail(SuperFxSemanticTiming *t) {
  if (!t || !t->valid || t->pbr != 1) return false;
  const uint64_t h = cache_cost(t), d = bus_cost(t), words = 0x1500;
  if (!fetch_span(t, 0xb0bc, 8)) return false;
  rebase_cache(t, 0xb0c0);
  if (!fetch_span(t, 0xb0c4, 2)) return false;
  /* Four cached fetches per zero word. Each immediate high-byte store
   * waits d; the preceding word's high byte overlaps the four fetches to
   * the next low byte, leaving only max(d-4h,0) on subsequent words. */
  const uint64_t overlap_wait = d > 4u * h ? d - 4u * h : 0;
  if (!advance(t, words * (4u * h + d) +
                  (words - 1u) * overlap_wait)) return false;
  t->rom_wait = 0;
  t->ram_wait = d > 3u * h ? (uint32_t)(d - 3u * h) : 0;
  return fetch_span(t, 0xb0ca, 1) && fetch_span(t, 0xac2c, 1);
}

bool superfx_semantic_timing_vertices8_small_shift(
    SuperFxSemanticTiming *t, uint16_t original_shift, uint32_t vertices) {
  if (!t || !t->valid || t->pbr != 1 ||
      !((uint16_t)(original_shift - 3u) & 0x8000u) ||
      !vertices || vertices > 65536u) return false;
  const uint64_t h = cache_cost(t), d = bus_cost(t);

  /* Read the original shift and take its small-shift semantic path. The
   * initial RAM read can observe a neighboring operation's pending store. */
  if (!fetch_span(t, 0x8939, 3) || !advance(t, t->ram_wait) ||
      !fetch_span(t, 0x893c, 4) || !fetch_span(t, 0x8944, 1)) return false;

  /* Load packed matrix/scale and count, then advance the point-data cursor.
   * These setup reads issue no stores and retire either incoming data wait. */
  if (!fetch_span(t, 0x8945, 29) || !advance(t, t->rom_wait) ||
      !fetch_span(t, 0x8962, 1)) return false;
  t->rom_wait = (uint32_t)d;
  if (!fetch_span(t, 0x8963, 5) || !advance(t, d)) return false;
  t->ram_wait = (uint32_t)d; /* published total-vertex word, high byte pending */

  if (!fetch_span(t, 0x8968, 1)) return false;
  rebase_cache(t, 0x8960);
  if (!fetch_span(t, 0x8969, 2)) return false;

  /* One source vertex has three source-byte reads, twelve byte products
   * (three matrix terms plus scale for each output axis), and three output
   * words. All data reads are ready: consecutive coordinate reads have at
   * least five cached fetches between the address issue and its consumer.
   * Every output word adds only its immediate low/high-byte serialization.
   * The complete 63-byte loop occupies five non-evicting cache lines. */
  const uint32_t touched = UINT32_C(0x1f);
  const uint64_t fills = popcount32(touched & ~t->cache_valid);
  const uint64_t multiply = (t->cfgr & 0x20u) ? 0 : h;
  const uint64_t cost = vertices * (63u * h + 12u * multiply + 3u * d) +
      fills * (16u * d - h);
  t->cache_valid |= touched;
  if (!advance(t, cost)) return false;
  t->rom_wait = 0;
  /* The final Z word has three cached fetches before the loop exits. */
  t->ram_wait = d > 3u * h ? (uint32_t)(d - 3u * h) : 0;

  /* Publish the current vertex pointer. Its three code fetches retire the
   * prior Z write; the high pointer byte remains queued for the next phase. */
  if (!fetch_span(t, 0x89aa, 3) || !advance(t, t->ram_wait) ||
      !advance(t, d)) return false;
  t->ram_wait = (uint32_t)d;
  return true;
}

bool superfx_semantic_timing_vertices16(
    SuperFxSemanticTiming *t, uint32_t vertices) {
  if (!t || !t->valid || t->pbr != 1 ||
      !vertices || vertices > 65536u) return false;
  const uint64_t h = cache_cost(t), d = bus_cost(t);

  /* Count read, next point-data address, and total-vertex publication. */
  if (!fetch_span(t, 0x870a, 2) || !advance(t, t->rom_wait) ||
      !fetch_span(t, 0x870c, 1)) return false;
  t->rom_wait = (uint32_t)d;
  if (!fetch_span(t, 0x870d, 5) || !advance(t, t->ram_wait) ||
      !advance(t, d)) return false;
  t->ram_wait = (uint32_t)d;

  /* Load output pointer, save the caller's stack register, then load the
   * matrix. A source word write can retain its high byte for these reads. */
  if (!fetch_span(t, 0x8712, 3) || !advance(t, t->ram_wait) ||
      !fetch_span(t, 0x8715, 3) || !advance(t, d)) return false;
  t->ram_wait = (uint32_t)d;
  if (!fetch_span(t, 0x8718, 3) || !advance(t, t->ram_wait) ||
      !fetch_span(t, 0x871b, 16)) return false;
  rebase_cache(t, 0x8720);

  /* The93-byte source loop has six coordinate reads, nine long products
   * and three output words. Coordinate high bytes have3cached fetches from
   * address issue; the following Y/Z low bytes have2. Only the first fill
   * of line8730 falls inside a counted wait (first X high-byte consumer). */
  const uint32_t touched = UINT32_C(0x7f);
  const uint64_t fills = popcount32(touched & ~t->cache_valid);
  const uint64_t high_wait = d > 3u * h ? d - 3u * h : 0;
  const uint64_t low_wait = d - 2u * h;
  const uint64_t multiply = ((t->cfgr & 0x20u) ? 3u : 7u) * h;
  const uint64_t cold_wait_removed = (t->cache_valid & 2u) ? 0 : high_wait;
  const uint64_t cost = vertices * (93u * h + 9u * multiply + 3u * d +
                                    3u * high_wait + 2u * low_wait) +
      fills * (16u * d - h) - cold_wait_removed;
  t->cache_valid |= touched;
  if (!advance(t, cost)) return false;
  t->rom_wait = t->ram_wait = 0;

  /* Publish current vertex pointer, then restore the caller's stack
   * register. The restore retires the pending high pointer byte. */
  if (!fetch_span(t, 0x8788, 3) || !advance(t, d)) return false;
  t->ram_wait = (uint32_t)d;
  return fetch_span(t, 0x878b, 3) && advance(t, t->ram_wait);
}

bool superfx_semantic_timing_vertices8_large_shift(
    SuperFxSemanticTiming *t, uint32_t vertices) {
  if (!t || !t->valid || t->pbr != 1 ||
      !vertices || vertices > 65536u) return false;
  const uint64_t h = cache_cost(t), d = bus_cost(t);
  if (!fetch_span(t, 0x8820, 2) || !advance(t, t->rom_wait) ||
      !fetch_span(t, 0x8822, 1)) return false;
  t->rom_wait = (uint32_t)d;
  if (!fetch_span(t, 0x8823, 5) || !advance(t, t->ram_wait) ||
      !advance(t, d)) return false;
  t->ram_wait = (uint32_t)d;
  if (!fetch_span(t, 0x8828, 3) || !advance(t, t->ram_wait) ||
      !fetch_span(t, 0x882b, 4)) return false;
  rebase_cache(t, 0x8820);
  if (!fetch_span(t, 0x882f, 2)) return false;

  /* Three source-byte scale products, then nine full matrix products and
   * three output words. Y/Z reads follow address issue by3cached fetches
   * and one scale-product latency. Line8830 is already fetched by setup,
   * so later cold fills cannot erase either counted coordinate wait. */
  const uint64_t byte_multiply = (t->cfgr & 0x20u) ? 0 : h;
  const uint64_t long_multiply = ((t->cfgr & 0x20u) ? 3u : 7u) * h;
  const uint64_t coordinate_wait = d > 3u * h + byte_multiply
      ? d - 3u * h - byte_multiply : 0;
  const uint32_t touched = UINT32_C(0x1ff);
  const uint64_t fills = popcount32(touched & ~t->cache_valid);
  const uint64_t cost = vertices * (121u * h + 3u * byte_multiply +
      9u * long_multiply + 3u * d + 2u * coordinate_wait) +
      fills * (16u * d - h);
  t->cache_valid |= touched;
  if (!advance(t, cost)) return false;
  t->rom_wait = 0;
  t->ram_wait = d > 3u * h ? (uint32_t)(d - 3u * h) : 0;
  if (!fetch_span(t, 0x88aa, 3) || !advance(t, t->ram_wait) ||
      !advance(t, d)) return false;
  t->ram_wait = (uint32_t)d;
  return true;
}

bool superfx_semantic_timing_vertices16_mirrored(
    SuperFxSemanticTiming *t, uint32_t vertices) {
  if (!t || !t->valid || t->pbr != 1 ||
      !vertices || vertices > 65536u) return false;
  const uint64_t h = cache_cost(t), d = bus_cost(t);
  if (!fetch_span(t, 0x8791, 2) || !advance(t, t->rom_wait) ||
      !fetch_span(t, 0x8793, 1)) return false;
  t->rom_wait = (uint32_t)d;
  if (!fetch_span(t, 0x8794, 6) || !advance(t, t->ram_wait) ||
      !advance(t, d)) return false;
  t->ram_wait = (uint32_t)d;
  if (!fetch_span(t, 0x879a, 3) || !advance(t, t->ram_wait) ||
      !fetch_span(t, 0x879d, 1)) return false;
  rebase_cache(t, 0x8790);
  if (!fetch_span(t, 0x879e, 2)) return false;

  /* Each source point gives two transformed outputs using nine long
   * products and six word stores. The same six coordinate reads have the
   * normal16 path's3high/2low waits, but this loop's cache boundaries fall
   * before address issue, so no cold fill removes a counted wait. */
  const uint32_t touched = UINT32_C(0x1ff);
  const uint64_t fills = popcount32(touched & ~t->cache_valid);
  const uint64_t high_wait = d > 3u * h ? d - 3u * h : 0;
  const uint64_t low_wait = d - 2u * h;
  const uint64_t multiply = ((t->cfgr & 0x20u) ? 3u : 7u) * h;
  const uint64_t cost = vertices * (122u * h + 9u * multiply + 6u * d +
                                    3u * high_wait + 2u * low_wait) +
      fills * (16u * d - h);
  t->cache_valid |= touched;
  if (!advance(t, cost)) return false;
  t->rom_wait = t->ram_wait = 0;
  if (!fetch_span(t, 0x881a, 3) || !advance(t, d)) return false;
  t->ram_wait = (uint32_t)d;
  return true;
}

bool superfx_semantic_timing_vertices8_mirrored_small_shift(
    SuperFxSemanticTiming *t, uint16_t original_shift, uint32_t vertices) {
  if (!t || !t->valid || t->pbr != 1 ||
      !((uint16_t)(original_shift - 3u) & 0x8000u) ||
      !vertices || vertices > 65536u) return false;
  const uint64_t h = cache_cost(t), d = bus_cost(t);
  if (!fetch_span(t, 0x89b0, 3) || !advance(t, t->ram_wait) ||
      !fetch_span(t, 0x89b3, 4) || !fetch_span(t, 0x89bb, 1) ||
      !fetch_span(t, 0x89bc, 29) || !advance(t, t->rom_wait) ||
      !fetch_span(t, 0x89d9, 1)) return false;
  t->rom_wait = (uint32_t)d;
  if (!fetch_span(t, 0x89da, 6) || !advance(t, d)) return false;
  t->ram_wait = (uint32_t)d;
  if (!fetch_span(t, 0x89e0, 1)) return false;
  rebase_cache(t, 0x89e0);

  /* The actual paired-output loop89E0..8A44 has101bytes, fifteen byte
   * products and six word writes. The public listing omits part of the Z
   * axis; these counts come from the complete bounded retail body. All
   * three source bytes are ready and final RAM has six fetches to retire. */
  const uint32_t touched = UINT32_C(0x7f);
  const uint64_t fills = popcount32(touched & ~t->cache_valid);
  const uint64_t multiply = (t->cfgr & 0x20u) ? 0 : h;
  const uint64_t cost = vertices * (101u * h + 15u * multiply + 6u * d) +
      fills * (16u * d - h);
  t->cache_valid |= touched;
  if (!advance(t, cost)) return false;
  t->rom_wait = t->ram_wait = 0;
  if (!fetch_span(t, 0x8a46, 3) || !advance(t, d)) return false;
  t->ram_wait = (uint32_t)d;
  return true;
}

bool superfx_semantic_timing_vertices8_mirrored_large_shift(
    SuperFxSemanticTiming *t, uint32_t vertices) {
  if (!t || !t->valid || t->pbr != 1 ||
      !vertices || vertices > 65536u) return false;
  const uint64_t h = cache_cost(t), d = bus_cost(t);
  if (!fetch_span(t, 0x88b0, 2) || !advance(t, t->rom_wait) ||
      !fetch_span(t, 0x88b2, 1)) return false;
  t->rom_wait = (uint32_t)d;
  if (!fetch_span(t, 0x88b3, 6) || !advance(t, t->ram_wait) ||
      !advance(t, d)) return false;
  t->ram_wait = (uint32_t)d;
  if (!fetch_span(t, 0x88b9, 3) || !advance(t, t->ram_wait) ||
      !fetch_span(t, 0x88bc, 1)) return false;
  rebase_cache(t, 0x88b0);
  if (!fetch_span(t, 0x88bd, 2)) return false;

  /* One source point yields a pair with three scale byte products, nine
   * full products and six output words. Scale is reloaded each iteration.
   * The116-byte loop88BE..8931 fills the coordinate code line before the
   * address issue; its two3-fetch coordinate waits therefore remain exact. */
  const uint64_t byte_multiply = (t->cfgr & 0x20u) ? 0 : h;
  const uint64_t long_multiply = ((t->cfgr & 0x20u) ? 3u : 7u) * h;
  const uint64_t coordinate_wait = d > 3u * h + byte_multiply
      ? d - 3u * h - byte_multiply : 0;
  const uint32_t touched = UINT32_C(0x1ff);
  const uint64_t fills = popcount32(touched & ~t->cache_valid);
  const uint64_t cost = vertices * (116u * h + 3u * byte_multiply +
      9u * long_multiply + 6u * d + 2u * coordinate_wait) +
      fills * (16u * d - h);
  t->cache_valid |= touched;
  if (!advance(t, cost)) return false;
  t->rom_wait = t->ram_wait = 0;
  if (!fetch_span(t, 0x8933, 3) || !advance(t, d)) return false;
  t->ram_wait = (uint32_t)d;
  return true;
}

bool superfx_semantic_timing_solid_rows(
    SuperFxSemanticTiming *t, const SuperFxSolidRowTiming *rows,
    uint32_t row_count) {
  if (!t || !t->valid || t->pbr != 1 || !rows || !row_count ||
      row_count > 65536u) return false;
  /* Validate the complete semantic input before changing logical state. */
  for (uint32_t i = 0; i < row_count; ++i) {
    const SuperFxSolidRowTiming *r = &rows[i];
    if ((unsigned)r->x + r->pixels > 256u ||
        (r->left_clamped && !r->left_negative) ||
        (r->right_clamped && !r->right_negative)) return false;
  }
  for (uint32_t i = 0; i < row_count; ++i) {
    const SuperFxSolidRowTiming *r = &rows[i];
    const bool last = i + 1u == row_count;
    /* Exact line-wise fetch multiplicities of the whole retail row kernel.
     * A continuing row prefetches A752; the last instead prefetches A77F.
     * A negative advanced edge adds seven bytes; a narrow wrapped edge that
     * is clamped adds two more. Pixel hardware work is independent because
     * this kernel issues no ROM/RAM buffer transactions. */
    if (!fetch_line_count(t, 0xa750, 12u + 2u * r->pixels - last) ||
        !fetch_line_count(t, 0xa760, 7u + 7u * r->left_negative +
                                          2u * r->left_clamped) ||
        !fetch_line_count(t, 0xa770, 6u + last + 7u * r->right_negative +
                                                 2u * r->right_clamped) ||
        !plot_span(t, r->x, r->y, r->pixels)) return false;
  }
  return true;
}

bool superfx_semantic_timing_divide_unsigned(
    SuperFxSemanticTiming *t, uint32_t numerator, uint16_t divisor,
    uint16_t return_address) {
  if (!t || !t->valid || t->pbr != 1) return false;
  const bool numerator_top = (numerator & UINT32_C(0x80000000)) != 0;
  const bool divisor_top = (divisor & 0x8000u) != 0;
  if (numerator_top || divisor_top) {
    numerator >>= 1;
    divisor >>= 1;
  }
  if (divisor && (numerator >> 16) >= divisor) return false;
  /* The restored unsigned remainder makes a subtraction borrow exactly
   * when the corresponding quotient bit is zero. Source divisor0 takes
   * the successful-subtract path16 times, producing quotientFFFF. */
  const uint32_t quotient = divisor ? numerator / divisor : 0xffffu;
  const uint64_t successes = popcount32(quotient & 0xffffu);
  const uint64_t borrows = 16u - successes;

  /* Closed-form fetch counts by code line. Normalization's three paths
   * differ before the common seven-byte setup. Last-loop control replaces
   * one A9 backedge prefetch with a B-line return, then the return delay
   * prefetches the proved semantic caller. No instruction stream is read. */
  const uint64_t prologue_949 = numerator_top ? 7u : divisor_top ? 12u : 9u;
  const uint64_t prologue_94a = numerator_top || divisor_top ? 3u : 1u;
  if (!fetch_line_count(t, 0x9490, prologue_949) ||
      !fetch_line_count(t, 0x94a0, prologue_94a + 7u +
                          7u * successes + 4u * borrows - 1u) ||
      !fetch_line_count(t, 0x94b0, successes + 5u * borrows + 2u)) return false;
  return fetch_span(t, return_address, 1);
}

static uint16_t source_division_result(uint32_t numerator, uint16_t divisor) {
  if ((numerator & UINT32_C(0x80000000)) || (divisor & 0x8000u)) {
    numerator >>= 1;
    divisor >>= 1;
  }
  return divisor ? (uint16_t)(numerator / divisor) : 0xffffu;
}

bool superfx_semantic_timing_project_ratio(
    SuperFxSemanticTiming *t, uint16_t dominant, uint16_t minor,
    uint16_t depth, uint16_t return_address) {
  if (!t || !t->valid || t->pbr != 1 || !depth || minor > dominant) return false;
  /* Save the semantic caller, then form coordinate*256 as a full numerator.
   * The caller's pending word store can still be in flight at this push. */
  if (!fetch_span(t, 0x9430, 2) || !advance(t, t->ram_wait) ||
      !advance(t, bus_cost(t))) return false;
  t->ram_wait = bus_cost(t);
  if (!fetch_span(t, 0x9432, 12)) return false;

  uint16_t ratio_dominant = dominant, ratio_minor = minor;
  if ((dominant >> 8) < depth) {
    /* First dominant quotient is guaranteed to fit16bits by this original
     * high-word comparison, before the source's16383 screen saturation. */
    if (!fetch_span(t, 0x943e, 1) || !fetch_span(t, 0x943f, 6) ||
        !fetch_span(t, 0x9493, 1) ||
        !superfx_semantic_timing_divide_unsigned(
          t, (uint32_t)dominant << 8, depth, 0x9445)) return false;
    const uint16_t dominant_quotient = source_division_result(
        (uint32_t)dominant << 8, depth);
    if (!fetch_span(t, 0x9446, 6)) return false;
    if (dominant_quotient <= 0x3fffu) {
      if (!fetch_span(t, 0x944c, 1) || !fetch_span(t, 0x944d, 14) ||
          !fetch_span(t, 0x9493, 1) ||
          !superfx_semantic_timing_divide_unsigned(
            t, (uint32_t)minor << 8, depth, 0x945b) ||
          !fetch_span(t, 0x945c, 6)) return false;
      return fetch_span(t, return_address, 1);
    }
    /* The source's middle saturation path uses its two INTEGER projected
     * quotients for the minor ratio, not a fresh unrounded original ratio. */
    if (!fetch_span(t, 0x9462, 1) || !fetch_span(t, 0x9463, 14) ||
        !fetch_span(t, 0x9493, 1) ||
        !superfx_semantic_timing_divide_unsigned(
          t, (uint32_t)minor << 8, depth, 0x9471) ||
        !fetch_span(t, 0x9472, 2)) return false;
    ratio_dominant = dominant_quotient;
    ratio_minor = source_division_result((uint32_t)minor << 8, depth);
  } else if (!fetch_span(t, 0x9473, 1)) {
    return false;
  }

  /* Saturation keeps the dominant coordinate16383 and scales the minor
   * using a full16383*minor numerator. No per-bit divide is retained. */
  if (!fetch_span(t, 0x9474, 21) || !fetch_span(t, 0x9493, 1) ||
      !superfx_semantic_timing_divide_unsigned(
        t, (uint32_t)ratio_minor * 0x3fffu, ratio_dominant, 0x9489) ||
      !fetch_span(t, 0x948a, 9)) return false;
  return fetch_span(t, return_address, 1);
}

static int32_t signed_word(uint32_t value) {
  value &= 0xffffu;
  return value < 0x8000u ? (int32_t)value : (int32_t)value - 65536;
}

bool superfx_semantic_timing_projection_outcodes(
    SuperFxSemanticTiming *t, const SuperFxProjectionOutcodeInput *in) {
  if (!t || !t->valid || t->pbr != 1 || !in) return false;
  const int32_t x = signed_word((uint16_t)in->projected_x + (uint16_t)in->vanish_x);
  const int32_t y = signed_word((uint16_t)in->projected_y + (uint16_t)in->vanish_y);
  /* These are the actual ordered signed bound comparisons: equality with
   * the low bound takes its outside path; the high bound remains inside. */
  const uint64_t x_fetches = x <= in->left ? 8u : x <= in->right ? 14u : 16u;
  const uint64_t y_fetches = y <= in->top ? 8u : y <= in->bottom ? 14u : 16u;
  if (!fetch_span(t, 0x93f1, 1)) return false;
  rebase_cache(t, 0x93f0);
  if (!fetch_span(t, 0x93f2, 3) || !advance(t, t->ram_wait)) return false;
  /* Source line histograms include common origin addition, both clipping
   * comparisons, outcode packing and stack-return read. No store or ROM
   * address is issued here; the only arithmetic latency is byte MULT4. */
  if (!fetch_line_count(t, 0x93f0, 11) ||
      !fetch_line_count(t, 0x9400, x_fetches) ||
      !fetch_line_count(t, 0x9410, y_fetches) ||
      !fetch_line_count(t, 0x9420, 9) ||
      !advance(t, (t->cfgr & 0x20u) ? 0 : cache_cost(t))) return false;
  return fetch_span(t, in->return_address, 1);
}

static uint16_t magnitude_word(int16_t value) {
  return value < 0 ? (uint16_t)(0u - (uint16_t)value) : (uint16_t)value;
}

bool superfx_semantic_timing_divide_signed(SuperFxSemanticTiming *t,
                                           int32_t numerator, int16_t divisor,
                                           uint16_t return_pc) {
  if (!t || !t->valid || t->pbr != 1) return false;
  const bool negative_n = numerator < 0, negative_d = divisor < 0;
  const uint32_t magnitude_n = negative_n ? 0u - (uint32_t)numerator
                                        : (uint32_t)numerator;
  const uint16_t magnitude_d = magnitude_word(divisor);
  if (magnitude_d && (magnitude_n >> 16) >= magnitude_d) return false;
  const uint16_t quotient = magnitude_d ? (uint16_t)(magnitude_n / magnitude_d)
                                        : 0xffffu;
  const uint32_t failures = 16u - popcount32(quotient);
  if (!fetch_span(t, 0x814e, 1)) return false;
  rebase_cache(t, 0x8140);
  if (!fetch_span(t, 0x814f, 9) ||
      !fetch_span(t, negative_d ? 0x8158 : 0x8159, 1) ||
      (negative_d && !fetch_span(t, 0x8159, 1)) ||
      !fetch_span(t, 0x815a, 4) ||
      !fetch_span(t, negative_n ? 0x815e : 0x8162, 1) ||
      (negative_n && !fetch_span(t, 0x815f, 4)) ||
      !fetch_span(t, 0x8163, 8)) return false;
  /* Whole restoring division: successful subtraction executes8source bytes,
   * failed subtraction9. The prefetched initial816A is replaced by the last
   * iteration's next-opcode fetch on8170's line. Only a successful final
   * bit executes the three-byte BRA/NOP exit after LOOP stopped looping.
   * No data request/store occurs anywhere in this fixed semantic operation. */
  if (!fetch_line_count(t, 0x8160, 95u - 2u * failures) ||
      !fetch_line_count(t, 0x8170, 33u + 3u * failures +
                                         ((quotient & 1u) ? 3u : 0u)) ||
      !fetch_span(t, 0x817b, 4) ||
      !fetch_span(t, negative_n != negative_d ? 0x817f : 0x8181, 1) ||
      ((negative_n != negative_d) && !fetch_span(t, 0x8180, 2)) ||
      !fetch_span(t, 0x8182, 1)) return false;
  return fetch_span(t, return_pc, 1);
}

bool superfx_semantic_timing_project_point(
    SuperFxSemanticTiming *t, const SuperFxProjectPointTimingInput *in) {
  if (!t || !t->valid || t->pbr != 1 || !in) return false;
  const bool behind = in->z < 0, negative_x = in->x < 0, negative_y = in->y < 0;
  uint16_t depth = magnitude_word(in->z);
  if (!depth) depth = 1;
  const uint16_t mx = magnitude_word(in->x), my = magnitude_word(in->y);
  const bool swapped = my > mx;
  const uint16_t dominant = swapped ? my : mx, minor = swapped ? mx : my;

  /* Whole-point caller preservation and source depth choice. Unlike a
   * presentation projection, depth0 still runs the source service at1. */
  if (!fetch_span(t, 0x9264, 2) || !advance(t, t->ram_wait) ||
      !advance(t, bus_cost(t))) return false;
  t->ram_wait = bus_cost(t);
  if (!fetch_span(t, 0x9266, 6) ||
      !fetch_span(t, behind ? 0x926c : 0x9270, 1)) return false;
  if (behind) {
    if (!fetch_span(t, 0x926d, 3) || !fetch_span(t, 0x9333, 1) ||
        !fetch_span(t, 0x9334, 9) ||
        !fetch_span(t, negative_x ? 0x939d : 0x933d, 1)) return false;
  } else {
    if (!fetch_span(t, 0x9271, 3) ||
        !fetch_span(t, in->z ? 0x9275 : 0x9274, 1) ||
        (!in->z && !fetch_span(t, 0x9275, 1)) ||
        !fetch_span(t, 0x9276, 6) ||
        !fetch_span(t, negative_x ? 0x92d0 : 0x927c, 1)) return false;
  }

  /* Four semantic quadrants share the same unsigned dominant/minor service.
   * The table records each whole quadrant's source comparison/call boundary;
   * it is not an opcode stream, and no arithmetic instruction is replayed. */
  static const uint16_t y_choice[2][2][2] = {
    {{0x9281, 0x92a4}, {0x92d8, 0x9301}},
    {{0x9342, 0x9371}, {0x93a5, 0x93ce}},
  };
  static const uint16_t project_choice[2][2][2][2] = {
    {{{0x9286, 0x928f}, {0x92ac, 0x92b8}},
     {{0x92dd, 0x92e9}, {0x9309, 0x9318}}},
    {{{0x9347, 0x9356}, {0x9379, 0x9385}},
     {{0x93aa, 0x93b6}, {0x93d6, 0x93df}}},
  };
  if (negative_x) {
    if (!fetch_span(t, behind ? 0x939e : 0x92d1, 7)) return false;
  } else if (!fetch_span(t, behind ? 0x933e : 0x927d, 4)) return false;
  const uint16_t y_start = y_choice[behind][negative_x][negative_y];
  if (!fetch_span(t, y_start, 1) ||
      !fetch_span(t, (uint16_t)(y_start + 1u), negative_y ? 7u : 4u)) return false;
  const uint16_t project_start = project_choice[behind][negative_x][negative_y][swapped];
  const uint16_t project_return = (uint16_t)(project_start + (swapped ? 11u : 5u));
  if (!fetch_span(t, project_start, 1) ||
      !fetch_span(t, (uint16_t)(project_start + 1u), swapped ? 10u : 4u) ||
      !fetch_span(t, 0x942f, 1) ||
      !superfx_semantic_timing_project_ratio(t, dominant, minor, depth, project_return))
    return false;

  const unsigned negations = (negative_x != behind) + (negative_y != behind);
  const bool falls_through = behind && negative_x && negative_y && swapped;
  const unsigned post_bytes = (swapped ? 6u : 0u) + 3u * negations +
                              (falls_through ? 0u : 4u);
  if (!fetch_span(t, (uint16_t)(project_return + 1u),
                   falls_through ? post_bytes : post_bytes - 1u) ||
      (!falls_through && !fetch_span(t, 0x93f0, 1))) return false;

  const SuperFxStarFoxProjectionBounds bounds = {
    in->left, in->right, in->top, in->bottom,
  };
  SuperFxStarFoxProjectedPoint projected;
  if (!superfx_starfox_project_point((SuperFxStarFoxPoint){in->x, in->y, in->z},
        in->vanish_x, in->vanish_y, &bounds, &projected)) return false;
  SuperFxProjectionOutcodeInput outcode = {
    projected.relative_x, projected.relative_y,
    in->vanish_x, in->vanish_y,
    in->left, in->right, in->top, in->bottom, in->return_address,
  };
  return superfx_semantic_timing_projection_outcodes(t, &outcode);
}

bool superfx_semantic_timing_finish_renderobjects(
    SuperFxSemanticTiming *t, SuperFxSemanticStopTiming *stop) {
  if (!t || !t->valid || !stop || t->pbr != 1) return false;
  const uint64_t d = bus_cost(t);
  /* AC93 is already in the pipeline. The two next-byte fetches precede the
   * RPIX operation; STOP's next-byte fetch follows it (retail AC93..AC96). */
  if (!fetch_span(t, 0xac94, 2)) return false;
  if (!flush_pixel(t, 1) || !flush_pixel(t, 0) ||
      !advance(t, planes(t) * d)) return false;
  const uint64_t before_stop = t->clocks;
  if (!fetch_span(t, 0xac96, 1)) return false;
  stop->before_stop_clocks = before_stop;
  stop->stop_fetch_clocks = t->clocks - before_stop;
  return true;
}

static bool publish_word(SuperFxSemanticTiming *t) {
  if (!advance(t, t->ram_wait) || !advance(t, bus_cost(t))) return false;
  t->ram_wait = bus_cost(t);
  return true;
}

static bool render_callee(SuperFxSemanticTiming *t,
                          SuperFxRenderSemanticCallee *callee, void *context,
                          SuperFxRenderSemanticOperation operation,
                          uint16_t call_forward, uint16_t entry) {
  return fetch_span(t, call_forward, 4) && fetch_span(t, entry, 1) &&
      callee(context, t, operation) && t->valid && t->pbr == 1;
}

static bool renderobjects_impl(
    SuperFxSemanticTiming *t, SuperFxRenderTimingInputs *in,
    SuperFxRenderSemanticCallee *callee, void *context,
    SuperFxSemanticStopTiming *stop) {
  if (!t || !t->valid || t->pbr != 1 || !in || !callee || !stop) return false;

  /* Original stack/clear selection. Every code span is a whole semantic
   * phase's source-derived fetch count, not an opcode walk. */
  if (!fetch_span(t, 0xac1e, 6) || !advance(t, t->ram_wait) ||
      !fetch_span(t, 0xac24, 3) ||
      !fetch_span(t, in->clear_tail ? 0xac27 : 0xac2c, 1)) return false;
  if (in->clear_tail && !render_callee(t, callee, context,
      kSuperFxRenderClearTail, 0xac28, 0xb0bb)) return false;

  if (!fetch_span(t, 0xac2d, 3) || !advance(t, t->ram_wait) ||
      !fetch_span(t, 0xac30, 4) ||
      !fetch_span(t, in->ground_or_dust ? 0xac34 : 0xac44, 1)) return false;
  if (in->ground_or_dust) {
    if (!fetch_span(t, 0xac35, 2) ||
        !fetch_span(t, in->ground_or_dust < 0 ? 0xac3f : 0xac37, 1)) return false;
    if (in->ground_or_dust < 0) {
      if (!render_callee(t, callee, context,
          kSuperFxRenderSpaceDust, 0xac40, 0xa8a6)) return false;
    } else {
      if (!render_callee(t, callee, context,
          kSuperFxRenderGroundGrid, 0xac38, 0xa789) ||
          !fetch_span(t, 0xac3d, 2) || !fetch_span(t, 0xac44, 1)) return false;
    }
  }

  if (!fetch_span(t, 0xac45, 8) || !advance(t, t->ram_wait) ||
      !fetch_span(t, 0xac4d, 3) ||
      !fetch_span(t, in->shadows ? 0xac50 : 0xac5a, 1)) return false;
  if (in->shadows) {
    /* Real wrapper output RAMword01A2=1 precedes the shadow view. */
    if (!fetch_span(t, 0xac51, 5) || !publish_word(t) ||
        !render_callee(t, callee, context,
          kSuperFxRenderShadowView, 0xac56, 0xac97)) return false;
  }

  /* Real wrapper output RAMword01A2=0 precedes the normal view. */
  if (!fetch_span(t, 0xac5b, 4) || !publish_word(t) ||
      !render_callee(t, callee, context,
        kSuperFxRenderNormalView, 0xac5f, 0xac97)) return false;

  if (!fetch_span(t, 0xac64, 10)) return false;
  t->por = 0; /* Original CMODE; does not implicitly flush either pixel cache. */
  if (!advance(t, t->ram_wait) || !fetch_span(t, 0xac6e, 3) ||
      !fetch_span(t, in->meters ? 0xac71 : 0xac80, 1)) return false;
  if (in->meters &&
      (!render_callee(t, callee, context,
         kSuperFxRenderBoostMeter, 0xac72, 0xaf81) ||
       !render_callee(t, callee, context,
         kSuperFxRenderDamageMeter, 0xac77, 0xafb8) ||
       !render_callee(t, callee, context,
         kSuperFxRenderBossMeter, 0xac7c, 0xafed))) return false;

  if (!render_callee(t, callee, context,
      kSuperFxRenderHud, 0xac81, 0xd76b) ||
      !fetch_span(t, 0xac86, 4) || !advance(t, t->ram_wait) ||
      !fetch_span(t, 0xac8a, 4) ||
      !fetch_span(t, in->particles ? 0xac8e : 0xac93, 1)) return false;
  if (in->particles && !render_callee(t, callee, context,
      kSuperFxRenderParticleUpdate, 0xac8f, 0xd624)) return false;
  return superfx_semantic_timing_finish_renderobjects(t, stop);
}

bool superfx_semantic_timing_renderobjects(
    SuperFxSemanticTiming *t, SuperFxRenderTimingInputs *in,
    SuperFxRenderSemanticCallee *callee, void *context,
    SuperFxSemanticStopTiming *stop) {
  const bool complete = renderobjects_impl(t, in, callee, context, stop);
  if (t && !complete) t->valid = false;
  return complete;
}

/* Starts with A7FA prefetched, ends with A7BF prefetched. The source's
 * BPL delay at A7BF has already run on entry, but the return executes it
 * again as intended. The two ROM consumers have fixed 2h/3h issue gaps;
 * their code line is already resident before R14 is written, so a cold
 * line fill cannot erase either wait. Pixel flush order remains live. */
static bool grid_project_point(SuperFxSemanticTiming *t,
                               const SuperFxGridPointTiming *p) {
  const uint64_t d = bus_cost(t);
  const uint64_t multiply = ((t->cfgr & 0x20u) ? 3u : 7u) * cache_cost(t);
  if (!fetch_span(t, 0xa7fb, 8) ||
      !fetch_span(t, p->far_clamped ? 0xa803 : 0xa806, 1)) return false;
  if (p->far_clamped && !fetch_span(t, 0xa804, 3)) return false;
  if (!fetch_span(t, 0xa807, 6) ||
      !fetch_span(t, p->kind == kSuperFxGridNear ? 0xa7bf : 0xa80d, 1))
    return false;
  if (p->kind == kSuperFxGridNear) return true;

  /* Even-depth reciprocal table lookup. Buffer requests are semantic data
   * operations, not guessed waits or an original opcode replay. */
  if (!fetch_span(t, 0xa80e, 8)) return false;
  t->rom_wait = (uint32_t)d;
  if (!fetch_span(t, 0xa816, 2) || !advance(t, t->rom_wait) ||
      !fetch_span(t, 0xa818, 1)) return false;
  t->rom_wait = (uint32_t)d;
  if (!fetch_span(t, 0xa819, 3) || !advance(t, t->rom_wait) ||
      !fetch_span(t, 0xa81c, 2) || !advance(t, multiply) ||
      !fetch_span(t, 0xa81e, 11) ||
      !fetch_span(t, p->kind == kSuperFxGridClipX ? 0xa7bf : 0xa829, 1))
    return false;
  if (p->kind == kSuperFxGridClipX) return true;

  if (!fetch_span(t, 0xa82a, 3) || !advance(t, multiply) ||
      !fetch_span(t, 0xa82d, 14) ||
      !fetch_span(t, p->kind == kSuperFxGridClipY ? 0xa85d : 0xa83b, 1))
    return false;
  if (p->kind == kSuperFxGridClipY)
    return fetch_span(t, 0xa85e, 3) && fetch_span(t, 0xa7bf, 1);

  if (!fetch_span(t, 0xa83c, 19)) return false;
  t->colr = 14; /* actual IBT0 #14/COLOR, independent of earlier XOR */
  if (!plot_span(t, p->x, p->y, 1) || !fetch_span(t, 0xa84f, 8) ||
      !fetch_span(t, p->second_plot ? 0xa857 : 0xa859, 1)) return false;
  if (p->second_plot &&
      (!fetch_span(t, 0xa858, 2) ||
       !plot_span(t, p->x, (uint8_t)(p->y + 1u), 1))) return false;
  /* First PLOT increments X; the later DEC restores it for the same X on
   * the second row. It is not a diagonal x-1 second dot. */
  return fetch_span(t, 0xa85a, 7) && fetch_span(t, 0xa7bf, 1);
}

bool superfx_semantic_timing_grid(
    SuperFxSemanticTiming *t, const SuperFxGridPointTiming points[225]) {
  if (!t || !t->valid || t->pbr != 1 || !points) return false;
  for (unsigned i = 0; i < 225; ++i) {
    const SuperFxGridPointTiming *p = &points[i];
    if (p->kind < kSuperFxGridBehind || p->kind > kSuperFxGridDraw ||
        (p->kind == kSuperFxGridBehind && (p->far_clamped || p->second_plot)) ||
        (p->second_plot && (p->kind != kSuperFxGridDraw || p->far_clamped)))
      return false;
  }

  /* Persist caller before selecting RAMBR0/ROMBR14 and POR0. Preserve
   * incoming buffered stores across the first SMS and the RAMB sync. */
  if (!fetch_span(t, 0xa78a, 3) || !publish_word(t) ||
      !fetch_span(t, 0xa78d, 3) || !advance(t, t->ram_wait)) return false;
  t->rambr = 0;
  if (!fetch_span(t, 0xa790, 6) || !advance(t, t->rom_wait)) return false;
  t->rombr = 0x14;
  t->por = 0;
  if (!fetch_span(t, 0xa796, 24) || !fetch_span(t, 0xa7ae, 3) ||
      !publish_word(t) || !fetch_span(t, 0xa7b1, 1)) return false;
  rebase_cache(t, 0xa7b0);

  for (unsigned row = 0; row < 15; ++row) {
    if (!fetch_span(t, 0xa7b2, 3) || !advance(t, t->ram_wait) ||
        !fetch_span(t, 0xa7b5, 7)) return false;
    for (unsigned column = 0; column < 15; ++column) {
      const SuperFxGridPointTiming *p = &points[row * 15u + column];
      const bool behind = p->kind == kSuperFxGridBehind;
      if (!fetch_span(t, 0xa7bc, 4) ||
          !fetch_span(t, behind ? 0xa7c0 : 0xa7fa, 1)) return false;
      if (behind) {
        if (!fetch_span(t, 0xa7c1, 4)) return false;
      } else {
        if (!grid_project_point(t, p) || !fetch_span(t, 0xa7c0, 5)) return false;
      }
      if (!fetch_span(t, column == 14 ? 0xa7c5 : 0xa7bb, 1)) return false;
    }

    /* Advance/publish source X/Y/Z row origins, decrement/store row count.
     * The next LMS consumes the preceding high-byte residual after three
     * fetches, so its overlap cannot be collapsed into four free stores. */
    if (!fetch_span(t, 0xa7c6, 12) || !publish_word(t) ||
        !fetch_span(t, 0xa7d2, 3) || !advance(t, t->ram_wait) ||
        !fetch_span(t, 0xa7d5, 8) || !publish_word(t) ||
        !fetch_span(t, 0xa7dd, 3) || !advance(t, t->ram_wait) ||
        !fetch_span(t, 0xa7e0, 8) || !publish_word(t) ||
        !fetch_span(t, 0xa7e8, 3) || !advance(t, t->ram_wait) ||
        !fetch_span(t, 0xa7eb, 3) ||
        !fetch_span(t, row == 14 ? 0xa7ee : 0xa7b1, 1) ||
        !publish_word(t)) return false;
  }

  /* Original final RPIX at0,0 flushes both caches and reads all planes.
   * These writes/flushes are real output even when no dots were visible. */
  if (!fetch_span(t, 0xa7ef, 6) || !flush_pixel(t, 1) || !flush_pixel(t, 0) ||
      !advance(t, (uint64_t)planes(t) * bus_cost(t)) ||
      !fetch_span(t, 0xa7f5, 4) || !advance(t, t->ram_wait) ||
      !fetch_span(t, 0xa7f9, 1) || !fetch_span(t, 0xac3c, 1)) return false;
  return true;
}

bool superfx_semantic_timing_clip_line3d(
    SuperFxSemanticTiming *t, SuperFxCameraWordPoint endpoints[2],
    uint16_t return_address, int *status) {
  if (!t || !t->valid || t->pbr != 1 || !endpoints || !status) return false;
  SuperFxStarFoxPoint working[2] = {
    {endpoints[0].x, endpoints[0].y, endpoints[0].z},
    {endpoints[1].x, endpoints[1].y, endpoints[1].z},
  };
  SuperFxStarFoxLineClip3d line;
  if (!superfx_starfox_clip_line3d(working, &line)) return false;
  const bool first_behind = line.first_behind;
  const bool second_behind = line.second_behind;
  if (!fetch_span(t, 0x966c, 1)) return false;
  rebase_cache(t, 0x9660);
  if (!fetch_span(t, 0x966d, 4) ||
      !fetch_span(t, first_behind ? 0x9679 : 0x9671, 1)) return false;
  if (!first_behind) {
    if (!fetch_span(t, 0x9672, 4) ||
        !fetch_span(t, second_behind ? 0x9682 : 0x9676, 1)) return false;
    if (!second_behind) {
      if (!fetch_span(t, 0x9677, 2) ||
          !fetch_span(t, return_address, 1)) return false;
      *status = 0;
      return true;
    }
  } else {
    if (!fetch_span(t, 0x967a, 4) ||
        !fetch_span(t, second_behind ? 0x967e : 0x96de, 1)) return false;
    if (second_behind) {
      if (!fetch_span(t, 0x967f, 3) ||
          !fetch_span(t, return_address, 1)) return false;
      *status = -1;
      return true;
    }
  }

  /* Save the original front endpoint as three source words. Both paths'
   * store gaps have three cached fetches, on lines filled before the first
   * write. The second-front path additionally swaps its working endpoints. */
  const uint64_t h = cache_cost(t), d = bus_cost(t);
  const uint64_t overlap = d > 3u * h ? d - 3u * h : 0;
  if (!fetch_span(t, first_behind ? 0x96df : 0x9683,
                   first_behind ? 9u : 27u) ||
      !advance(t, t->ram_wait) || !advance(t, 3u * d + 2u * overlap)) return false;
  t->ram_wait = first_behind ? (uint32_t)d : 0;

  /* Shared whole geometric bisection supplies these semantic categories;
   * output and timing cannot choose different original midpoint branches. */
  const uint64_t positive = line.positive_midpoints;
  const uint64_t negative = line.negative_midpoints;

  /* Closed-form line multiplicities:25fetches per nonterminal midpoint,
   * then the whole zero-midpoint/restore phase. No data buffer is issued
   * inside the bisection; all three scratch words have retired before the
   * restore. First-touch costs retain the source's current cache state. */
  if (first_behind) {
    if (!fetch_line_count(t, 0x96e0, 9u * (positive + negative) + 6u) ||
        !fetch_line_count(t, 0x96f0, 16u * positive + negative) ||
        !fetch_line_count(t, 0x9700, 15u * negative + 1u) ||
        !fetch_line_count(t, 0x9710, 16) ||
        !fetch_line_count(t, 0x9720, 8)) return false;
  } else {
    if (!fetch_line_count(t, 0x9690, 3u * (positive + negative) + 2u) ||
        !fetch_line_count(t, 0x96a0, 16u * positive + 7u * negative + 4u) ||
        !fetch_line_count(t, 0x96b0, 6u * positive + 10u * negative) ||
        !fetch_line_count(t, 0x96c0, 5u * negative + 11u) ||
        !fetch_line_count(t, 0x96d0, 14)) return false;
  }
  if (!advance(t, t->ram_wait) || !fetch_span(t, return_address, 1)) return false;
  for (unsigned i = 0; i < 2; ++i)
    endpoints[i] = (SuperFxCameraWordPoint){line.after[i].x, line.after[i].y,
                                           line.after[i].z};
  *status = line.status;
  return true;
}

/* Whole three-term signed dot product, one semantic operation. All retail
 * occurrences share22 contiguous fetches, three original long products and
 * three RAM coefficient words. No data requests are issued between reads.
 * base identifies its declared code footprint, never an opcode stream. */
static bool dust_dot_product(SuperFxSemanticTiming *t, uint16_t base) {
  const uint64_t multiply = ((t->cfgr & 0x20u) ? 3u : 7u) * cache_cost(t);
  return fetch_span(t, (uint16_t)(base + 1u), 3) &&
      advance(t, t->ram_wait) &&
      fetch_span(t, (uint16_t)(base + 4u), 2) && advance(t, multiply) &&
      fetch_span(t, (uint16_t)(base + 6u), 7) && advance(t, multiply) &&
      fetch_span(t, (uint16_t)(base + 13u), 8) && advance(t, multiply) &&
      fetch_span(t, (uint16_t)(base + 21u), 2);
}

/* Begins at the appropriate actual regeneration entry, with up to four
 * pointer advances still due. One whole PRNG/respawn transaction updates
 * the seed and the original particle's three coordinates, then retries the
 * same particle. It does not decrement the accepted-particle count. */
static bool dust_regenerate(SuperFxSemanticTiming *t,
                            SuperFxDustTrialKind reason) {
  if (reason == kSuperFxDustRejectX && !fetch_span(t, 0xa96c, 4)) return false;
  if (reason == kSuperFxDustRejectY && !fetch_span(t, 0xa96e, 2)) return false;
  if (!fetch_span(t, 0xa970, 6) || !advance(t, t->ram_wait) ||
      !fetch_span(t, 0xa976, 54) || !publish_word(t) ||
      !dust_dot_product(t, 0xa9ab) ||
      !fetch_span(t, 0xa9c2, 5) || !publish_word(t) ||
      !fetch_span(t, 0xa9c7, 2) || !dust_dot_product(t, 0xa9c8) ||
      !fetch_span(t, 0xa9df, 5) || !publish_word(t) ||
      !fetch_span(t, 0xa9e4, 2) || !dust_dot_product(t, 0xa9e5) ||
      !fetch_span(t, 0xa9fc, 5) || !publish_word(t) ||
      !fetch_span(t, 0xaa01, 8) || !fetch_span(t, 0xa8b9, 1)) return false;
  return true;
}

/* One whole original trial: range test and view rotation, then either
 * regenerate/retry or publish the accepted rotated Z/X/Y triple. */
static bool dust_rotate_trial(SuperFxSemanticTiming *t,
                               const SuperFxDustTrialTiming *p, bool last) {
  if (!fetch_span(t, 0xa8ba, 6) || !fetch_span(t, 0xa8c0, 1) ||
      !advance(t, t->ram_wait) || !fetch_span(t, 0xa8c1, 11) ||
      !fetch_span(t, p->x_first ? 0xa8d5 : 0xa8cc, 1)) return false;
  if (!p->x_first) {
    if (!fetch_span(t, 0xa8cd, 4) ||
        !fetch_span(t, p->kind == kSuperFxDustRejectX ? 0xa8d1 : 0xa8d5, 1))
      return false;
    if (p->kind == kSuperFxDustRejectX)
      return fetch_span(t, 0xa8d2, 3) && fetch_span(t, 0xa96b, 1) &&
          dust_regenerate(t, p->kind);
  }
  if (!fetch_span(t, 0xa8d6, 1) || !advance(t, t->ram_wait) ||
      !fetch_span(t, 0xa8d7, 11) ||
      !fetch_span(t, p->y_first ? 0xa8eb : 0xa8e2, 1)) return false;
  if (!p->y_first) {
    if (!fetch_span(t, 0xa8e3, 4) ||
        !fetch_span(t, p->kind == kSuperFxDustRejectY ? 0xa8e7 : 0xa8eb, 1))
      return false;
    if (p->kind == kSuperFxDustRejectY)
      return fetch_span(t, 0xa8e8, 3) && fetch_span(t, 0xa96d, 1) &&
          dust_regenerate(t, p->kind);
  }
  if (!fetch_span(t, 0xa8ec, 1) || !advance(t, t->ram_wait) ||
      !fetch_span(t, 0xa8ed, 17) ||
      !fetch_span(t, p->z_first ? 0xa907 : 0xa8fe, 1)) return false;
  if (!p->z_first) {
    if (!fetch_span(t, 0xa8ff, 4) ||
        !fetch_span(t, p->kind == kSuperFxDustRejectZ ? 0xa903 : 0xa907, 1))
      return false;
    if (p->kind == kSuperFxDustRejectZ)
      return fetch_span(t, 0xa904, 3) && fetch_span(t, 0xa96f, 1) &&
          dust_regenerate(t, p->kind);
  }
  if (!dust_dot_product(t, 0xa907) || !fetch_span(t, 0xa91e, 4) ||
      !fetch_span(t, p->kind == kSuperFxDustRejectViewZ ? 0xa922 : 0xa926, 1))
    return false;
  if (p->kind == kSuperFxDustRejectViewZ)
    return fetch_span(t, 0xa923, 3) && fetch_span(t, 0xa96f, 1) &&
        dust_regenerate(t, p->kind);

  if (!fetch_span(t, 0xa927, 1) || !publish_word(t) ||
      !fetch_span(t, 0xa928, 2) || !dust_dot_product(t, 0xa929) ||
      !fetch_span(t, 0xa940, 1) || !publish_word(t) ||
      !fetch_span(t, 0xa941, 2) || !dust_dot_product(t, 0xa942) ||
      !fetch_span(t, 0xa959, 1) || !publish_word(t) ||
      !fetch_span(t, 0xa95a, 5) || !advance(t, t->ram_wait) ||
      !fetch_span(t, 0xa95f, 2) || !publish_word(t) ||
      !fetch_span(t, 0xa961, 2) ||
      !fetch_span(t, last ? 0xa967 : 0xa963, 1)) return false;
  return fetch_span(t, last ? 0xa968 : 0xa964, 3) &&
      fetch_span(t, last ? 0xaa09 : 0xa8b9, 1);
}

/* One original projected dust point, entered AA18 prefetched. Returns at
 * AAC3 prefetched; caller owns the shared accepted-count/return phase. */
static bool dust_project_point(SuperFxSemanticTiming *t,
                               const SuperFxDustPointTiming *p) {
  const uint64_t d = bus_cost(t);
  const uint64_t multiply = ((t->cfgr & 0x20u) ? 3u : 7u) * cache_cost(t);
  if (!fetch_span(t, 0xaa19, 2) || !advance(t, t->ram_wait) ||
      !fetch_span(t, 0xaa1b, 14) ||
      !fetch_span(t, p->behind ? 0xaa29 : 0xaa2d, 1)) return false;
  if (p->behind)
    return fetch_span(t, 0xaa2a, 3) && fetch_span(t, 0xaac3, 1);
  if (!fetch_span(t, 0xaa2e, 9) ||
      !fetch_span(t, p->far_clamped ? 0xaa37 : 0xaa3a, 1)) return false;
  if (p->far_clamped && !fetch_span(t, 0xaa38, 3)) return false;
  if (!fetch_span(t, 0xaa3b, 6) ||
      !fetch_span(t, p->depth_relation == 2 ? 0xaa54 : 0xaa41, 1)) return false;
  if (p->depth_relation != 2) {
    if (!fetch_span(t, 0xaa42, 2) ||
        !fetch_span(t, p->depth_relation == 1 ? 0xaa54 : 0xaa44, 1)) return false;
    if (p->depth_relation == 0)
      return fetch_span(t, 0xaa45, 15) && fetch_span(t, 0xaac3, 1);
  }

  if (!fetch_span(t, 0xaa55, 8)) return false;
  t->rom_wait = (uint32_t)d;
  if (!fetch_span(t, 0xaa5d, 2) || !advance(t, t->rom_wait) ||
      !fetch_span(t, 0xaa5f, 1)) return false;
  t->rom_wait = (uint32_t)d;
  if (!fetch_span(t, 0xaa60, 3) || !advance(t, t->rom_wait) ||
      !fetch_span(t, 0xaa63, 2) || !advance(t, multiply) ||
      !fetch_span(t, 0xaa65, 13) ||
      !fetch_span(t, p->kind == kSuperFxDustClipX ? 0xaac3 : 0xaa72, 1))
    return false;
  if (p->kind == kSuperFxDustClipX) return true;
  if (!fetch_span(t, 0xaa73, 2) || !advance(t, multiply) ||
      !fetch_span(t, 0xaa75, 13) ||
      !fetch_span(t, p->kind == kSuperFxDustClipY ? 0xaac3 : 0xaa82, 1))
    return false;
  if (p->kind == kSuperFxDustClipY) return true;

  if (!fetch_span(t, 0xaa83, 8) ||
      !fetch_span(t, p->depth_colour_reset ? 0xaa8b : 0xaa8c, 1)) return false;
  if (p->depth_colour_reset && !fetch_span(t, 0xaa8c, 1)) return false;
  if (!fetch_span(t, 0xaa8d, 4) || !advance(t, t->ram_wait) ||
      !fetch_span(t, 0xaa91, 5) ||
      !fetch_span(t, p->colour_kind == kSuperFxDustStars ? 0xaaa6 : 0xaa96, 1))
    return false;
  if (p->colour_kind == kSuperFxDustStars) {
    if (!fetch_span(t, 0xaaa7, 5)) return false;
    t->rom_wait = (uint32_t)d;
    if (!fetch_span(t, 0xaaac, 11)) return false;
    /* The source counter chooses a palette subtable; ADD R14 issues a new
     * ROM request at AAB5, immediately before the consuming GETB. */
    t->rom_wait = (uint32_t)d;
    if (!fetch_span(t, 0xaab7, 1) || !advance(t, t->rom_wait)) return false;
  } else {
    if (!fetch_span(t, 0xaa97, 2) ||
        !fetch_span(t, p->colour_kind == kSuperFxDustPollen ? 0xaaa1 : 0xaa99, 1))
      return false;
    if (p->colour_kind == kSuperFxDustPollen) {
      if (!fetch_span(t, 0xaaa2, 4) || !fetch_span(t, 0xaab7, 1)) return false;
    } else {
      if (!fetch_span(t, 0xaa9a, 5)) return false;
      t->rom_wait = (uint32_t)d;
      if (!fetch_span(t, 0xaa9f, 2) || !fetch_span(t, 0xaab6, 1) ||
          !fetch_span(t, 0xaab7, 1) || !advance(t, t->rom_wait)) return false;
    }
  }
  t->colr = p->colour;
  if (!fetch_span(t, 0xaab8, 2) || !plot_span(t, p->x, p->y, 1) ||
      !fetch_span(t, 0xaaba, 7) ||
      !fetch_span(t, p->second_plot ? 0xaac1 : 0xaac3, 1)) return false;
  if (p->second_plot &&
      (!fetch_span(t, 0xaac2, 2) ||
       !plot_span(t, p->x, (uint8_t)(p->y + 1u), 1))) return false;
  return true;
}

bool superfx_semantic_timing_dust(
    SuperFxSemanticTiming *t, const SuperFxDustTrialTiming *trials,
    uint32_t trial_count, const SuperFxDustPointTiming points[120]) {
  if (!t || !t->valid || t->pbr != 1 || !trials || !trial_count || !points)
    return false;
  unsigned accepted = 0;
  for (uint32_t i = 0; i < trial_count; ++i) {
    const SuperFxDustTrialTiming *p = &trials[i];
    if ((unsigned)p->kind > kSuperFxDustAccepted ||
        (p->kind == kSuperFxDustRejectX && p->x_first) ||
        (p->kind == kSuperFxDustRejectY && p->y_first) ||
        (p->kind == kSuperFxDustRejectZ && p->z_first)) return false;
    if (p->kind == kSuperFxDustAccepted && ++accepted > 120) return false;
  }
  if (accepted != 120 || trials[trial_count - 1u].kind != kSuperFxDustAccepted)
    return false;
  for (unsigned i = 0; i < 120; ++i) {
    const SuperFxDustPointTiming *p = &points[i];
    if (p->depth_relation > 2 || (unsigned)p->kind > kSuperFxDustDraw ||
        (unsigned)p->colour_kind > kSuperFxDustPollen ||
        (p->far_clamped && p->depth_relation != 2) ||
        (p->second_plot && (p->behind || p->depth_relation == 0 ||
                            p->kind != kSuperFxDustDraw))) return false;
  }

  if (!fetch_span(t, 0xa8a7, 3) || !publish_word(t) ||
      !fetch_span(t, 0xa8aa, 4) || !advance(t, t->rom_wait)) return false;
  t->rombr = 0x14;
  if (!fetch_span(t, 0xa8ae, 11) || !publish_word(t) ||
      !fetch_span(t, 0xa8b9, 1)) return false;
  rebase_cache(t, 0xa8b0);
  for (uint32_t i = 0; i < trial_count; ++i)
    if (!dust_rotate_trial(t, &trials[i], i + 1u == trial_count)) return false;

  if (!fetch_span(t, 0xaa0a, 14) || !publish_word(t) ||
      !fetch_span(t, 0xaa18, 1)) return false;
  t->por = 0;
  rebase_cache(t, 0xaa10);
  for (unsigned i = 0; i < 120; ++i) {
    if (!dust_project_point(t, &points[i]) ||
        !fetch_span(t, 0xaac4, 3) || !advance(t, t->ram_wait) ||
        !fetch_span(t, 0xaac7, 2) || !publish_word(t) ||
        !fetch_span(t, 0xaac9, 2) ||
        !fetch_span(t, i == 119 ? 0xaacf : 0xaacb, 1)) return false;
    if (i != 119 &&
        (!fetch_span(t, 0xaacc, 3) || !fetch_span(t, 0xaa18, 1))) return false;
  }
  return fetch_span(t, 0xaad0, 3) && advance(t, t->ram_wait) &&
      fetch_span(t, 0xac44, 1);
}

bool superfx_semantic_timing_view(
    SuperFxSemanticTiming *t, uint16_t head, bool shadow,
    SuperFxViewSemanticCallee *callee, void *context) {
  if (!t || !t->valid || t->pbr != 1 || !callee) return false;
  const uint16_t return_address = shadow ? 0xac5a : 0xac63;
  if (!fetch_span(t, 0xac98, 4) || !advance(t, t->ram_wait) ||
      !fetch_span(t, 0xac9c, 4) ||
      !fetch_span(t, head ? 0xaca2 : 0xaca0, 1)) return false;
  if (!head)
    return fetch_span(t, 0xaca1, 1) && fetch_span(t, return_address, 1);

  /* Preserve the whole-view caller, leaving the first complete object
   * operation atACA6prefetched. Its pending stack high byte stays live. */
  if (!fetch_span(t, 0xaca3, 2) || !publish_word(t) ||
      !fetch_span(t, 0xaca5, 2)) return false;
  uint64_t visited[1024] = {0};
  uint16_t address = head;
  for (;;) {
    const uint64_t bit = UINT64_C(1) << (address & 63u);
    uint64_t *word = &visited[address >> 6];
    if (*word & bit) return false; /* revisits need a separate mutable-list proof */
    *word |= bit;
    SuperFxViewRecordTimingInput record = {address, 0, 0, shadow};
    if (!callee(context, NULL, kSuperFxViewBeginRecord, &record) ||
        record.address != address || record.shadow != shadow) return false;

    SuperFxViewSemanticStage stage;
    if ((shadow && !(record.flags & 0x0cu)) ||
        (!shadow && (record.flags & 0x04u))) stage = kSuperFxViewSkipRecord;
    else if (record.flags & 0x10u) stage = kSuperFxViewParticleObject;
    else if (record.flags & 0x40u) stage = kSuperFxViewText;
    else if (!shadow && (record.flags & 0x20u)) stage = kSuperFxViewScaledSprite;
    else stage = kSuperFxViewShape;
    const uint64_t before = t->clocks;
    if (!callee(context, t, stage, &record) || !t->valid ||
        t->clocks <= before || t->pbr != 1) return false;

    /* Restore the source record pointer, then observe its next link. Reads
     * synchronize pending source stores at their actual phase boundaries. */
    if (!fetch_span(t, 0xaf6d, 4) || !advance(t, t->ram_wait) ||
        !fetch_span(t, 0xaf71, 2) || !advance(t, t->ram_wait) ||
        !callee(context, NULL, kSuperFxViewReadNext, &record) ||
        record.address != address || record.shadow != shadow ||
        !fetch_span(t, 0xaf73, 4) ||
        !fetch_span(t, record.next ? 0xaf77 : 0xaf7b, 1)) return false;
    if (!record.next) break;
    if (!fetch_span(t, 0xaf78, 3) || !fetch_span(t, 0xaca6, 1)) return false;
    address = record.next;
  }
  return fetch_span(t, 0xaf7c, 5) && advance(t, t->ram_wait) &&
      fetch_span(t, return_address, 1);
}

bool superfx_semantic_timing_view_record_prefix(
    SuperFxSemanticTiming *t, uint8_t flags, bool shadow, bool *skipped) {
  if (!t || !t->valid || t->pbr != 1 || !skipped) return false;
  const uint32_t d = bus_cost(t);
  /* Original ROM-bank selection, per-record particle counter clear and
   * preservation of the linked-list pointer. Each source write remains
   * buffered across the following source data reads. */
  if (!fetch_span(t, 0xaca7, 3) || !advance(t, t->rom_wait)) return false;
  t->rombr = 0;
  if (!fetch_span(t, 0xacaa, 3) || !publish_word(t) ||
      !fetch_span(t, 0xacad, 2) || !publish_word(t) ||
      !fetch_span(t, 0xacaf, 8) || !advance(t, t->ram_wait) ||
      !fetch_span(t, 0xacb7, 3) || !publish_word(t) ||
      !fetch_span(t, 0xacba, 3) || !advance(t, t->ram_wait) ||
      !fetch_span(t, 0xacbd, 3) || !publish_word(t) ||
      !fetch_span(t, 0xacc0, 3) || !advance(t, t->ram_wait) ||
      !fetch_span(t, 0xacc3, 3) || !publish_word(t) ||
      !fetch_span(t, 0xacc6, 4) || !advance(t, t->ram_wait) ||
      !fetch_span(t, 0xacca, 3) || !advance(t, t->ram_wait) ||
      !fetch_span(t, 0xaccd, 5) || !advance(t, t->ram_wait) ||
      !fetch_span(t, 0xacd2, 3) ||
      !fetch_span(t, shadow ? 0xacd5 : 0xad13, 1)) return false;

  if (!shadow) {
    if (!fetch_span(t, 0xad14, 6) ||
        !fetch_span(t, (flags & 4u) ? 0xad1a : 0xad1e, 1)) return false;
    if (flags & 4u) {
      if (!fetch_span(t, 0xad1b, 3) || !fetch_span(t, 0xaf6c, 1)) return false;
      *skipped = true;
      return true;
    }
    if (!fetch_span(t, 0xad1f, 7) || !advance(t, t->ram_wait) ||
        !fetch_span(t, 0xad26, 3) || !publish_word(t) ||
        !fetch_span(t, 0xad29, 3) || !advance(t, t->ram_wait) ||
        !fetch_span(t, 0xad2c, 3) || !publish_word(t) ||
        !fetch_span(t, 0xad2f, 3) || !advance(t, t->ram_wait) ||
        !fetch_span(t, 0xad32, 3) || !publish_word(t)) return false;
    *skipped = false;
    return true;
  }

  /* True-colour shadow selects0054=1000, otherwise0; the actual word
   * publication precedes the source shadow-eligibility test. */
  if (!fetch_span(t, 0xacd6, 8) ||
      !fetch_span(t, (flags & 4u) ? 0xacde : 0xace1, 1) ||
      ((flags & 4u) && !fetch_span(t, 0xacdf, 3)) ||
      !fetch_span(t, 0xace2, 3) || !publish_word(t) ||
      !fetch_span(t, 0xace5, 6) ||
      !fetch_span(t, (flags & 0x0cu) ? 0xacef : 0xaceb, 1)) return false;
  if (!(flags & 0x0cu)) {
    if (!fetch_span(t, 0xacec, 3) || !fetch_span(t, 0xaf6c, 1)) return false;
    *skipped = true;
    return true;
  }

  /* Resolve the original shadow-header pointer as one semantic ROM word.
   * Code fetches may share that ROM bus; retain the two real issue points. */
  if (!fetch_span(t, 0xacf0, 5)) return false;
  t->rom_wait = d;
  if (!fetch_span(t, 0xacf5, 2) || !advance(t, t->rom_wait) ||
      !fetch_span(t, 0xacf7, 1)) return false;
  t->rom_wait = d;
  if (!fetch_span(t, 0xacf8, 3) || !advance(t, t->rom_wait) ||
      !fetch_span(t, 0xacfb, 1) || !advance(t, t->ram_wait) ||
      !fetch_span(t, 0xacfc, 3) || !publish_word(t) ||
      !fetch_span(t, 0xacff, 3) || !advance(t, t->ram_wait) ||
      !fetch_span(t, 0xad02, 3) || !publish_word(t) ||
      !fetch_span(t, 0xad05, 3) || !advance(t, t->ram_wait) ||
      !fetch_span(t, 0xad08, 3) || !publish_word(t) ||
      !fetch_span(t, 0xad0b, 8) || !fetch_span(t, 0xad34, 1)) return false;
  *skipped = false;
  return true;
}

bool superfx_semantic_timing_view_record_classification(
    SuperFxSemanticTiming *t, uint8_t flags, bool shadow,
    SuperFxViewSemanticStage *stage) {
  if (!t || !t->valid || t->pbr != 1 || !stage ||
      (shadow && !(flags & 0x0cu)) || (!shadow && (flags & 4u))) return false;
  if (!fetch_span(t, 0xad35, 11) ||
      !fetch_span(t, (flags & 0x10u) ? 0xad40 : 0xad94, 1)) return false;
  if (flags & 0x10u) {
    *stage = kSuperFxViewParticleObject;
    return true;
  }
  if (!fetch_span(t, 0xad95, 6) ||
      !fetch_span(t, (flags & 0x40u) ? 0xad9b : 0xadd5, 1)) return false;
  *stage = (flags & 0x40u) ? kSuperFxViewText :
      (!shadow && (flags & 0x20u)) ? kSuperFxViewScaledSprite : kSuperFxViewShape;
  return true;
}

static bool view_material_colour(SuperFxSemanticTiming *t,
                                  const SuperFxViewMaterialTimingInput *in) {
  const uint32_t d = bus_cost(t);
  const bool flash = (in->flags & 2u) != 0, special = (in->flags & 1u) != 0;
  const bool sprite = (in->flags & 0x20u) != 0;
  if (!fetch_span(t, 0xadd6, 6) ||
      !fetch_span(t, flash ? 0xadf5 : 0xaddc, 1)) return false;
  uint16_t fixed_colour = 0;
  if (flash) {
    if (!fetch_span(t, 0xadf6, 6) ||
        !fetch_span(t, sprite ? 0xae0c : 0xadfc, 1)) return false;
    if (!sprite) {
      if (!fetch_span(t, 0xadfd, 6) ||
          !fetch_span(t, special ? 0xadec : 0xae03, 1)) return false;
      fixed_colour = special ? 0xadec : 0xae03;
    }
  } else {
    if (!fetch_span(t, 0xaddd, 6) ||
        !fetch_span(t, special ? 0xade3 : 0xae0c, 1)) return false;
    if (special) fixed_colour = 0xade3;
  }
  if (fixed_colour) {
    return fetch_span(t, (uint16_t)(fixed_colour + 1u), 6) && publish_word(t) &&
        fetch_span(t, (uint16_t)(fixed_colour + 7u), 2) && fetch_span(t, 0xae31, 1);
  }

  if (!fetch_span(t, 0xae0d, 1) || !advance(t, t->ram_wait) ||
      !fetch_span(t, 0xae0e, 4) ||
      !fetch_span(t, in->record_colour ? 0xae2e : 0xae12, 1)) return false;
  if (!in->record_colour) {
    if (!fetch_span(t, 0xae13, 5)) return false;
    t->rom_wait = d;
    if (!fetch_span(t, 0xae18, 1) || !advance(t, t->rom_wait) ||
        !fetch_span(t, 0xae19, 1)) return false;
    t->rom_wait = d;
    if (!fetch_span(t, 0xae1a, 2) || !advance(t, t->rom_wait) ||
        !fetch_span(t, 0xae1c, 7) ||
        !fetch_span(t, in->header_colour == 0x8213u ? 0xae23 : 0xae2e, 1))
      return false;
    if (in->header_colour == 0x8213u) {
      if (!fetch_span(t, 0xae24, 4) || !advance(t, t->ram_wait) ||
          !fetch_span(t, 0xae28, 4) ||
          !fetch_span(t, in->default_colour ? 0xae2c : 0xae2e, 1) ||
          (in->default_colour && !fetch_span(t, 0xae2d, 2))) return false;
    }
  }
  return fetch_span(t, 0xae2f, 3) && publish_word(t);
}

/* Whole semantic LOD-header-pointer read. The code footprint contains its
 * low/high ROM consumers and returns the following opcode prefetched. */
static bool view_lod_pointer(SuperFxSemanticTiming *t, uint16_t base) {
  const uint32_t d = bus_cost(t);
  if (!fetch_span(t, (uint16_t)(base + 1u), 5)) return false;
  t->rom_wait = d;
  if (!fetch_span(t, (uint16_t)(base + 6u), 2) || !advance(t, t->rom_wait) ||
      !fetch_span(t, (uint16_t)(base + 8u), 1)) return false;
  t->rom_wait = d;
  return fetch_span(t, (uint16_t)(base + 9u), 3) && advance(t, t->rom_wait);
}

bool superfx_semantic_timing_view_material(
    SuperFxSemanticTiming *t, const SuperFxViewMaterialTimingInput *in) {
  if (!t || !t->valid || t->pbr != 1 || !in || (in->flags & 0x50u) ||
      (in->shadow && !(in->flags & 0x0cu)) ||
      (!in->shadow && (in->flags & 4u))) return false;
  const uint32_t d = bus_cost(t);
  if (!view_material_colour(t, in) || !fetch_span(t, 0xae32, 7)) return false;
  t->rom_wait = d;
  if (!fetch_span(t, 0xae39, 1) || !advance(t, t->rom_wait) ||
      !fetch_span(t, 0xae3a, 3) || !publish_word(t) ||
      !fetch_span(t, 0xae3d, 2) || !publish_word(t) ||
      !fetch_span(t, 0xae3f, 11) ||
      !fetch_span(t, in->depth >= 3000u ? 0xae5d : 0xae4a, 1)) return false;
  uint16_t lod = 0;
  if (in->depth >= 3000u) lod = 0xae5d;
  else {
    if (!fetch_span(t, 0xae4b, 7) ||
        !fetch_span(t, in->depth >= 2000u ? 0xae6b : 0xae52, 1)) return false;
    if (in->depth >= 2000u) lod = 0xae6b;
    else {
      if (!fetch_span(t, 0xae53, 7) ||
          !fetch_span(t, in->depth >= 1000u ? 0xae79 : 0xae5a, 1)) return false;
      if (in->depth >= 1000u) lod = 0xae79;
    }
  }
  if (lod) {
    if (!view_lod_pointer(t, lod)) return false;
    if (lod != 0xae79 &&
        (!fetch_span(t, (uint16_t)(lod + 12u), 2) || !fetch_span(t, 0xae84, 1)))
      return false;
  } else if (!fetch_span(t, 0xae5b, 2) || !fetch_span(t, 0xae84, 1)) return false;

  /* Selected header's point pointer, bank and face pointer. These remain
   * separate logical ROM transactions even when the data is already cached
   * by a native shape decoder; that host cache is not the original bus. */
  if (!fetch_span(t, 0xae85, 5)) return false;
  t->rom_wait = d;
  if (!fetch_span(t, 0xae8a, 1) || !advance(t, t->rom_wait) ||
      !fetch_span(t, 0xae8b, 1)) return false;
  t->rom_wait = d;
  if (!fetch_span(t, 0xae8c, 2) || !advance(t, t->rom_wait) ||
      !fetch_span(t, 0xae8e, 3) || !publish_word(t) ||
      !fetch_span(t, 0xae91, 5)) return false;
  t->rom_wait = d;
  if (!fetch_span(t, 0xae96, 1) || !advance(t, t->rom_wait) ||
      !fetch_span(t, 0xae97, 3) || !publish_word(t) ||
      !fetch_span(t, 0xae9a, 5)) return false;
  t->rom_wait = d;
  if (!fetch_span(t, 0xae9f, 1) || !advance(t, t->rom_wait) ||
      !fetch_span(t, 0xaea0, 1)) return false;
  t->rom_wait = d;
  if (!fetch_span(t, 0xaea1, 2) || !advance(t, t->rom_wait) ||
      !fetch_span(t, 0xaea3, 3) || !publish_word(t) ||
      !fetch_span(t, 0xaea6, 4) || !advance(t, t->ram_wait) ||
      !fetch_span(t, 0xaeaa, 2) || !advance(t, t->ram_wait) ||
      !fetch_span(t, 0xaeac, 4) || !publish_word(t) ||
      !fetch_span(t, 0xaeb0, 2) || !advance(t, t->ram_wait) ||
      !fetch_span(t, 0xaeb2, 3) || !publish_word(t) ||
      !fetch_span(t, 0xaeb5, 3) || !advance(t, t->ram_wait) ||
      !fetch_span(t, 0xaeb8, 3) || !publish_word(t) ||
      !fetch_span(t, 0xaebb, 1)) return false;
  return true;
}

static bool view_draw_callee(SuperFxSemanticTiming *t,
                              SuperFxViewDrawCallee *callee, void *context,
                              SuperFxViewDrawOperation operation) {
  const uint64_t before = t->clocks;
  return callee && callee(context, t, operation) && t->valid &&
      t->pbr == 1 && t->clocks > before;
}

bool superfx_semantic_timing_view_draw(
    SuperFxSemanticTiming *t, const SuperFxViewDrawTimingInput *in,
    SuperFxViewDrawCallee *callee, void *context) {
  if (!t || !t->valid || t->pbr != 1 || !in || (in->flags & 0x50u) ||
      (in->shadow && !(in->flags & 0x0cu)) ||
      (!in->shadow && (in->flags & 4u))) return false;
  const uint32_t d = bus_cost(t);
  if (!fetch_span(t, 0xaebc, 6) ||
      !fetch_span(t, (in->flags & 0x20u) ? 0xaec2 : 0xaef5, 1)) return false;
  if (in->flags & 0x20u) {
    if (!fetch_span(t, 0xaec3, 3) || !advance(t, t->ram_wait) ||
        !fetch_span(t, 0xaec6, 3) ||
        !fetch_span(t, in->shadow ? 0xaef5 : 0xaec9, 1)) return false;
    if (!in->shadow) {
      if (!fetch_span(t, 0xaeca, 3) || !advance(t, t->rom_wait)) return false;
      t->rombr = 0;
      if (!fetch_span(t, 0xaecd, 5)) return false;
      t->rom_wait = d;
      if (!fetch_span(t, 0xaed2, 1) || !advance(t, t->rom_wait) ||
          !fetch_span(t, 0xaed3, 1)) return false;
      t->rom_wait = d;
      if (!fetch_span(t, 0xaed4, 2) || !advance(t, t->rom_wait) ||
          !fetch_span(t, 0xaed6, 3) || !publish_word(t) ||
          !fetch_span(t, 0xaed9, 2) || !advance(t, t->ram_wait) ||
          !fetch_span(t, 0xaedb, 3) || !publish_word(t) ||
          !fetch_span(t, 0xaede, 3) || !advance(t, t->ram_wait) ||
          !fetch_span(t, 0xaee1, 4) || !publish_word(t) ||
          !fetch_span(t, 0xaee5, 3) || !advance(t, t->ram_wait) ||
          !fetch_span(t, 0xaee8, 4) ||
          !fetch_span(t, in->points_nonzero ? 0xaeec : 0xaef1, 1)) return false;
      if (in->points_nonzero &&
          (!fetch_span(t, 0xaeed, 4) || !fetch_span(t, 0xcca8, 1) ||
           !view_draw_callee(t, callee, context, kSuperFxViewDrawSpriteCCA8)))
        return false;
      return fetch_span(t, 0xaef2, 3) && fetch_span(t, 0xaf6c, 1);
    }
  }

  /* Original normal/shadow shape attributes, even if its face stream is
   * empty or its whole-object bounds later reject it. */
  if (!fetch_span(t, 0xaef6, 2) || !advance(t, t->ram_wait) ||
      !fetch_span(t, 0xaef8, 3) || !publish_word(t) ||
      !fetch_span(t, 0xaefb, 4) || !advance(t, t->ram_wait) ||
      !fetch_span(t, 0xaeff, 4) || !publish_word(t) ||
      !fetch_span(t, 0xaf03, 3) || !advance(t, t->ram_wait) ||
      !fetch_span(t, 0xaf06, 4) || !publish_word(t) ||
      !fetch_span(t, 0xaf0a, 4) || !advance(t, t->ram_wait) ||
      !fetch_span(t, 0xaf0e, 4) ||
      !fetch_span(t, in->faces_nonzero ? 0xaf12 : 0xaf6c, 1)) return false;
  if (!in->faces_nonzero) return true;

  if (!fetch_span(t, 0xaf13, 3) || !advance(t, t->rom_wait)) return false;
  t->rombr = 0;
  if (!fetch_span(t, 0xaf16, 4)) return false;
  t->rom_wait = d;
  if (!fetch_span(t, 0xaf1a, 2) || !advance(t, t->rom_wait) ||
      !fetch_span(t, 0xaf1c, 1)) return false;
  t->rom_wait = d;
  if (!fetch_span(t, 0xaf1d, 3) || !advance(t, t->rom_wait) ||
      !fetch_span(t, 0xaf20, 3) || !advance(t, t->ram_wait) ||
      !fetch_span(t, 0xaf23, 4)) return false;
  bool rejected = signed_word((uint16_t)in->camera_z + in->base_size) < 0;
  if (!fetch_span(t, rejected ? 0xaf63 : 0xaf27, 1)) return false;
  if (!rejected) {
    const uint16_t radius = (uint16_t)(2u * in->base_size);
    const int32_t z = in->camera_z;
    const int32_t half_depth = z >= 0 ? z / 2 : -((-z + 1) / 2);
    const bool x_negative = in->camera_x < 0;
    const int32_t x_bound = x_negative
        ? -(int32_t)radius - in->camera_x - half_depth
        : (int32_t)in->camera_x - radius - half_depth;
    rejected = signed_word((uint32_t)x_bound) >= 0;
    if (!fetch_span(t, 0xaf28, 7) || !advance(t, t->ram_wait) ||
        !fetch_span(t, 0xaf2f, 4) ||
        !fetch_span(t, x_negative ? 0xaf3d : 0xaf33, 1)) return false;
    if (x_negative) {
      if (!fetch_span(t, 0xaf3e, 7) ||
          !fetch_span(t, rejected ? 0xaf63 : 0xaf45, 1)) return false;
    } else {
      if (!fetch_span(t, 0xaf34, 5) ||
          !fetch_span(t, rejected ? 0xaf63 : 0xaf39, 1) ||
          (!rejected && (!fetch_span(t, 0xaf3a, 3) ||
                         !fetch_span(t, 0xaf45, 1)))) return false;
    }
    if (!rejected) {
      const bool y_negative = in->camera_y < 0;
      const int32_t y_bound = y_negative
          ? -(int32_t)radius - in->camera_y - half_depth
          : (int32_t)in->camera_y - radius - half_depth;
      rejected = signed_word((uint32_t)y_bound) >= 0;
      if (!fetch_span(t, 0xaf46, 3) || !advance(t, t->ram_wait) ||
          !fetch_span(t, 0xaf49, 4) ||
          !fetch_span(t, y_negative ? 0xaf57 : 0xaf4d, 1) ||
          !fetch_span(t, y_negative ? 0xaf58 : 0xaf4e, y_negative ? 7u : 5u) ||
          !fetch_span(t, rejected ? 0xaf63 : y_negative ? 0xaf5f : 0xaf53, 1))
        return false;
      if (!rejected &&
          (!fetch_span(t, y_negative ? 0xaf60 : 0xaf54, 3) ||
           !fetch_span(t, 0xaf67, 1))) return false;
    }
  }
  if (rejected)
    return fetch_span(t, 0xaf64, 3) && fetch_span(t, 0xaf6c, 1);
  return fetch_span(t, 0xaf68, 4) && fetch_span(t, 0x8456, 1) &&
      view_draw_callee(t, callee, context, kSuperFxViewDrawObject8456);
}

/* Whole material/depth-table selection before the matrix CACHE. Each tested
 * threshold requests the following byte, even when this threshold wins. */
static bool object_material_init(SuperFxSemanticTiming *t,
                                  const SuperFxObjectTimingInput *in) {
  const uint32_t d = bus_cost(t);
  if (!fetch_span(t, 0x8457, 3) || !advance(t, t->ram_wait) ||
      !fetch_span(t, 0x845a, 3) ||
      !fetch_span(t, in->shadow ? 0x845d : 0x8479, 1)) return false;
  if (in->shadow) {
    if (!fetch_span(t, 0x845e, 2) || !publish_word(t) ||
        !fetch_span(t, 0x8460, 6) || !fetch_span(t, 0x846b, 1) ||
        !fetch_span(t, 0x846c, 9) || !advance(t, t->ram_wait) ||
        !fetch_span(t, 0x8475, 4) || !fetch_span(t, 0x8485, 3) ||
        !publish_word(t)) return false;
  } else {
    if (!fetch_span(t, 0x847a, 2) || !publish_word(t) ||
        !fetch_span(t, 0x847c, 6) || !advance(t, t->ram_wait) ||
        !fetch_span(t, 0x8482, 6) || !publish_word(t)) return false;
  }
  if (!fetch_span(t, 0x8488, 2) || !publish_word(t) ||
      !fetch_span(t, 0x848a, 6) || !advance(t, t->rom_wait)) return false;
  t->rombr = 3;
  if (!fetch_span(t, 0x8490, 4) || !advance(t, t->rom_wait) ||
      !fetch_span(t, 0x8494, 3) || !advance(t, t->ram_wait)) return false;
  t->rom_wait = d; /* original LMS R14 [0050] */
  if (!fetch_span(t, 0x8497, 3) || !advance(t, t->ram_wait) ||
      !fetch_span(t, 0x849a, 3) ||
      !fetch_span(t, in->depth_offset ? 0x849d : 0x84a5, 1)) return false;
  if (in->depth_offset) {
    if (!fetch_span(t, 0x849e, 8)) return false;
    t->rom_wait = d; /* selected override depth-table pointer */
  }
  if (!fetch_span(t, 0x84a6, 3) || !advance(t, t->ram_wait) ||
      !fetch_span(t, 0x84a9, 3) || !advance(t, t->rom_wait)) return false;
  /* Three semantic threshold tests; selected group3 means all three failed.
   * The body lengths reflect the source's actual threshold-selection arms,
   * not a guess from final material or the number of visible primitives. */
  for (unsigned threshold = 0; threshold < 3; ++threshold) {
    const uint16_t p = (uint16_t)(0x84abu + threshold * 0x12u);
    if (!fetch_span(t, (uint16_t)(p + 1u), 1)) return false;
    t->rom_wait = d; /* INC R14 after reading this threshold */
    if (!fetch_span(t, (uint16_t)(p + 2u), 3)) return false;
    const bool selected = threshold == in->depth_group;
    if (!fetch_span(t, selected ? (uint16_t)(p + 5u)
                                : (uint16_t)(p + 15u), 1)) return false;
    if (selected) {
      if (!fetch_span(t, (uint16_t)(p + 6u), 9) ||
          !fetch_span(t, 0x84e4, 1)) return false;
      break;
    }
    if (threshold < 2) {
      /* SUB/ALT1/GETBH of the following threshold, entered prefetched. */
      if (!fetch_span(t, (uint16_t)(p + 16u), 3) ||
          !advance(t, t->rom_wait)) return false;
    } else if (!fetch_span(t, 0x84df, 6)) return false;
  }
  return fetch_span(t, 0x84e5, 3) && publish_word(t) &&
      fetch_span(t, 0x84e8, 3) && advance(t, t->ram_wait) &&
      fetch_span(t, 0x84eb, 4) && publish_word(t) &&
      fetch_span(t, 0x84ef, 1);
}

/* Direct unit/Y180 WORLD copy. This loop composes nine semantic matrix
 * elements, including the original optional negations and word publication. */
static bool object_direct_matrix(SuperFxSemanticTiming *t, bool y180,
                                  bool shadow) {
  uint16_t p = y180 ? 0x8585 : 0x8528;
  for (unsigned element = 0; element < 9; ++element) {
    const unsigned bytes = y180 && (element < 3 || element >= 6) ? 8u : 6u;
    if (!fetch_span(t, (uint16_t)(p + 1u), 3) ||
        !advance(t, t->ram_wait) ||
        !fetch_span(t, (uint16_t)(p + 4u), bytes - 3u) ||
        !publish_word(t)) return false;
    p = (uint16_t)(p + bytes);
  }
  if (!fetch_span(t, (uint16_t)(p + 1u), 3) ||
      !advance(t, t->ram_wait) ||
      !fetch_span(t, (uint16_t)(p + 4u), 6) ||
      !fetch_span(t, (uint16_t)(p + (shadow ? 10u : 19u)), 1)) return false;
  if (shadow) {
    for (unsigned row_element = 0; row_element < 3; ++row_element)
      if (!fetch_span(t, (uint16_t)(p + 11u + row_element * 3u), 3) ||
          !publish_word(t)) return false;
  }
  return fetch_span(t, (uint16_t)(p + 20u), 3) &&
      fetch_span(t, 0x8615, 1);
}

static bool object_general_matrix(SuperFxSemanticTiming *t, bool shadow) {
  if (!fetch_span(t, 0x85df, 7) || !fetch_span(t, 0x829f, 1) ||
      !superfx_semantic_timing_create_object_matrix(t) ||
      !fetch_span(t, 0x85e7, 7) || !fetch_span(t, 0x94fe, 1) ||
      !superfx_semantic_timing_transpose_object_matrix(t) ||
      !fetch_span(t, 0x85ef, 3) || !advance(t, t->ram_wait) ||
      !fetch_span(t, 0x85f2, 6) ||
      !fetch_span(t, shadow ? 0x85f8 : 0x860d, 1)) return false;
  if (shadow) {
    for (unsigned row_element = 0; row_element < 3; ++row_element)
      if (!fetch_span(t, (uint16_t)(0x85f9u + row_element * 3u), 3) ||
          !publish_word(t)) return false;
    return fetch_span(t, 0x8602, 7) && fetch_span(t, 0x952e, 1) &&
        superfx_semantic_timing_multiply_object_matrix(t, 0x8609) &&
        fetch_span(t, 0x860a, 3) && fetch_span(t, 0x8615, 1);
  }
  return fetch_span(t, 0x860e, 7) && fetch_span(t, 0x952e, 1) &&
      superfx_semantic_timing_multiply_object_matrix(t, 0x8615);
}

static bool object_transform_init(SuperFxSemanticTiming *t,
                                   const SuperFxObjectTimingInput *in) {
  rebase_cache(t, 0x84e0); /* actual CACHE84EE fetched84EF first */
  if (!fetch_span(t, 0x84f0, 2) || !fetch_span(t, 0x84f2, 3) ||
      !advance(t, t->ram_wait) || !fetch_span(t, 0x84f5, 4) ||
      !fetch_span(t, in->shift ? 0x84f9 : 0x84fd, 1)) return false;
  if (in->shift &&
      (!fetch_span(t, 0x84fa, 2) ||
       !fetch_line_count(t, 0x84f0, 2u * in->shift))) return false;
  if (!fetch_span(t, 0x84fe, 3) || !publish_word(t)) return false;
  for (unsigned axis = 0; axis < 3; ++axis) {
    const uint16_t p = (uint16_t)(0x8500u + 9u * axis);
    if (!fetch_span(t, (uint16_t)(p + 1u), 3) ||
        !advance(t, t->ram_wait) ||
        !fetch_span(t, (uint16_t)(p + 4u), 6) || !publish_word(t)) return false;
  }
  const bool xz = (in->angles[0] | in->angles[2]) != 0;
  if (!fetch_span(t, 0x851c, 4) ||
      !fetch_span(t, xz ? 0x8520 : 0x8524, 1)) return false;
  if (xz) {
    if (!fetch_span(t, 0x8521, 3) || !fetch_span(t, 0x85de, 1)) return false;
  } else {
    const uint16_t y = in->angles[1];
    if (!fetch_span(t, 0x8525, 3) ||
        !fetch_span(t, y ? 0x8575 : 0x8528, 1)) return false;
    if (!y) return object_direct_matrix(t, false, in->shadow);
    if (!fetch_span(t, 0x8576, 7) ||
        !fetch_span(t, y == 64u ? 0x857d : 0x8581, 1)) return false;
    if (y == 64u) {
      if (!fetch_span(t, 0x857e, 3) || !fetch_span(t, 0x85de, 1)) return false;
    } else {
      if (!fetch_span(t, 0x8582, 3) ||
          !fetch_span(t, y == 128u ? 0x8585 : 0x85de, 1)) return false;
      if (y == 128u) return object_direct_matrix(t, true, in->shadow);
    }
  }
  return object_general_matrix(t, in->shadow);
}

static bool object_lighting_and_stream_init(SuperFxSemanticTiming *t,
                                            const SuperFxObjectTimingInput *in) {
  const uint64_t d = bus_cost(t);
  const uint64_t multiply = ((t->cfgr & 0x20u) ? 3u : 7u) * cache_cost(t);
  for (unsigned constant = 0; constant < 3; ++constant)
    if (!fetch_span(t, (uint16_t)(0x8616u + constant * 6u), 6) ||
        !publish_word(t)) return false;
  for (unsigned light_axis = 0; light_axis < 3; ++light_axis)
    if (!fetch_span(t, (uint16_t)(0x8628u + light_axis * 3u), 3) ||
        !advance(t, t->ram_wait)) return false;
  for (unsigned output_axis = 0; output_axis < 3; ++output_axis) {
    const uint16_t p = (uint16_t)(0x8630u + output_axis * 27u);
    if (!fetch_span(t, (uint16_t)(p + 1u), 3) ||
        !advance(t, t->ram_wait) ||
        !fetch_span(t, (uint16_t)(p + 4u), 24) ||
        !advance(t, 3u * multiply) || !publish_word(t)) return false;
  }
  const bool small = ((uint16_t)(in->shift - 3u) & 0x8000u) != 0;
  if (!fetch_span(t, 0x8682, 3) || !advance(t, t->ram_wait) ||
      !fetch_span(t, 0x8685, 4) ||
      !fetch_span(t, small ? 0x8689 : 0x86c9, 1)) return false;
  if (small) {
    /* Nine matrix high bytes packed into five words. Between each store
     * and the next read are >=5cached fetches, so no high-byte residual
     * survives to a read. The final word remains pending at this boundary. */
    if (!fetch_span(t, 0x868a, 64) || !advance(t, 5u * d)) return false;
    t->ram_wait = (uint32_t)d;
  }
  if (!fetch_span(t, 0x86ca, 4) || !publish_word(t) ||
      !fetch_span(t, 0x86ce, 6) || !publish_word(t) ||
      !fetch_span(t, 0x86d4, 3) || !advance(t, t->ram_wait) ||
      !fetch_span(t, 0x86d7, 2) || !advance(t, t->rom_wait)) return false;
  t->rombr = in->shape_bank & 0x7fu;
  if (!fetch_span(t, 0x86d9, 3) || !advance(t, t->ram_wait)) return false;
  t->rom_wait = (uint32_t)d;
  return fetch_span(t, 0x86dc, 3) && publish_word(t) &&
      fetch_span(t, 0x86df, 4) && publish_word(t) &&
      fetch_span(t, 0x86e3, 2);
}

bool superfx_semantic_timing_finish_object(SuperFxSemanticTiming *t,
                                          uint16_t return_pc) {
  if (!t || !t->valid || t->pbr != 1) return false;
  return fetch_span(t, 0x8ebd, 6) && flush_pixel(t, 1) && flush_pixel(t, 0) &&
      advance(t, (uint64_t)planes(t) * bus_cost(t)) &&
      fetch_span(t, 0x8ec3, 6) && advance(t, t->ram_wait) &&
      fetch_span(t, return_pc, 1);
}

bool superfx_semantic_timing_object8456(
    SuperFxSemanticTiming *t, const SuperFxObjectTimingInput *in,
    SuperFxObjectSemanticCallee *callee, void *context) {
  if (!t || !t->valid || t->pbr != 1 || !in || in->depth_group > 3u ||
      !callee) return false;
  if (!object_material_init(t, in) || !object_transform_init(t, in) ||
      !object_lighting_and_stream_init(t, in)) goto incomplete;
  const uint64_t before = t->clocks;
  if (!callee(context, t, kSuperFxObjectPointFaceStreams) || !t->valid ||
      t->pbr != 1 || t->clocks <= before) goto incomplete;
  if (!superfx_semantic_timing_finish_object(t, in->shadow ? 0x8466 : 0xaf6c))
    goto incomplete;
  if (in->shadow &&
      (!fetch_span(t, 0x8467, 4) || !advance(t, t->ram_wait) ||
       !fetch_span(t, 0xaf6c, 1))) goto incomplete;
  return true;
incomplete:
  t->valid = false;
  return false;
}

static bool point_command_dispatch(SuperFxSemanticTiming *t, uint16_t consume,
                                    uint8_t opcode, uint16_t target) {
  /* GETB puts the raw data command into R15; its INC14 delay fetches the
   * actual LOW-half01:00xx table stub. Code bytes alias ROM80xx, but cache
   * addresses do not alias, so the logical fetch must retain00xx. */
  if (!fetch_span(t, (uint16_t)(consume + 1u), 2) ||
      !advance(t, t->rom_wait) || !fetch_span(t, opcode, 1)) return false;
  t->rom_wait = bus_cost(t);
  return fetch_span(t, (uint16_t)(opcode + 1u), 3) &&
      fetch_span(t, target, 1);
}

bool superfx_semantic_timing_shape_command(SuperFxSemanticTiming *t,
                                           uint16_t consume, uint8_t command) {
  if (!t || !t->valid || t->pbr != 1) return false;
  uint16_t target;
  switch (command) {
    case 0x00: target = 0x8ebc; break;
    case 0x04: target = 0x8938; break;
    case 0x08: case 0x4c: target = 0x8709; break;
    case 0x0c: target = 0x8a4b; break;
    case 0x10: target = 0x8c31; break;
    case 0x14: target = 0x8d14; break;
    case 0x18: case 0x24: case 0x2c: case 0x48: target = 0x86e7; break;
    case 0x1c: target = 0x86ec; break;
    case 0x20: target = 0x8700; break;
    case 0x28: target = 0x8ba4; break;
    case 0x30: target = 0x919a; break;
    case 0x34: target = 0x8790; break;
    case 0x38: target = 0x89af; break;
    case 0x3c: target = 0x8b81; break;
    case 0x40: target = 0x8b9f; break;
    case 0x44: target = 0x8b91; break;
    case 0x50: target = 0x8ca2; break;
    case 0x54: target = 0x8c8f; break;
    default: t->valid = false; return false;
  }
  if (!point_command_dispatch(t, consume, command, target)) {
    t->valid = false;
    return false;
  }
  return true;
}

bool superfx_semantic_timing_shape_return(SuperFxSemanticTiming *t,
                                          uint16_t return_pc) {
  return t && t->valid && t->pbr == 1 && fetch_span(t, 0x86e8, 4) &&
      advance(t, t->ram_wait) && fetch_span(t, return_pc, 1);
}

bool superfx_semantic_timing_visibilities(SuperFxSemanticTiming *t,
                                          bool onscreen, uint32_t count) {
  if (!t || !t->valid || t->pbr != 1 || !count || count > 65536u) return false;
  const uint64_t h = cache_cost(t), d = bus_cost(t);
  const uint64_t byte_multiply = (t->cfgr & 0x20u) ? 0 : h;
  const uint64_t long_multiply = ((t->cfgr & 0x20u) ? 3u : 7u) * h;
  if (!fetch_span(t, 0x919b, 3) || !advance(t, t->ram_wait) ||
      !fetch_span(t, 0x919e, 6) ||
      !fetch_span(t, onscreen ? 0x91a4 : 0x91a8, 1)) return false;
  if (onscreen &&
      (!fetch_span(t, 0x91a5, 3) || !fetch_span(t, 0x920b, 1))) return false;
  const uint16_t p = onscreen ? 0x920b : 0x91a8;
  if (!fetch_span(t, (uint16_t)(p + 1u), 2) ||
      !advance(t, t->rom_wait) ||
      !fetch_span(t, (uint16_t)(p + 3u), 1)) return false;
  t->rom_wait = (uint32_t)d;
  if (!fetch_span(t, (uint16_t)(p + 4u), 6) ||
      !fetch_span(t, (uint16_t)(p + 10u), 1)) return false;
  rebase_cache(t, onscreen ? 0x9210 : 0x91b0);
  if (!fetch_span(t, (uint16_t)(p + 11u), 2)) return false;
  const uint32_t touched = onscreen ? UINT32_C(0x1f) : UINT32_C(0x3f);
  const uint64_t fills = popcount32(touched & ~t->cache_valid);
  /* Every original triangle emits one BYTE cache value; no word-store
   * serialization is charged. Three data-pointer requests are ready before
   * their consumers (>=10cached fetches). Between the prior cache-byte write
   * and next projected-point RAM read are >=7fetches, so no RAM stall.
   *
   * Normal91B4..9207:84fetches,3signed8 index products,2long cross products.
   * Onscreen9217..9252:60fetches,3unsigned8 index products,2signed8 cross
   * products, after source ASR1 of each coordinate difference. These are
   * distinct operations and must share their actual output branch choice. */
  const uint64_t work = onscreen
      ? 60u * h + 5u * byte_multiply
      : 84u * h + 3u * byte_multiply + 2u * long_multiply;
  if (!advance(t, count * work + fills * (16u * d - h))) return false;
  t->cache_valid |= touched;
  t->rom_wait = 0;
  /* STB's high-level request follows its fetch, then LOOP and its INC11 delay
   * execute two cached fetches before the next command TO15 is prefetched. */
  t->ram_wait = d > 2u * h ? (uint32_t)(d - 2u * h) : 0;
  return true;
}

static bool point_relative_target(SuperFxSemanticTiming *t) {
  /* Whole relative-data-pointer operation8700..8705. The low and high
   * bytes issue/consume real ROM requests; it ends8706 TO15prefetched. */
  if (!fetch_span(t, 0x8701, 1) || !advance(t, t->rom_wait) ||
      !fetch_span(t, 0x8702, 1)) return false;
  t->rom_wait = bus_cost(t);
  if (!fetch_span(t, 0x8703, 2) || !advance(t, t->rom_wait) ||
      !fetch_span(t, 0x8705, 2)) return false;
  t->rom_wait = bus_cost(t);
  return true;
}

static bool point_animation_select(SuperFxSemanticTiming *t, uint8_t frames,
                                    uint16_t animation_frame) {
  if (!frames || !fetch_span(t, 0x86ed, 2) ||
      !advance(t, t->rom_wait) || !fetch_span(t, 0x86ef, 1)) return false;
  t->rom_wait = bus_cost(t);
  if (!fetch_span(t, 0x86f0, 3) || !advance(t, t->ram_wait) ||
      !fetch_span(t, 0x86f3, 3)) return false;
  const uint32_t subtractions = (animation_frame & 63u) / frames;
  /* Eight source fetches per failed comparison/subtraction; five for the
   * successful comparison including the final ADD0prefetch. No per-step
   * arithmetic/ISA loop is retained: the count is the semantic quotient. */
  if (!fetch_line_count(t, 0x86f0, 8u * subtractions + 5u) ||
      !fetch_span(t, 0x86fe, 3)) return false;
  t->rom_wait = bus_cost(t);
  return point_relative_target(t);
}

bool superfx_semantic_timing_point_commands(
    SuperFxSemanticTiming *t, const SuperFxPointCommandTimingInput *commands,
    uint32_t count, uint16_t shift, uint16_t animation_frame) {
  if (!t || !t->valid || t->pbr != 1 || !commands || !count) return false;
  uint16_t consume = 0x86e4;
  const bool small = ((uint16_t)(shift - 3u) & 0x8000u) != 0;
  for (uint32_t i = 0; i < count; ++i) {
    const SuperFxPointCommandTimingInput *in = &commands[i];
    const uint8_t op = in->opcode;
    uint16_t entry;
    switch (op) {
      case 0x04: entry = 0x8938; break;
      case 0x08: entry = 0x8709; break;
      case 0x0c: entry = 0x8a4b; break;
      case 0x1c: entry = 0x86ec; break;
      case 0x20: entry = 0x8700; break;
      case 0x34: entry = 0x8790; break;
      case 0x38: entry = 0x89af; break;
      case 0x4c: entry = 0x8709; break;
      default: goto incomplete;
    }
    if ((in->address >> 16) != t->rombr ||
        (i && commands[i - 1u].target != in->address) ||
        !point_command_dispatch(t, consume, op, entry)) goto incomplete;
    const uint32_t bank = in->address & UINT32_C(0xff0000);
    const uint16_t address = (uint16_t)in->address;
    if (op == 0x0c) {
      if (i + 1u != count ||
          in->target != (bank | (uint16_t)(address + 1u))) goto incomplete;
      return true;
    }
    if (op == 0x1c || op == 0x20) {
      uint16_t table = (uint16_t)(address + 1u);
      if (op == 0x1c) {
        if (!in->source_count) goto incomplete;
        table = (uint16_t)(address + 2u +
            2u * ((animation_frame & 63u) % in->source_count));
      }
      if (in->table_entry != (bank | table) ||
          in->target != (bank | (uint16_t)(table + 1u + in->relative)))
        goto incomplete;
      if (!(op == 0x1c ? point_animation_select(t, in->source_count,
                                                animation_frame)
                       : point_relative_target(t))) goto incomplete;
      consume = 0x8706;
      continue;
    }
    const uint32_t vertices = in->source_count ? in->source_count : 65536u;
    const unsigned coordinate_bytes = op == 0x08 || op == 0x34 || op == 0x4c
        ? 6u : 3u;
    if (in->target != (bank | (uint16_t)(address + 2u +
                                        vertices * coordinate_bytes)))
      goto incomplete;
    if (op == 0x08 || op == 0x4c) {
      if (!superfx_semantic_timing_vertices16(t, vertices)) goto incomplete;
      consume = 0x878d;
    } else if (op == 0x34) {
      if (!superfx_semantic_timing_vertices16_mirrored(t, vertices)) goto incomplete;
      consume = 0x881c;
    } else if (small) {
      if (!(op == 0x04
              ? superfx_semantic_timing_vertices8_small_shift(t, shift, vertices)
              : superfx_semantic_timing_vertices8_mirrored_small_shift(
                    t, shift, vertices))) goto incomplete;
      consume = op == 0x04 ? 0x89ac : 0x8a48;
    } else {
      const uint16_t selection = op == 0x04 ? 0x8938 : 0x89af;
      const uint16_t large = op == 0x04 ? 0x881f : 0x88af;
      if (!fetch_span(t, (uint16_t)(selection + 1u), 3) ||
          !advance(t, t->ram_wait) ||
          !fetch_span(t, (uint16_t)(selection + 4u), 4) ||
          !fetch_span(t, (uint16_t)(selection + 8u), 4) ||
          !fetch_span(t, large, 1) ||
          !(op == 0x04 ? superfx_semantic_timing_vertices8_large_shift(t, vertices)
                        : superfx_semantic_timing_vertices8_mirrored_large_shift(
                              t, vertices))) goto incomplete;
      consume = op == 0x04 ? 0x88ac : 0x8935;
    }
  }
incomplete:
  t->valid = false;
  return false;
}

bool superfx_semantic_timing_face_handoff(
    SuperFxSemanticTiming *t, uint16_t aggregate, bool *rejected) {
  if (!t || !t->valid || t->pbr != 1 || !rejected) return false;
  *rejected = (aggregate & 0x1f00u) != 0x1f00u;
  if (!fetch_span(t, 0x8b58, 3) || !advance(t, t->ram_wait) ||
      !fetch_span(t, 0x8b5b, 8) ||
      !fetch_span(t, *rejected ? 0x8b63 : 0x8b67, 1)) goto incomplete;
  if (*rejected) {
    /* This jump does NOT pop the FinishModel marker. Original RPIX/POP
     * consequently returns to8EBC itself once before returning to caller.
     * Consume that first whole self-return here, so the enclosing8456
     * controller always receives8EBC with only its caller on the stack. */
    if (!fetch_span(t, 0x8b64, 3) || !fetch_span(t, 0x8ecb, 1) ||
        !fetch_span(t, 0x8ecc, 2) || !fetch_span(t, 0x8ebc, 1) ||
        !superfx_semantic_timing_finish_object(t, 0x8ebc)) goto incomplete;
    return true;
  }
  const bool clipped = (aggregate & 0x1fu) != 0;
  if (!fetch_span(t, 0x8b68, 3) || !advance(t, t->ram_wait) ||
      !fetch_span(t, 0x8b6b, 5) ||
      !fetch_span(t, clipped ? 0x8b78 : 0x8b70, 1)) goto incomplete;
  if (!clipped &&
      (!fetch_span(t, 0x8b71, 3) || !advance(t, t->ram_wait) ||
       !fetch_span(t, 0x8b74, 5) || !publish_word(t))) goto incomplete;
  if (!fetch_span(t, 0x8b79, 3) || !advance(t, t->ram_wait)) goto incomplete;
  t->rom_wait = bus_cost(t);
  if (!fetch_span(t, 0x8b7c, 3) || !publish_word(t)) goto incomplete;
  return true;
incomplete:
  t->valid = false;
  return false;
}

static bool face_header(SuperFxSemanticTiming *t, bool terminal) {
  if (!fetch_span(t, 0x8d15, 3)) return false;
  /* COLOR70 executes before CMODE2; its actual prior mode therefore still
   * determines high/low-nibble retention at this source boundary. */
  t->colr = (t->por & 4u) ? (uint8_t)((t->colr & 0xf0u) | 7u)
      : (t->por & 8u) ? (uint8_t)(t->colr & 0xf0u) : 0x70u;
  if (!fetch_span(t, 0x8d18, 4)) return false;
  t->por = 2;
  if (!fetch_span(t, 0x8d1c, 1) || !advance(t, t->rom_wait) ||
      !fetch_span(t, 0x8d1d, 3) ||
      !fetch_span(t, terminal ? 0x8d07 : 0x8d20, 1)) return false;
  t->rom_wait = bus_cost(t);
  return true;
}

static bool face_callee(SuperFxSemanticTiming *t,
                         SuperFxFaceSemanticCallee *callee, void *context,
                         SuperFxFaceSemanticStage stage, uint32_t index,
                         SuperFxFaceTimingInput *face) {
  const uint64_t before = t->clocks;
  return callee && callee(context, t, stage, index, face) && t->valid &&
      t->pbr == 1 && t->clocks > before;
}

bool superfx_semantic_timing_face_group(
    SuperFxSemanticTiming *t, const SuperFxFaceTimingInput *faces, uint32_t count,
    uint8_t terminal, uint16_t return_pc, SuperFxFaceSemanticCallee *callee,
    void *context, SuperFxFaceGroupTimingEnd *end) {
  if (!t || !t->valid || t->pbr != 1 || (count && !faces) || !end ||
      !(terminal & 0x80u)) return false;
  memset(end, 0, sizeof(*end));
  for (uint32_t i = 0; i < count; ++i) {
    SuperFxFaceTimingInput current = faces[i];
    SuperFxFaceTimingInput *face = &current;
    if (!callee || !callee(context, NULL, kSuperFxFaceBegin, i, face))
      goto incomplete;
    if ((face->count & 0x80u) || !face_header(t, false) ||
        !fetch_span(t, 0x8d21, 7) || !publish_word(t) ||
        !fetch_span(t, 0x8d28, 4)) goto incomplete;
    const bool line = (face->count & 63u) == 2u;
    if (!fetch_span(t, line ? 0x8d54 : 0x8d2c, 1)) goto incomplete;
    t->rom_wait = bus_cost(t); /* INC14 in the count==2 branch delay */
    if (line) {
      if (!face_callee(t, callee, context, kSuperFxFaceLine, i, face))
        goto incomplete;
      continue;
    }
    if (!fetch_span(t, 0x8d2d, 1)) goto incomplete;
    t->rom_wait = bus_cost(t); /* DEC14 restores visibility-byte pointer */
    if (!fetch_span(t, 0x8d2e, 1) || !advance(t, t->rom_wait) ||
        !fetch_span(t, 0x8d2f, 3)) goto incomplete;
    t->rom_wait = bus_cost(t); /* skip visibility+colour+normal to indices */
    if (!fetch_span(t, 0x8d32, 6) || !advance(t, t->ram_wait) ||
        !fetch_span(t, 0x8d38, 4) ||
        !fetch_span(t, (face->visibility & 0x80u) ? 0x8d51 : 0x8d3c, 1))
      goto incomplete;
    if (face->visibility & 0x80u) {
      if (!face_callee(t, callee, context, kSuperFxFacePolygon, i, face))
        goto incomplete;
      continue;
    }
    if (!fetch_span(t, 0x8d3d, 3) || !advance(t, t->ram_wait) ||
        !fetch_span(t, 0x8d40, 4) ||
        !fetch_span(t, face->expansion ? 0x8d44 : 0x8d48, 1)) goto incomplete;
    if (face->expansion) {
      if (!fetch_span(t, 0x8d45, 3) || !fetch_span(t, 0x8f3a, 1) ||
          !face_callee(t, callee, context, kSuperFxFaceBackExpansion, i, face))
        goto incomplete;
    } else {
      if (!fetch_span(t, 0x8d49, 3) || !advance(t, t->ram_wait) ||
          !fetch_span(t, 0x8d4c, 5) || !fetch_span(t, 0x8d14, 1))
        goto incomplete;
      t->rom_wait = bus_cost(t);
    }
  }
  if (!face_header(t, true) || !fetch_span(t, 0x8d08, 4) ||
      !fetch_span(t, terminal == 0xffu ? 0x8d0f : 0x8d0c, 1)) goto incomplete;
  if (terminal != 0xffu) {
    end->consume_address = 0x8d0c;
    return true;
  }
  if (!fetch_span(t, 0x8d10, 4) || !advance(t, t->ram_wait) ||
      !fetch_span(t, return_pc, 1)) goto incomplete;
  end->returned = true;
  return true;
incomplete:
  t->valid = false;
  return false;
}

static bool face_body_callee(SuperFxSemanticTiming *t,
                              SuperFxFaceBodySemanticCallee *callee,
                              void *context, SuperFxFaceBodySemanticStage stage,
                              SuperFxFaceBodyTimingInput *in) {
  const uint64_t before = t->clocks;
  return callee && callee(context, t, stage, in) && t->valid && t->pbr == 1 &&
      t->clocks > before;
}

static bool face_copy_projected(SuperFxSemanticTiming *t,
                                 const SuperFxFaceBodyTimingInput *in) {
  if (!in->count || in->count > 63u ||
      !matrix_code_uncached(t, 0x8dd7, 0x8e38)) return false;
  const uint64_t d = bus_cost(t);
  const uint64_t multiply = (t->cfgr & 0x20u) ? 0 : cache_cost(t);
  if (!fetch_span(t, 0x8dd8, 11) || !advance(t, t->ram_wait) ||
      !fetch_span(t, 0x8de3, 2)) return false;
  /* Whole source record copy, not a loop over guest instructions. All of
   * its bounded code is uncached in the admitted call graph; the explicit
   * guard prevents an unsupported cache intersection becoming a guess.
   *
   * No attributes:33encoded fetches,1R14 request,2word serializations.
   * Smooth/other:53fetches,1request,4word serializations.
   * Texture:68fetches,5requests,6word serializations (includes pointer saves,
   * two UV bytes and ROM-bank switches). Each R14 request is synchronized
   * by its next uncached code fetch. A d-cost fetch retires each prior word
   * high byte before its next RAM read/publication. One UMULT6 per vertex.
   *
   * Source output at0982 can alias later07A2 source vertices. The provider
   * must derive aggregate_outcode from those actual sequential RAM reads;
   * an immutable host point list is not this operation's semantic input. */
  const uint64_t coefficient = !in->attributes ? 36u
      : in->attributes == 0xffffu ? 79u : 58u;
  if (!advance(t, (uint64_t)in->count * (coefficient * d + multiply)))
    return false;
  if (in->attributes == 0xffffu) t->rombr = in->shape_bank;
  t->rom_wait = t->ram_wait = 0;
  return true; /*8E38 already prefetched by the final LOOP delay */
}

static bool face_restore_pointer(SuperFxSemanticTiming *t) {
  if (!fetch_span(t, 0x8eb6, 3) || !advance(t, t->ram_wait)) return false;
  t->rom_wait = bus_cost(t);
  return fetch_span(t, 0x8eb9, 3) && fetch_span(t, 0x8d14, 1);
}

static bool face_next_header(SuperFxSemanticTiming *t) {
  return fetch_span(t, 0x8eb9, 3) && fetch_span(t, 0x8d14, 1);
}

bool superfx_semantic_timing_face_body(
    SuperFxSemanticTiming *t, bool line, SuperFxFaceBodyTimingInput *in,
    SuperFxFaceBodySemanticCallee *callee, void *context) {
  if (!t || !t->valid || t->pbr != 1 || !in || !callee ||
      !in->count || in->count > 63u || (line && in->count != 2u) ||
      in->shape_bank > 0x7fu) return false;
  const uint32_t d = bus_cost(t);
  in->result_count = in->count;
  if (!line) {
    if (!fetch_span(t, 0x8d52, 3)) goto incomplete;
    t->rom_wait = d;
  }
  if (!fetch_span(t, 0x8d55, 4) || !fetch_span(t, 0x904f, 1) ||
      !face_body_callee(t, callee, context, kSuperFxFaceMaterial904F, in) ||
      !fetch_span(t, 0x8d5a, 3)) goto incomplete;
  t->rom_wait = d; /* return to vertex-index data after colour/normal fields */
  if (!fetch_span(t, 0x8d5d, 3) || !advance(t, t->ram_wait) ||
      !fetch_span(t, 0x8d60, 4) ||
      !fetch_span(t, in->expansion ? 0x8d64 : 0x8d68, 1)) goto incomplete;
  if (in->expansion) {
    if (!fetch_span(t, 0x8d65, 3) || !fetch_span(t, 0x8ece, 1) ||
        !face_body_callee(t, callee, context, kSuperFxFaceExpanded8ECE, in))
      goto incomplete;
    return true;
  }
  /* Retail8D6F is an unconditional IWT15#8DD7 after the original4000test.
   * Its older fast-copy body8D73..8DD6 is not selected by this job path. */
  if (!fetch_span(t, 0x8d69, 3) || !advance(t, t->ram_wait) ||
      !fetch_span(t, 0x8d6c, 7) || !fetch_span(t, 0x8dd7, 1) ||
      !face_copy_projected(t, in)) goto incomplete;
  return superfx_semantic_timing_face_finish(t, in, callee, context);
incomplete:
  t->valid = false;
  return false;
}

bool superfx_semantic_timing_face_finish(
    SuperFxSemanticTiming *t, SuperFxFaceBodyTimingInput *in,
    SuperFxFaceBodySemanticCallee *callee, void *context) {
  if (!t || !t->valid || !in || !callee || t->pbr != 1) return false;
  const uint32_t d = bus_cost(t);
  if (!fetch_span(t, 0x8e39, 3) || !publish_word(t) ||
      !fetch_span(t, 0x8e3c, 4) ||
      !fetch_span(t, (in->aggregate_outcode & 0xffu) ? 0x8e47 : 0x8e40, 1))
    goto incomplete;
  if (!(in->aggregate_outcode & 0xffu)) {
    if (!fetch_span(t, 0x8e41, 3) || !advance(t, t->ram_wait) ||
        !fetch_span(t, 0x8e44, 3) || !fetch_span(t, 0x8ea1, 1)) goto incomplete;
    goto raster;
  }
  const bool behind = (in->aggregate_outcode & 0x10u) != 0;
  if (!fetch_span(t, 0x8e48, 5) ||
      !fetch_span(t, behind ? 0x8e4d : 0x8e73, 1)) goto incomplete;
  if (behind) {
    const bool rejected = !(in->aggregate_outcode & 0x1000u);
    if (!fetch_span(t, 0x8e4e, 8) ||
        !fetch_span(t, rejected ? 0x8eb8 : 0x8e56, 1)) goto incomplete;
    if (rejected) return face_next_header(t);
    if (!fetch_span(t, 0x8e57, 3) || !advance(t, t->ram_wait) ||
        !fetch_span(t, 0x8e5a, 3) ||
        !fetch_span(t, (in->attributes & 0xff00u) ? 0x8e5d : 0x8e61, 1))
      goto incomplete;
    if (in->attributes & 0xff00u) {
      if (!fetch_span(t, 0x8e5e, 3) || !fetch_span(t, 0x8eb8, 1)) goto incomplete;
      return face_next_header(t);
    }
    if (!fetch_span(t, 0x8e62, 3) || !advance(t, t->ram_wait) ||
        !fetch_span(t, 0x8e65, 2)) goto incomplete;
    t->rom_wait = d;
    if (!fetch_span(t, 0x8e67, 4) || !fetch_span(t, 0x9728, 1) ||
        !face_body_callee(t, callee, context, kSuperFxFaceClip3D9728, in) ||
        !fetch_span(t, 0x8e6c, 4) ||
        !fetch_span(t, in->result_count ? 0x8e70 : 0x8eb5, 1)) goto incomplete;
    if (!in->result_count) return face_restore_pointer(t);
    if (!fetch_span(t, 0x8e71, 2) || !fetch_span(t, 0x8e86, 1)) goto incomplete;
    goto clip_solid;
  }
  const bool rejected = (in->aggregate_outcode & 0x0f00u) != 0x0f00u;
  if (!fetch_span(t, 0x8e74, 8) ||
      !fetch_span(t, rejected ? 0x8eb8 : 0x8e7c, 1)) goto incomplete;
  if (rejected) return face_next_header(t);
  if (!fetch_span(t, 0x8e7d, 3) || !advance(t, t->ram_wait) ||
      !fetch_span(t, 0x8e80, 3) ||
      !fetch_span(t, (in->attributes & 0xff00u) ? 0x8e94 : 0x8e83, 1))
    goto incomplete;
  if (in->attributes & 0xff00u) {
    if (!fetch_span(t, 0x8e95, 3) || !advance(t, t->ram_wait) ||
        !fetch_span(t, 0x8e98, 4) || !fetch_span(t, 0x988b, 1) ||
        !face_body_callee(t, callee, context, kSuperFxFaceClipAttributes988B, in) ||
        !fetch_span(t, 0x8e9d, 4) ||
        !fetch_span(t, in->result_count ? 0x8ea1 : 0x8eb5, 1)) goto incomplete;
    if (!in->result_count) return face_restore_pointer(t);
    goto raster;
  }
  if (!fetch_span(t, 0x8e84, 3) || !advance(t, t->ram_wait)) goto incomplete;
clip_solid:
  if (!fetch_span(t, 0x8e87, 4) || !fetch_span(t, 0xa010, 1) ||
      !face_body_callee(t, callee, context, kSuperFxFaceClipSolidA010, in) ||
      !fetch_span(t, 0x8e8c, 4) ||
      !fetch_span(t, in->result_count ? 0x8e90 : 0x8eb5, 1)) goto incomplete;
  if (!in->result_count) return face_restore_pointer(t);
  if (!fetch_span(t, 0x8e91, 3) || !fetch_span(t, 0x8ea1, 1)) goto incomplete;
raster:
  if (!fetch_span(t, 0x8ea2, 3) || !publish_word(t) ||
      !fetch_span(t, 0x8ea5, 5) || !advance(t, t->rom_wait)) goto incomplete;
  t->rombr = 0;
  if (!fetch_span(t, 0x8eaa, 3) || !fetch_span(t, 0xa66b, 1) ||
      !face_body_callee(t, callee, context, kSuperFxFaceRasterA66B, in) ||
      !fetch_span(t, 0x8eae, 3) || !advance(t, t->ram_wait) ||
      !fetch_span(t, 0x8eb1, 2) || !advance(t, t->rom_wait)) goto incomplete;
  t->rombr = in->shape_bank;
  if (!fetch_span(t, 0x8eb3, 3) || !advance(t, t->ram_wait) ||
      !face_restore_pointer(t)) goto incomplete;
  return true;
incomplete:
  t->valid = false;
  return false;
}

static bool solid_exit(SuperFxSemanticTiming *t) {
  return fetch_span(t, 0xa784, 3) && fetch_span(t, 0x8ead, 1);
}

/* EnteredA6E1 (left) orA721 (right). Only semantic endpoint Y is needed to
 * count horizontal/descending/ascending source edge operations; interpolation
 * and original row coordinates/advancement flags come from the shared span
 * producer. This is an edge-data walk, never an ISA or new raster loop. */
static bool solid_edge(SuperFxSemanticTiming *t, bool left,
                        const SuperFxRasterPointTiming *points, uint32_t count,
                        uint32_t *vertex, uint32_t *attempts, uint16_t y,
                        uint16_t *remaining, bool *active) {
  const uint32_t d = bus_cost(t);
  const uint64_t multiply = ((t->cfgr & 0x20u) ? 3u : 7u) * cache_cost(t);
  for (;;) {
    if (++*attempts > count) return false;
    *vertex = left ? (*vertex + 1u) % count : (*vertex + count - 1u) % count;
    const int32_t dy = (int32_t)(uint8_t)points[*vertex].y - y;
    if (left) {
      if (!fetch_span(t, 0xa6e2, 3) || !advance(t, t->ram_wait) ||
          !fetch_span(t, 0xa6e5, 4) || !advance(t, t->ram_wait) ||
          !fetch_span(t, 0xa6e9, 6) ||
          !fetch_span(t, dy < 0 ? 0xa6ef : 0xa6f3, 1)) return false;
    } else {
      if (!fetch_span(t, 0xa722, 4) || !advance(t, t->ram_wait) ||
          !fetch_span(t, 0xa726, 5) || !advance(t, t->ram_wait) ||
          !fetch_span(t, 0xa72b, 4) ||
          !fetch_span(t, dy < 0 ? 0xa72f : 0xa733, 1)) return false;
    }
    if (dy < 0) {
      *active = false;
      return fetch_span(t, left ? 0xa6f0 : 0xa730, 3) &&
          fetch_span(t, 0xa783, 1);
    }
    if (!fetch_span(t, left ? 0xa6f4 : 0xa734, 2) ||
        !fetch_span(t, left ? (dy ? 0xa6f6 : 0xa6df)
                            : (dy ? 0xa736 : 0xa71f), 1)) return false;
    if (!dy) {
      if (!fetch_span(t, left ? 0xa6e0 : 0xa720, 2)) return false;
      continue;
    }
    *remaining = (uint16_t)dy;
    *active = true;
    if (left) {
      if (!fetch_span(t, 0xa6f7, 6)) return false;
      t->rom_wait = d;
      if (!fetch_span(t, 0xa6fd, 3) || !publish_word(t) ||
          !fetch_span(t, 0xa700, 4) || !advance(t, t->rom_wait) ||
          !fetch_span(t, 0xa704, 1)) return false;
      t->rom_wait = d;
      return fetch_span(t, 0xa705, 6) && advance(t, t->rom_wait) &&
          fetch_span(t, 0xa70b, 2) && advance(t, multiply) &&
          fetch_span(t, 0xa70d, 9);
    }
    if (!fetch_span(t, 0xa737, 6)) return false;
    t->rom_wait = d;
    if (!fetch_span(t, 0xa73d, 4) || !advance(t, t->rom_wait) ||
        !fetch_span(t, 0xa741, 1)) return false;
    t->rom_wait = d;
    return fetch_span(t, 0xa742, 6) && advance(t, t->rom_wait) &&
        fetch_span(t, 0xa748, 2) && advance(t, multiply) &&
        fetch_span(t, 0xa74a, 9);
  }
}

bool superfx_semantic_timing_raster_solid_polygon(
    SuperFxSemanticTiming *t, const SuperFxRasterPointTiming *points,
    uint32_t count, const SuperFxSolidRowTiming *rows, uint32_t row_count) {
  if (!t || !t->valid || t->pbr != 1 || t->rombr != 0 || !points || !count || count==2u ||
      count > (0x10000u - 0x0982u) / 8u || (row_count && !rows)) return false;
  uint32_t minimum = 0, minimum_changes = 0, maximum_changes = 0;
  uint16_t minimum_y = 1023, maximum_y = 0;
  for (uint32_t i = 0; i < count; ++i) {
    const uint8_t y = (uint8_t)points[i].y;
    if (y < minimum_y) { minimum_y = y; minimum = i; ++minimum_changes; }
    if (y >= maximum_y) { maximum_y = y; ++maximum_changes; }
  }
  if (!fetch_span(t, 0xa66c, 1)) goto incomplete;
  rebase_cache(t, 0xa660);
  if (!fetch_span(t, 0xa66d, 3) || !advance(t, t->ram_wait) ||
      !fetch_span(t, 0xa670, 4) || !fetch_span(t, 0xa678, 1) ||
      !fetch_span(t, 0xa679, 4) || !fetch_span(t, 0xa681, 1) ||
      !fetch_span(t, 0xa682, 21)) goto incomplete;
  /* Source min/max scan copies two BYTE values per input vertex, not words.
   * >=6fetches separate each publication from the next RAM read, so writes
   * add no serialization stall. Final-prefetch substitutesA6B4 forA696. */
  if (!fetch_line_count(t, 0xa690, 10u * (uint64_t)count - 1u) ||
      !fetch_line_count(t, 0xa6a0, 11u * (uint64_t)count +
                         4u * minimum_changes + maximum_changes) ||
      !fetch_line_count(t, 0xa6b0, 3u * (uint64_t)count + maximum_changes + 1u) ||
      !fetch_span(t, 0xa6b5, 4) ||
      !fetch_span(t, minimum_y == maximum_y ? 0xa6b9 : 0xa6bd, 1))
    goto incomplete;
  if (minimum_y == maximum_y) {
    if (row_count || !fetch_span(t, 0xa6ba, 3) ||
        !fetch_span(t, 0xa783, 1) || !solid_exit(t)) goto incomplete;
    return true;
  }
  if (!fetch_span(t, 0xa6be, 8) || !advance(t, t->ram_wait) ||
      !fetch_span(t, 0xa6c6, 12) || !fetch_span(t, 0xa6e1, 1)) goto incomplete;
  uint32_t left_vertex = minimum, right_vertex = minimum;
  uint32_t left_attempts = 0, right_attempts = 0, used = 0;
  uint16_t left_remaining = 0, right_remaining = 0, y = minimum_y;
  bool active;
  if (!solid_edge(t, true, points, count, &left_vertex, &left_attempts, y,
                  &left_remaining, &active)) goto incomplete;
  if (!active) goto complete_edges;
  for (;;) {
    /* A715 tests the actual right-edge remaining word. Initialdy2 is0. */
    if (!fetch_span(t, 0xa716, 4) ||
        !fetch_span(t, right_remaining ? 0xa752 : 0xa71a, 1)) goto incomplete;
    if (!right_remaining) {
      if (!fetch_span(t, 0xa71b, 7) ||
          !solid_edge(t, false, points, count, &right_vertex, &right_attempts, y,
                      &right_remaining, &active)) goto incomplete;
      if (!active) goto complete_edges;
    }
    uint32_t run = 0;
    do { ++run; }
    while ((uint16_t)(left_remaining - run) &
           (uint16_t)(right_remaining - run));
    if (run > left_remaining || run > right_remaining || run > row_count - used)
      goto incomplete;
    for (uint32_t i = 0; i < run; ++i)
      if (rows[used + i].y != (uint8_t)(y + i)) goto incomplete;
    if (!superfx_semantic_timing_solid_rows(t, rows + used, run) ||
        !fetch_span(t, 0xa780, 3) || !fetch_span(t, 0xa6d2, 1)) goto incomplete;
    used += run;
    y = (uint16_t)(y + run);
    left_remaining = (uint16_t)(left_remaining - run);
    right_remaining = (uint16_t)(right_remaining - run);
    /* Original row loop exits on bitwiseAND==0, which can happen while both
     * counters are nonzero. The following checks still execute in that case. */
    if (!fetch_span(t, 0xa6d3, 4) ||
        !fetch_span(t, left_remaining ? 0xa715 : 0xa6d7, 1)) goto incomplete;
    if (!left_remaining) {
      if (!fetch_span(t, 0xa6d8, 8) || !advance(t, t->ram_wait) ||
          !fetch_span(t, 0xa6e0, 2) ||
          !solid_edge(t, true, points, count, &left_vertex, &left_attempts, y,
                      &left_remaining, &active)) goto incomplete;
      if (!active) goto complete_edges;
    }
  }
complete_edges:
  if (used != row_count || !solid_exit(t)) goto incomplete;
  return true;
incomplete:
  t->valid = false;
  return false;
}

typedef struct SolidLineTimingContext {
  SuperFxSemanticTiming *timing;
  bool x_major;
  uint32_t index, count;
} SolidLineTimingContext;

static bool solid_line_point(void *context, uint8_t x, uint8_t y,
                              bool minor_step) {
  SolidLineTimingContext *c = context;
  SuperFxSemanticTiming *t = c->timing;
  const uint16_t start = c->x_major ? 0xa38b : 0xa3a3;
  if (!fetch_span(t, (uint16_t)(start + 1u), 2) ||
      !fetch_span(t, (uint16_t)(start + (minor_step ? 3u : 6u)), 1) ||
      !plot_span(t, x, y, 1)) return false;
  if (minor_step && !fetch_span(t, (uint16_t)(start + 4u), 3)) return false;
  if (!fetch_span(t, (uint16_t)(start + 7u), 4) ||
      !fetch_span(t, c->index + 1u == c->count
                        ? (uint16_t)(start + 11u) : start, 1)) return false;
  ++c->index;
  return true;
}

bool superfx_semantic_timing_raster_solid_line(
    SuperFxSemanticTiming *t, const SuperFxRasterPointTiming points[2], bool attributes) {
  if (!t || !t->valid || t->pbr != 1 || !points) return false;
  uint16_t dx = (uint16_t)((uint16_t)points[1].x - (uint16_t)points[0].x);
  uint16_t dy = (uint16_t)((uint16_t)points[1].y - (uint16_t)points[0].y);
  const bool negative_x = (dx & 0x8000u) != 0, negative_y = (dy & 0x8000u) != 0;
  if (negative_x) dx = (uint16_t)(0u - dx);
  if (negative_y) dy = (uint16_t)(0u - dy);
  const bool x_major = !((uint16_t)(dx - dy) & 0x8000u);
  const uint16_t encoded_count = (uint16_t)((x_major ? dx : dy) + 1u);
  if (!fetch_span(t, 0xa66c, 1)) goto incomplete;
  rebase_cache(t, 0xa660);
  if (!fetch_span(t, 0xa66d, 3) || !advance(t, t->ram_wait) ||
      !fetch_span(t, 0xa670, 4)) goto incomplete;
  if (attributes) {
    if (!fetch_span(t, 0xa674, 4) || !fetch_span(t, 0xa3b2, 1) ||
        !fetch_span(t, 0xa3b3, 5) || !fetch_span(t, 0xa3b8, 3)) goto incomplete;
  } else if (!fetch_span(t, 0xa678, 1) ||
      !fetch_span(t, 0xa679, 4) || !fetch_span(t, 0xa67d, 1) ||
      !fetch_span(t, 0xa67e, 3)) goto incomplete;
  if (!fetch_span(t, 0xa355, 1) || !fetch_span(t, 0xa356, 1)) goto incomplete;
  rebase_cache(t, 0xa350);
  /* Load original0982word endpoints. The first read follows five fetches,
   * enough to retire any legal incoming RAM request even with a hot cache. */
  if (!fetch_span(t, 0xa357, 17) || !advance(t, t->ram_wait) ||
      !fetch_span(t, 0xa368, 6) ||
      !fetch_span(t, negative_x ? 0xa36e : 0xa373, 1) ||
      (negative_x && !fetch_span(t, 0xa36f, 5)) ||
      !fetch_span(t, 0xa374, 6) ||
      !fetch_span(t, negative_y ? 0xa37a : 0xa37f, 1) ||
      (negative_y && !fetch_span(t, 0xa37b, 5)) ||
      !fetch_span(t, 0xa380, 4) ||
      !fetch_span(t, x_major ? 0xa384 : 0xa39a, 1) ||
      !fetch_span(t, x_major ? 0xa385 : 0xa39b, x_major ? 7u : 9u))
    goto incomplete;
  const SuperFxStarFoxHudLine line = {(uint16_t)points[0].x, (uint16_t)points[0].y,
                                     (uint16_t)points[1].x, (uint16_t)points[1].y};
  SolidLineTimingContext c = {t, x_major, 0, encoded_count ? encoded_count : 65536u};
  if (!superfx_starfox_hud_line_points(&line, solid_line_point, &c) ||
      c.index != c.count || !fetch_span(t, x_major ? 0xa397 : 0xa3af, 3) ||
      !fetch_span(t, 0x8ead, 1)) goto incomplete;
  return true;
incomplete:
  t->valid = false;
  return false;
}

/* The solid clip caller has no CACHE. Its admitted source callers leave its
 * entire code outside the cache window;814D changes CBR to8140, also outside
 * both clip bodies. Code fetches there are d; the A350zero-exit pop tail is
 * composed separately because a preceding line raster can cache it. Word stores
 * add one d for low/high serialization; their following code fetch retires
 * the high-byte request before a read/publication. Phase boundaries below
 * are complete geometry operations, not an opcode timing stream. */
static bool clip_solid_code(SuperFxSemanticTiming *t, uint32_t bytes,
                             uint32_t stores, uint64_t products,
                             bool pending_high) {
  const uint32_t d = bus_cost(t);
  if (!advance(t, t->rom_wait) ||
      !advance(t, ((uint64_t)bytes + stores) * d + products)) return false;
  t->rom_wait = 0;
  t->ram_wait = pending_high ? d : 0;
  return true;
}

typedef struct ClipSolidPlane {
  uint16_t normal_return, reversed_return;
} ClipSolidPlane;

static bool clip_solid_read(const SuperFxClipSolidMemory *m, void *context,
                             uint32_t address, uint16_t *value) {
  return address <= 0xffffu && m->read_word(context, (uint16_t)address, value);
}

static bool clip_solid_store(const SuperFxClipSolidMemory *m, void *context,
                              uint32_t address, uint16_t value) {
  return address <= 0xffffu && m->store_word(context, (uint16_t)address, value);
}

static bool clip_solid_point(const SuperFxClipSolidMemory *m, void *context,
                              uint32_t *address, uint16_t x, uint16_t y) {
  if (*address > 0xfffcu || !clip_solid_store(m, context, *address, x) ||
      !clip_solid_store(m, context, *address + 2u, y)) return false;
  *address += 4u;
  return true;
}

static bool clip_solid_count(const SuperFxClipSolidMemory *m, void *context,
                              bool increment) {
  uint16_t count;
  return clip_solid_read(m, context, 0x0086, &count) &&
      clip_solid_store(m, context, 0x0086,
                       (uint16_t)(increment ? count + 1u : count - 1u));
}

static bool clip_solid_inside(uint16_t value, uint16_t boundary, bool high) {
  /* Left/top use one signed comparison. Right/bottom execute SUBboundary,
   * then SUB1 and BLT. That second flags update tests the SIGNED WRAPPED
   * first difference <=0; equality is inside in the actual retail program. */
  return high ? signed_word((uint16_t)(value - boundary)) <= 0
              : signed_word(value) >= signed_word(boundary);
}

static bool clip_solid_quotient(int32_t numerator, int16_t divisor,
                                uint16_t *result) {
  const uint32_t n = numerator < 0 ? 0u - (uint32_t)numerator : (uint32_t)numerator;
  const uint16_t d = magnitude_word(divisor);
  if (d && (n >> 16) >= d) return false;
  uint16_t q = d ? (uint16_t)(n / d) : 0xffffu;
  if ((numerator < 0) != (divisor < 0)) q = (uint16_t)(0u - q);
  *result = q;
  return true;
}

static bool clip_solid_intersection(
    SuperFxSemanticTiming *t, const SuperFxClipSolidMemory *m, void *context,
    const ClipSolidPlane *phase, uint16_t bounds_address, bool vertical,
    bool reverse, uint16_t ax, uint16_t ay, uint16_t bx, uint16_t by,
    uint32_t *output) {
  if (reverse) {
    const uint16_t x = ax, y = ay;
    ax = bx; ay = by; bx = x; by = y;
  }
  uint16_t boundary;
  if (!clip_solid_read(m, context, bounds_address, &boundary)) return false;
  const int16_t delta_axis = (int16_t)signed_word(vertical ?
      (uint16_t)(bx - ax) : (uint16_t)(by - ay));
  const int16_t delta_value = (int16_t)signed_word(vertical ?
      (uint16_t)(by - ay) : (uint16_t)(bx - ax));
  const int16_t distance = (int16_t)signed_word((uint16_t)(boundary -
                                                   (vertical ? ax : ay)));
  const int32_t numerator = (int32_t)distance * delta_value;
  uint16_t quotient;
  if (!clip_solid_quotient(numerator, delta_axis, &quotient)) return false;
  const uint64_t multiply = ((t->cfgr & 0x20u) ? 3u : 7u) * cache_cost(t);
  const uint16_t return_pc = reverse ? phase->reversed_return : phase->normal_return;
  /* Vertical prefix18bytes; horizontal24 (delta exchange); an original
   * outside->inside X edge adds12swapbytes. Final814D entry fetch is priced
   * separately because the previous divide may have left it hot in cache. */
  const uint32_t bytes = (vertical ? 18u : 24u) + (reverse ? 12u : 0u);
  if (!clip_solid_code(t, bytes - 1u, 0, multiply, false) ||
      !fetch_span(t, 0x814d, 1) ||
      !superfx_semantic_timing_divide_signed(t, numerator, delta_axis, return_pc) ||
      !clip_solid_read(m, context, bounds_address, &boundary)) return false;
  const uint16_t value = (uint16_t)((vertical ? ay : ax) + quotient);
  return clip_solid_point(m, context, output,
                          vertical ? boundary : value, vertical ? value : boundary) &&
      clip_solid_code(t, 16, 2, 0, false);
}

static bool clip_solid_return(SuperFxSemanticTiming *t,
                               const SuperFxClipSolidMemory *m, void *context,
                               uint16_t *stack, uint16_t expected, bool zero) {
  uint16_t actual;
  /* Zero exitA34F adds SUB0. A preceding source line raster can leaveCBR
   * A350, so its five pop fetches are priced through the actual cache rather
   * than incorrectly treating that tail as part of the uncached clip body. */
  if (!(zero ? fetch_span(t, 0xa350, 5)
             : clip_solid_code(t, 4, 0, 0, false)) ||
      !advance(t, t->ram_wait)) return false;
  *stack = (uint16_t)(*stack - 2u);
  return clip_solid_read(m, context, *stack, &actual) && actual == expected &&
      fetch_span(t, actual, 1);
}

bool superfx_semantic_timing_clip_solid(
    SuperFxSemanticTiming *t, uint16_t count, uint16_t return_pc, uint16_t *stack,
    const SuperFxClipSolidMemory *m, void *context, uint16_t *result) {
  if (!t || !t->valid || t->pbr != 1 || t->rambr != 0 || count < 2u ||
      !stack || !m || !m->read_word || !m->store_word || !result ||
      return_pc != 0x8e8b || !matrix_code_uncached(t, 0xa010, 0xa34f)) return false;
  *result = 0;
  const bool line = signed_word((uint16_t)(count - 3u)) < 0;
  if (line && !matrix_code_uncached(t, 0x9d3a, 0xa00f)) return false;
  /* Complete source interpolation call/return phases. The only difference
   * between the line hack and polygon X clipping is the latter's explicit
   * outside->inside endpoint reversal. Y edges retain their first endpoint. */
  static const ClipSolidPlane planes_by_kind[2][4] = {
    {{0xa0cb,0xa087},{0xa1ac,0xa166},{0xa25f,0xa25f},{0xa318,0xa318}},
    {{0x9db8,0x9db8},{0x9e6b,0x9e6b},{0x9f1e,0x9f1e},{0x9fd7,0x9fd7}},
  };
  const uint64_t byte_multiply = (t->cfgr & 0x20u) ? 0 : cache_cost(t);
  if (!clip_solid_store(m, context, *stack, return_pc) ||
      !clip_solid_code(t, 11, 1, 0, false)) goto incomplete;
  *stack = (uint16_t)(*stack + 2u);
  if (line && !clip_solid_code(t, 4, 0, 0, false)) goto incomplete;
  if (!clip_solid_store(m, context, 0x0086, count) ||
      !clip_solid_code(t, 3, 1, 0, true)) goto incomplete;
  for (unsigned plane = 0; plane < 4; ++plane) {
    const uint16_t input_base = (plane & 1u) ? 0x0a02 : 0x0982;
    const uint16_t output_base = (plane & 1u) ? 0x0982 : 0x0a02;
    if ((uint32_t)input_base + 4u * count + 2u > 0xfffeu) goto incomplete;
    uint16_t first_x, first_y, closure_count;
    if (!clip_solid_store(m, context, 0x0040, count) ||
        !clip_solid_read(m, context, input_base, &first_x) ||
        !clip_solid_read(m, context, input_base + 2u, &first_y) ||
        !clip_solid_read(m, context, 0x0040, &closure_count)) goto incomplete;
    /* Actual MULT#4 is signed8, including its source low-byte conversion. */
    const int32_t signed_count = (uint8_t)closure_count < 128u
        ? (uint8_t)closure_count : (int32_t)(uint8_t)closure_count - 256;
    const uint16_t closure = (uint16_t)(input_base + signed_count * 4);
    if (!clip_solid_store(m, context, closure, first_x) ||
        !clip_solid_store(m, context, (uint16_t)(closure + 2u), first_y) ||
        !clip_solid_code(t, 30, 3, byte_multiply, true)) goto incomplete;
    const bool vertical = plane < 2u, high = (plane & 1u) != 0;
    const uint16_t bounds_address = (uint16_t)(0x0038u + 2u * plane);
    uint32_t output = output_base;
    for (uint32_t i = 0; i < count; ++i) {
      uint16_t ax, ay, bx, by, boundary;
      const uint32_t input = input_base + 4u * i;
      if (!clip_solid_read(m, context, input, &ax) ||
          !clip_solid_read(m, context, input + 2u, &ay) ||
          !clip_solid_read(m, context, input + 4u, &bx) ||
          !clip_solid_read(m, context, input + 6u, &by) ||
          !clip_solid_read(m, context, bounds_address, &boundary) ||
          !clip_solid_code(t, high ? 27u : 25u, 0, 0, false)) goto incomplete;
      const bool a_inside = clip_solid_inside(vertical ? ax : ay, boundary, high);
      if (a_inside && !clip_solid_code(t, 4, 0, 0, false)) goto incomplete;
      if (!clip_solid_read(m, context, bounds_address, &boundary) ||
          !clip_solid_code(t, high ? 10u : 8u, 0, 0, false)) goto incomplete;
      const bool b_inside = clip_solid_inside(vertical ? bx : by, boundary, high);
      const bool reverse = !line && vertical && !a_inside && b_inside;
      if (a_inside && b_inside) {
        if (!clip_solid_code(t, 4, 0, 0, false) ||
            !clip_solid_point(m, context, &output, ax, ay) ||
            !clip_solid_code(t, 8, 2, 0, false)) goto incomplete;
      } else if (!a_inside && !b_inside) {
        if ((!line && vertical && !clip_solid_code(t, 4, 0, 0, false)) ||
            !clip_solid_count(m, context, false) ||
            !clip_solid_code(t, 9, 1, 0, false)) goto incomplete;
      } else {
        if (a_inside) {
          if (!clip_solid_count(m, context, true) ||
              !clip_solid_point(m, context, &output, ax, ay) ||
              !clip_solid_code(t, 13, 3, 0, false)) goto incomplete;
        } else if (!reverse && !clip_solid_code(t, 4, 0, 0, false)) goto incomplete;
        if (!clip_solid_intersection(t, m, context, &planes_by_kind[line][plane],
              bounds_address, vertical, reverse, ax, ay, bx, by, &output))
          goto incomplete;
      }
      uint16_t remaining;
      if (!clip_solid_read(m, context, 0x0040, &remaining)) goto incomplete;
      remaining = (uint16_t)(remaining - 1u);
      if (!clip_solid_store(m, context, 0x0040, remaining) ||
          !clip_solid_code(t, 8, 1, 0, false) ||
          (remaining && !clip_solid_code(t, 4, 0, 0, false)) ||
          (remaining == 0) != (i + 1u == count)) goto incomplete;
    }
    if (!clip_solid_read(m, context, 0x0086, &count) ||
        !clip_solid_code(t, 8, 0, 0, false)) goto incomplete;
    const uint16_t minimum = line ? 2u : 3u;
    if (signed_word((uint16_t)(count - minimum)) < 0) {
      if (!clip_solid_code(t, 4, 0, 0, false) ||
          !clip_solid_return(t, m, context, stack, return_pc, true)) goto incomplete;
      return true;
    }
    if (!clip_solid_code(t, 2, 0, 0, false)) goto incomplete;
  }
  if ((line && !clip_solid_code(t, 2, 0, 0, false)) ||
      !clip_solid_return(t, m, context, stack, return_pc, false)) goto incomplete;
  *result = line ? 2u : count;
  return true;
incomplete:
  t->valid = false;
  return false;
}

bool superfx_semantic_timing_expand_prepare(
    SuperFxSemanticTiming *t, bool back, bool init_y_negative,
    const SuperFxStarFoxMaterialStep *steps, uint32_t step_count,
    const SuperFxStarFoxMaterial *material) {
  if (!t || !t->valid || t->pbr != 1 ||
      !matrix_code_uncached(t, 0x8ece, 0x904e)) return false;
  if (back) {
    if (!fetch_span(t, 0x8f3b, 7) || !fetch_span(t, 0x904f, 1) ||
        !superfx_semantic_timing_material(t, steps, step_count, material, 0x8f42) ||
        !fetch_span(t, 0x8f43, 7) || !fetch_span(t, 0x8fbd, 1)) return false;
  } else if (!fetch_span(t, 0x8ecf, 4) || !fetch_span(t, 0x8fbd, 1)) {
    return false;
  }
  const uint64_t d = bus_cost(t), h = cache_cost(t);
  const uint64_t long_product = ((t->cfgr & 0x20u) ? 3u : 7u) * h;
  const uint64_t byte_product = (t->cfgr & 0x20u) ? 0u : h;
  /* Whole8FBD..904E:146 encoded bytes; incoming8FBD already prefetched.
   * The negative normal-Y branch skips NOT/INC (two bytes). Nine rounded
   * long products form the normal's transformed direction; three signed8
   * expansion products follow. Four R14 requests read the three normals,
   * and six word publications cover mode, XYZ, outcodes and point count.
   * Every request is followed by an uncached code fetch, fully serializing
   * ROM data; each word store adds one low/high bus serialization. */
  const uint64_t bytes = 145u - (init_y_negative ? 2u : 0u);
  if (!advance(t, t->rom_wait) ||
      !advance(t, (bytes + 4u + 6u) * d +
                      9u * long_product + 3u * byte_product)) return false;
  t->rom_wait = t->ram_wait = 0;
  if (!fetch_span(t, back ? 0x8f4a : 0x8ed3, 1)) return false;
  /* Reverse traversal begins at the last index; both R14 writes retire in
   * the following uncached fetch before the first GETB observation. */
  return !back || (fetch_span(t, 0x8f4b, 6) && advance(t, 2u * d));
}

bool superfx_semantic_timing_expand_point(
    SuperFxSemanticTiming *t, bool back,
    const SuperFxProjectPointTimingInput *point, bool last) {
  if (!t || !t->valid || !point || t->pbr != 1 ||
      point->return_address != (back ? 0x8f76 : 0x8ef9) ||
      !matrix_code_uncached(t, 0x8ece, 0x904e)) return false;
  const uint64_t d = bus_cost(t);
  const uint64_t byte_product = (t->cfgr & 0x20u) ? 0u : cache_cost(t);
  /* Whole selected vertex prelude is37 uncached fetches after the GETB
   * entry, one R14 index advance and unsigned8 index*6. Projection itself
   * remains the shared whole9263 semantic service and may change CBR. */
  if (!advance(t, t->rom_wait) ||
      !advance(t, 38u * d + byte_product) ||
      !fetch_span(t, 0x9263, 1) ||
      !superfx_semantic_timing_project_point(t, point) ||
      !matrix_code_uncached(t, 0x8ece, 0x904e)) return false;
  /* Projected X/Y, ORed outcodes and remaining-count are four real word
   * publications. Expansion initialization always clears attribute mode,
   * so its selected post-projection path is27 source fetches including the
   * next-iteration/footer prefetch, never the dead texture branch. */
  if (!advance(t, 31u * d)) return false;
  t->rom_wait = t->ram_wait = 0;
  if (!last) return true;
  /* Back traversal restores the forward stream cursor with two R14 writes.
   * Both paths end at the same8E38 prefetched clip/raster continuation. */
  return advance(t, (back ? 15u : 7u) * d);
}

bool superfx_semantic_timing_face_sprite_begin(
    SuperFxSemanticTiming *t, bool rejected) {
  if (!t || !t->valid || t->pbr != 1) return false;
  const uint32_t d=bus_cost(t);
  /* Actual unsigned point-index*6, then the live projected X/Y and rotated
   * Z+objectZ observations. Three word publications precede the depth test.
   * The first GETB and every following R14 write preserve the shared ROM
   * buffer; memory phases preserve pending word serialization too. */
  if (!fetch_span(t,0x8ca3,1) || !advance(t,t->rom_wait) ||
      !fetch_span(t,0x8ca4,1)) return false;
  t->rom_wait=d;
  if (!fetch_span(t,0x8ca5,3) ||
      !advance(t,(t->cfgr&0x20u)?0u:cache_cost(t)) ||
      !fetch_span(t,0x8ca8,7) || !advance(t,t->ram_wait) ||
      !fetch_span(t,0x8caf,5) || !publish_word(t) ||
      !fetch_span(t,0x8cb4,1) || !advance(t,t->ram_wait) ||
      !fetch_span(t,0x8cb5,3) || !publish_word(t) ||
      !fetch_span(t,0x8cb8,9) || !advance(t,t->ram_wait) ||
      !fetch_span(t,0x8cc1,3) || !advance(t,t->ram_wait) ||
      !fetch_span(t,0x8cc4,4) || !publish_word(t) ||
      !fetch_span(t,0x8cc8,6) ||
      !fetch_span(t,rejected?0x8d02:0x8cce,1)) return false;
  if (rejected) {
    if (!fetch_span(t,0x8d03,1)) return false;
    t->rom_wait=d;
    if (!fetch_span(t,0x8d04,1) || !advance(t,t->rom_wait)) return false;
    t->rom_wait=d;
    return true;
  }
  return fetch_span(t,0x8ccf,4) && fetch_span(t,0x904f,1);
}

bool superfx_semantic_timing_face_sprite_end(
    SuperFxSemanticTiming *t, bool halve, uint8_t shape_bank) {
  if (!t || !t->valid || t->pbr != 1 || shape_bank>=0x40u) return false;
  const uint32_t d=bus_cost(t);
  /* The authored size byte is read and discarded by retail: the following
   * LMS mask controls B6 and the sign-dependent128/256 metadata at BC. */
  if (!fetch_span(t,0x8cd4,1)) return false;
  t->rom_wait=d;
  if (!fetch_span(t,0x8cd5,1) || !advance(t,t->rom_wait) ||
      !fetch_span(t,0x8cd6,1)) return false;
  t->rom_wait=d;
  if (!fetch_span(t,0x8cd7,3) || !advance(t,t->ram_wait) ||
      !fetch_span(t,0x8cda,5) || !publish_word(t) ||
      !fetch_span(t,0x8cdf,7) ||
      !fetch_span(t,halve?0x8ce6:0x8ce8,1) ||
      (halve && !fetch_span(t,0x8ce7,2)) ||
      !fetch_span(t,0x8ce9,3) || !publish_word(t) ||
      !fetch_span(t,0x8cec,3) || !publish_word(t) ||
      !fetch_span(t,0x8cef,4) || !publish_word(t) ||
      !fetch_span(t,0x8cf3,4) || !fetch_span(t,0xa787,1) ||
      !fetch_span(t,0xa788,1) || !fetch_span(t,0x8cf7,1) ||
      !fetch_span(t,0x8cf8,3) || !advance(t,t->ram_wait) ||
      !fetch_span(t,0x8cfb,2) || !advance(t,t->rom_wait)) return false;
  t->rombr=shape_bank;
  if (!fetch_span(t,0x8cfd,3) || !advance(t,t->ram_wait) ||
      !advance(t,t->rom_wait)) return false;
  t->rom_wait=d;
  return true;
}

#include "superfx_starfox_texture.inc"
#include "superfx_starfox_aux_timing.inc"
