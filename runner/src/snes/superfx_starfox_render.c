#include "superfx_starfox_render.h"
#include "superfx_starfox_dots.h"
#include "superfx_starfox_hud.h"
#include "program_sources.h"
#include "sha256.h"

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint8_t ram_byte(const SuperFx *f, uint16_t address) {
  const uint32_t at = (((uint32_t)f->rambr << 16) | address) & f->ram_mask;
  return f->ram[at];
}

static uint16_t ram_word(const SuperFx *f, uint16_t address) {
  return (uint16_t)(ram_byte(f, address) |
                   ((uint16_t)ram_byte(f, (uint16_t)(address + 1u)) << 8));
}

static void store_byte(SuperFxSemanticOutput *out, uint16_t address,
                       uint8_t value) {
  superfx_semantic_store8(out, ((uint32_t)out->core->rambr << 16) | address,
                         value);
}

static void store_word(SuperFxSemanticOutput *out, uint16_t address,
                       uint16_t value) {
  store_byte(out, address, (uint8_t)value);
  store_byte(out, (uint16_t)(address + 1u), (uint8_t)(value >> 8));
}

static uint8_t rom_byte(const SuperFx *f, uint8_t bank, uint16_t address) {
  const uint32_t offset = bank < 0x40u
      ? (((uint32_t)bank << 15) | (address & 0x7fffu))
      : (((uint32_t)bank << 16) | address);
  return f->rom[offset & f->rom_mask];
}

static uint16_t rom_word(const SuperFx *f, uint8_t bank, uint16_t address) {
  return (uint16_t)(rom_byte(f, bank, address) |
      ((uint16_t)rom_byte(f, bank, (uint16_t)(address + 1u)) << 8));
}

static void read_render_inputs(const SuperFx *f, SuperFxRenderTimingInputs *inputs) {
  inputs->clear_tail = (ram_word(f, 0x01b2) & 0xffu) != 0;
  const uint16_t dots = ram_word(f, 0x019e);
  inputs->ground_or_dust = dots < 0x8000u
      ? (int16_t)dots : (int16_t)((int32_t)dots - 0x10000);
  inputs->shadows = (ram_word(f, 0x01a0) & 8u) != 0;
  inputs->meters = (ram_word(f, 0x021c) & 0xffu) != 0;
  inputs->particles = ram_word(f, 0x1a28) != 0;
}

bool superfx_starfox_render_inputs(SuperFxSemanticOutput *out,
                                  SuperFxRenderTimingInputs *inputs) {
  if (!out || !out->core || !inputs || !out->core->ram ||
      out->core->ram_size < 0x8000u || !out->core->rom_size) return false;
  /* AC1D's initial fetches and first LMS synchronization retire all legal
   * incoming residuals before these fields are consumed. Keep that cost in
   * the independent timing state initialized from the actual source core. */
  superfx_semantic_retire_inputs(out);
  read_render_inputs(out->core, inputs);
  return true;
}

bool superfx_starfox_clear_bitmap_tail(SuperFxSemanticOutput *out) {
  if (!out || !out->core || out->core->ram_size < 0x8000u) return false;
  /* Actual retail B0BB: 5376 word stores, RAMBR5600..7FFF. This does not
   * flush either pixel cache or clear the separately owned first half. */
  for (uint32_t address = 0x5600; address < 0x8000; ++address)
    store_byte(out, (uint16_t)address, 0);
  return true;
}

void superfx_starfox_shadow_pass(SuperFxSemanticOutput *out, bool shadow) {
  if (out && out->core) store_word(out, 0x01a2, shadow ? 1u : 0u);
}

void superfx_starfox_begin_hud(SuperFxSemanticOutput *out) {
  if (out && out->core) out->core->por = 0;
}

bool superfx_starfox_update_particles(SuperFxSemanticOutput *out,
                                    SuperFxParticleTimingCounts *counts) {
  if (!out || !out->core || !counts || !out->core->rom_size ||
      out->core->ram_size < 0x2b14u) return false;
  SuperFx *f = out->core;
  memset(counts, 0, sizeof(*counts));
  /* Actual retail D624..D68A: stride14, pool1AAC, 300 records. This ages
   * existing particles; creation/movement in an object's particle draw is a
   * different semantic operation and must not be silently omitted. */
  f->rombr = 0x14;
  for (unsigned slot = 0; slot < 300; ++slot) {
    const uint16_t at = (uint16_t)(0x1aacu + slot * 14u);
    const uint8_t life = ram_byte(f, at);
    if (!life) {
      ++counts->dead;
      store_word(out, (uint16_t)(at + 12u), 0);
      continue;
    }
    ++counts->live;
    const uint8_t next_life = (uint8_t)(life - 1u);
    store_byte(out, at, next_life);
    const uint8_t flags = ram_byte(f, (uint16_t)(at + 1u));
    if (flags & 16u) {
      if (next_life < 32u) {
        ++counts->fade_below_32;
        /* Actual IWT R14,#BCBC, ROMBR14; the loaded image remains writable
         * through its guarded edit API and the value is never baked in. */
        const uint8_t colour = rom_byte(f, 0x14,
                                       (uint16_t)(0xbcbcu + next_life));
        store_byte(out, (uint16_t)(at + 2u), colour);
      } else ++counts->fade_at_least_32;
    }
    if (flags & 1u) {
      ++counts->live_alive;
      store_byte(out, (uint16_t)(at + 1u), (uint8_t)(flags & (uint8_t)~1u));
    } else {
      store_byte(out, at, 0);
      store_word(out, (uint16_t)(at + 12u), 0);
    }
  }
  return true;
}

enum { kDustTrialCapacity = 4096 };
typedef struct RenderContext {
  SuperFxStarFoxProvider *provider;
  SuperFxSemanticOutput *out;
  SuperFxRenderTimingInputs inputs;
  SuperFxStarFoxDecline failure;
  SuperFxStarFoxObject object;
  SuperFxGridPointTiming grid[225];
  SuperFxDustPointTiming dust[120];
  SuperFxDustTrialTiming trials[kDustTrialCapacity];
} RenderContext;

static int16_t signed_word(uint16_t value) {
  return value < 0x8000u ? (int16_t)value : (int16_t)((int32_t)value - 0x10000);
}

static int8_t signed_byte(uint8_t value) {
  return value < 0x80u ? (int8_t)value : (int8_t)((int16_t)value - 0x100);
}

static bool draw_object(void *context, SuperFxSemanticTiming *timing,
                         SuperFxViewDrawOperation operation) {
  RenderContext *c = context;
  SuperFxStarFoxObject *object = &c->object;
  SuperFx *f = c->out->core;
  object->service_pc = operation == kSuperFxViewDrawObject8456 ? 0x8456 : 0xcca8;
  if (operation == kSuperFxViewDrawObject8456) {
    /* Actual mshowobj2 selects original light/shadow mode before construction. */
    const uint16_t flags = object->shadow
        ? (uint16_t)((ram_word(f, 0x0054) & 0x1000u) | 0x2000u) : 0x8000u;
    store_word(c->out, 0x0054, flags);
  }
  if (!c->provider->object_service ||
      !c->provider->object_service(c->provider->context, c->out, timing,
          operation == kSuperFxViewDrawObject8456 ? kSuperFxViewShape
                                                 : kSuperFxViewScaledSprite,
          object)) {
    c->failure = kSuperFxStarFoxMissingObjectBody;
    return false;
  }
  return true;
}

static bool prepare_shape(RenderContext *c, SuperFxSemanticTiming *timing) {
  SuperFx *f = c->out->core;
  SuperFxStarFoxObject *object = &c->object;
  if (object->shadow)
    object->shape = rom_word(f, 0, (uint16_t)(object->shape + 20u));
  const uint16_t header_colour = rom_word(f, 0, (uint16_t)(object->shape + 18u));
  const uint16_t default_colour = ram_word(f, 0x1a2a);
  const SuperFxViewMaterialTimingInput material = {
    object->flags, object->shadow, object->colour_pointer, header_colour,
    default_colour, (uint16_t)object->z
  };
  if (!superfx_semantic_timing_view_material(timing, &material)) return false;
  const bool flash = (object->flags & 2u) != 0;
  const bool special = (object->flags & 1u) != 0;
  const bool sprite = (object->flags & 0x20u) != 0;
  if (flash && !sprite) object->colour_pointer = special ? 0x80fc : 0x800c;
  else if (!flash && special) object->colour_pointer = 0x82ed;
  else if (!object->colour_pointer)
    object->colour_pointer = header_colour == 0x8213u && default_colour
        ? default_colour : header_colour;
  store_word(c->out, 0x004a, object->colour_pointer);
  object->shift = rom_byte(f, 0, (uint16_t)(object->shape + 7u));
  store_word(c->out, 0x0032, object->shift);
  store_word(c->out, f->r[10].data, object->shape);
  f->r[10].data = (uint16_t)(f->r[10].data + 2u);
  const uint16_t depth = (uint16_t)object->z;
  const unsigned lod_offset = depth >= 3000u ? 26u : depth >= 2000u ? 24u
      : depth >= 1000u ? 22u : 0u;
  object->selected_shape = lod_offset
      ? rom_word(f, 0, (uint16_t)(object->shape + lod_offset)) : object->shape;
  object->points = rom_word(f, 0, object->selected_shape);
  object->data_bank = rom_byte(f, 0, (uint16_t)(object->selected_shape + 2u));
  object->faces = rom_word(f, 0, (uint16_t)(object->selected_shape + 3u));
  store_word(c->out, 0x0016, object->points);
  store_word(c->out, 0x001c, object->data_bank);
  store_word(c->out, 0x0018, object->faces);
  f->r[10].data = (uint16_t)(f->r[10].data - 2u);
  if (ram_word(f, f->r[10].data) != object->shape) return false;
  store_word(c->out, 0x0048, object->explosion);
  store_word(c->out, 0x0044, object->animation);
  store_word(c->out, 0x0046, object->colour_frame);
  object->base_size = rom_word(f, 0, (uint16_t)(object->shape + 16u));
  if (sprite && !object->shadow) {
    f->rombr = 0;
    store_word(c->out, 0x0098, object->base_size);
    store_word(c->out, 0x00c4, object->depth_offset);
    store_word(c->out, 0x00bc, (uint16_t)(int16_t)object->texture_x);
  } else {
    store_word(c->out, 0x01a4, object->depth_offset);
    store_word(c->out, 0x00ae, (uint16_t)((uint16_t)(uint8_t)object->texture_x << 8));
    store_word(c->out, 0x00b0, (uint16_t)((uint16_t)(uint8_t)object->texture_y << 8));
  }
  const SuperFxViewDrawTimingInput draw = {
    object->flags, object->shadow, object->points != 0, object->faces != 0,
    object->x, object->y, object->z, object->base_size
  };
  return superfx_semantic_timing_view_draw(timing, &draw, draw_object, c);
}

static bool view_record(void *context, SuperFxSemanticTiming *timing,
                        SuperFxViewSemanticStage stage,
                        SuperFxViewRecordTimingInput *record) {
  RenderContext *c = context;
  SuperFx *f = c->out->core;
  const uint16_t at = record->address;
  if (stage == kSuperFxViewBeginRecord) {
    /* Real record producer has70 slots of30 bytes. Invalid/wrapped records
     * leave this supported contract on the original floor, not on a mod ban. */
    if (at < 0x0ef2u || at >= 0x0ef2u + 70u * 30u ||
        (at - 0x0ef2u) % 30u) {
      c->failure = kSuperFxStarFoxUnsupportedRecords;
      return false;
    }
    record->flags = ram_byte(f, (uint16_t)(at + 7u));
    return true;
  }
  if (stage == kSuperFxViewReadNext) {
    /* Read AFTER the selected body's effects, as the original tail does. */
    record->next = ram_word(f, at);
    return true;
  }
  SuperFxStarFoxObject *object = &c->object;
  memset(object, 0, sizeof(*object));
  object->address = at;
  object->flags = record->flags;
  object->shadow = record->shadow;
  object->shape = ram_word(f, (uint16_t)(at + 8u));
  for (unsigned i = 0; i < 3; ++i)
    object->rotation[i] = ram_byte(f, (uint16_t)(at + 4u + i));
  /* These are pre-existing camera-space record INPUTS. No native code writes
   * its presentation recomputation back to +12/+14 or bypasses02F4FF. */
  const uint16_t position = (uint16_t)(at + (record->shadow ? 0x0au : 0x10u));
  object->y = signed_word(ram_word(f, position));
  object->x = signed_word(ram_word(f, (uint16_t)(position + 2u)));
  object->z = signed_word(ram_word(f, (uint16_t)(position + 4u)));
  object->colour_pointer = ram_word(f, (uint16_t)(at + 0x16u));
  object->explosion = ram_byte(f, (uint16_t)(at + 0x18u));
  object->animation = ram_byte(f, (uint16_t)(at + 0x19u));
  object->colour_frame = ram_byte(f, (uint16_t)(at + 0x1au));
  object->depth_offset = ram_byte(f, (uint16_t)(at + 0x1bu));
  object->texture_x = signed_byte(ram_byte(f, (uint16_t)(at + 0x1cu)));
  object->texture_y = signed_byte(ram_byte(f, (uint16_t)(at + 0x1du)));
  for (unsigned i = 0; i < 9; ++i)
    object->world_matrix[i] = signed_word(ram_word(f, (uint16_t)(0x00d2u + 2u * i)));
  object->vanish_x = signed_word(ram_word(f, 0x0034));
  object->vanish_y = signed_word(ram_word(f, 0x0036));
  object->depth_colours = ram_word(f, 0x004e);
  object->depth_thresholds = ram_word(f, 0x0050);
  if (stage == kSuperFxViewParticleObject) {
    object->particle_unique = ram_word(f, (uint16_t)(at + 0x0au));
    object->particle_amount = ram_byte(f, (uint16_t)(at + 0x0cu));
    object->particle_life = ram_byte(f, (uint16_t)(at + 0x0du));
    object->particle_kind = ram_byte(f, (uint16_t)(at + 0x0eu)) & 7u;
  }

  /* Actual common input/setup effects, in source order. The timing prefix
   * independently accounts for their code fetches and buffered stores. */
  f->rombr = 0;
  store_word(c->out, 0x0132, 0);
  store_word(c->out, f->r[10].data, at);
  f->r[10].data = (uint16_t)(f->r[10].data + 2u);
  for (unsigned i = 0; i < 3; ++i)
    store_word(c->out, (uint16_t)(0x0020u + 2u * i), object->rotation[i]);
  if (record->shadow) store_word(c->out, 0x0054,
                                (record->flags & 4u) ? 0x1000u : 0u);
  bool skipped = false;
  if (!superfx_semantic_timing_view_record_prefix(timing, record->flags,
                                                 record->shadow, &skipped))
    return false;
  if (!skipped) {
    SuperFxViewSemanticStage classified;
    if (!superfx_semantic_timing_view_record_classification(timing, record->flags,
                                                           record->shadow, &classified) ||
        classified != stage) return false;
    store_word(c->out, 0x0028, (uint16_t)object->y);
    store_word(c->out, 0x0026, (uint16_t)object->x);
    store_word(c->out, 0x002a, (uint16_t)object->z);
    if (stage == kSuperFxViewShape || stage == kSuperFxViewScaledSprite) {
      if (!prepare_shape(c, timing)) return false;
    } else {
      object->service_pc = stage == kSuperFxViewText ? 0xad9b : 0xad40;
      if (!c->provider->object_service ||
          !c->provider->object_service(c->provider->context, c->out, timing,
                                        stage, object)) {
        c->failure = kSuperFxStarFoxMissingObjectBody;
        return false;
      }
    }
  } else if (stage != kSuperFxViewSkipRecord) return false;
  f->r[10].data = (uint16_t)(f->r[10].data - 2u);
  return ram_word(f, f->r[10].data) == at;
}

static bool prepare_view(RenderContext *c, SuperFxSemanticTiming *timing,
                          bool shadow) {
  SuperFx *f = c->out->core;
  const uint16_t head = ram_word(f, 0x021e);
  const uint16_t returning = shadow ? 0xac5a : 0xac63;
  if (head) {
    store_word(c->out, f->r[10].data, returning);
    f->r[10].data = (uint16_t)(f->r[10].data + 2u);
  }
  if (!superfx_semantic_timing_view(timing, head, shadow, view_record, c))
    return false;
  if (head) {
    f->r[10].data = (uint16_t)(f->r[10].data - 2u);
    if (ram_word(f, f->r[10].data) != returning) return false;
  }
  return true;
}

static bool render_operation(void *context, SuperFxSemanticTiming *timing,
                              SuperFxRenderSemanticOperation operation) {
  RenderContext *c = context;
  SuperFx *f = c->out->core;
  SuperFxStarFoxMeterInputs meter = {0};
  SuperFxStarFoxHudInputs hud = {0};
  bool ok = false;
  switch (operation) {
    case kSuperFxRenderClearTail:
      f->r[11].data = 0xac2c;
      ok = superfx_starfox_clear_bitmap_tail(c->out) &&
           superfx_semantic_timing_clear_bitmap_tail(timing);
      break;
    case kSuperFxRenderGroundGrid:
      f->r[11].data = 0xac3c;
      ok = superfx_starfox_grid(c->out, c->grid) &&
           superfx_semantic_timing_grid(timing, c->grid);
      break;
    case kSuperFxRenderSpaceDust: {
      uint32_t trials = 0;
      f->r[11].data = 0xac44;
      ok = superfx_starfox_dust(c->out, c->trials, kDustTrialCapacity,
                                &trials, c->dust) &&
           superfx_semantic_timing_dust(timing, c->trials, trials, c->dust);
      break;
    }
    case kSuperFxRenderShadowView:
    case kSuperFxRenderNormalView: {
      const bool shadow = operation == kSuperFxRenderShadowView;
      f->r[10].data = 0x04c2;
      f->r[11].data = shadow ? 0xac5a : 0xac63;
      superfx_starfox_shadow_pass(c->out, shadow);
      ok = prepare_view(c, timing, shadow);
      break;
    }
    case kSuperFxRenderBoostMeter:
      f->r[10].data = 0x04c2;
      superfx_starfox_begin_hud(c->out);
      ok = superfx_starfox_boost_meter(c->out, &meter) &&
           superfx_semantic_timing_boost_meter(timing, &meter);
      break;
    case kSuperFxRenderDamageMeter:
      ok = superfx_starfox_damage_meter(c->out, &meter) &&
           superfx_semantic_timing_damage_meter(timing, &meter);
      break;
    case kSuperFxRenderBossMeter:
      ok = superfx_starfox_boss_meter(c->out, &meter) &&
           superfx_semantic_timing_boss_meter(timing, &meter);
      break;
    case kSuperFxRenderHud:
      f->r[10].data = 0x04c2;
      superfx_starfox_begin_hud(c->out);
      ok = superfx_starfox_hud(c->out, &hud) &&
           superfx_semantic_timing_hud(timing, &hud);
      break;
    case kSuperFxRenderParticleUpdate: {
      SuperFxParticleTimingCounts counts;
      f->r[11].data = 0xac93;
      ok = superfx_starfox_update_particles(c->out, &counts) &&
           superfx_semantic_timing_particles(timing, &counts);
      break;
    }
  }
  if (ok) read_render_inputs(f, &c->inputs);
  return ok;
}

static bool span_contains(const SuperFxStarFoxProgramSpan *span, uint32_t pc24) {
  /* GSU PBR01's lower and upper halves address the same LoROM bytes. Raw
   * point commands select low-PC dispatch stubs (0004,0008,...), while
   * ordinary calls use their high aliases. Guard/cache coverage is physical. */
  if ((pc24 >> 16) != (span->pc24 >> 16)) return false;
  const uint32_t address = pc24 & 0x7fffu;
  const uint32_t begin = span->pc24 & 0x7fffu;
  return address >= begin && address - begin < span->size;
}

static SuperFxStarFoxDecline admit_program(const SuperFx *f,
                                           const SuperFxStarFoxProgram *p) {
  if (!p || !p->complete || !p->spans || !p->span_count)
    return kSuperFxStarFoxIncompleteProgram;
  /* Code only: data tables, shapes, palettes and RAM remain live inputs. */
  for (uint32_t i = 0; i < p->span_count; ++i) {
    const SuperFxStarFoxProgramSpan *s = p->spans + i;
    const uint32_t address = 0x8000u | (s->pc24 & 0x7fffu);
    if ((s->pc24 >> 16) != 1 || !s->size ||
        s->size > 0x10000u - address || address > f->rom_size ||
        s->size > f->rom_size - address)
      return kSuperFxStarFoxIncompleteProgram;
    uint8_t digest[32];
    sha256_compute(f->rom + address, s->size, digest);
    if (memcmp(digest, s->sha256, sizeof(digest)))
      return kSuperFxStarFoxProgramChanged;
  }
  /* The core may execute a previously filled or CPU-edited cache line even
   * when the loaded image is unchanged. Check only covered program bytes. */
  for (unsigned line = 0; line < 32; ++line) {
    if (!f->cache_valid[line]) continue;
    for (unsigned byte = 0; byte < 16; ++byte) {
      const unsigned offset = line * 16u + byte;
      const uint16_t address = (uint16_t)(f->cbr + offset);
      const uint32_t pc24 = 0x010000u | address;
      for (uint32_t i = 0; i < p->span_count; ++i) {
        if (!span_contains(p->spans + i, pc24)) continue;
        const uint32_t rom_offset = (0x8000u | (address & 0x7fffu)) & f->rom_mask;
        if (f->cache[offset] != f->rom[rom_offset])
          return kSuperFxStarFoxCacheChanged;
        break;
      }
    }
  }
  return kSuperFxStarFoxReady;
}

static void record_decline(SuperFxStarFoxProvider *provider,
                            SuperFxStarFoxDecline reason) {
  static const char *const reasons[kSuperFxStarFoxDeclineCount] = {
    "ready", "not a fresh program start", "incomplete program declaration",
    "program bytes changed", "executing cache bytes changed",
    "CPU can observe RAM during the job", "private allocation failed",
    "unsupported draw-record layout", "whole object service unavailable",
    "whole logical timing incomplete", "completion submission failed"
  };
  provider->last_decline = reason;
  if (reason > kSuperFxStarFoxReady && reason < kSuperFxStarFoxDeclineCount &&
      ++provider->declined[reason] == 1)
    fprintf(stderr, "[superfx-native] whole RenderObjects declined: %s\n",
            reasons[reason]);
}

void superfx_starfox_render_provider(SuperFx *f, void *provider_data) {
  SuperFxStarFoxProvider *provider = provider_data;
  if (!f || !provider) return;
  ++provider->attempted;
  if (f->pipeline_pc != 0x01ac1du ||
      f->semantic_progress.entry_pc24 != 0x01ac1du) {
    record_decline(provider, kSuperFxStarFoxNotFreshEntry);
    return;
  }
  SuperFxStarFoxDecline reason = admit_program(f, provider->program);
  if (reason == kSuperFxStarFoxReady && (f->scmr & 0x18u) != 0x18u)
    reason = kSuperFxStarFoxVisibleRamDuringJob;
  if (reason != kSuperFxStarFoxReady) { record_decline(provider, reason); return; }
  RenderContext *c = calloc(1, sizeof(*c));
  if (!c) { record_decline(provider, kSuperFxStarFoxPrivateAllocation); return; }
  c->provider = provider;
  c->out = superfx_semantic_begin(f);
  SuperFxSemanticTiming timing;
  SuperFxSemanticStopTiming stop;
  bool ok = c->out && superfx_semantic_timing_init(&timing, f) &&
      superfx_starfox_render_inputs(c->out, &c->inputs);
  if (ok) {
    c->out->core->r[10].data = 0x04c2;
    ok = superfx_semantic_timing_renderobjects(&timing, &c->inputs,
                                               render_operation, c, &stop);
  }
  if (ok) {
    /* Flush actual native output. Timing already priced the ORIGINAL final
     * cache/buffer operations; no private host-work count changes that cost. */
    c->out->core->r[0].data = superfx_semantic_rpix(c->out, 0, 0);
    c->out->core->cbr = timing.cbr;
    c->out->core->rombr = timing.rombr;
    c->out->core->rambr = timing.rambr;
    c->out->core->colr = timing.colr;
    c->out->core->por = timing.por;
    c->out->core->romcl = timing.rom_wait;
    c->out->core->ramcl = timing.ram_wait;
    for (unsigned line = 0; line < 32; ++line) {
      const bool valid = (timing.cache_valid & (UINT32_C(1) << line)) != 0;
      c->out->core->cache_valid[line] = valid;
      if (valid && (timing.cache_discarded || !f->cache_valid[line]))
        for (unsigned byte = 0; byte < 16; ++byte) {
        const unsigned offset = line * 16u + byte;
        const uint16_t address = (uint16_t)(timing.cbr + offset);
        c->out->core->cache[offset] = rom_byte(f, timing.pbr, address);
      }
    }
    /* Actual AC95 STOP has just fetched AC96 NOP. The core's completion
     * performs the ordinary post-STOP R15 increment toAC97 once. */
    c->out->core->r[15].data = 0xac96;
    c->out->core->r[15].modified = false;
    ok = stop.stop_fetch_clocks <= UINT32_MAX &&
        superfx_semantic_submit(f, stop.before_stop_clocks,
                                 (uint32_t)stop.stop_fetch_clocks);
    if (!ok) c->failure = kSuperFxStarFoxSubmitFailed;
  }
  if (ok) {
    ++provider->submitted;
    if (f->semantic_unpaced) ++provider->replay_submitted;
    else ++provider->authoritative_submitted;
    provider->last_decline = kSuperFxStarFoxReady;
  } else {
    superfx_semantic_decline(f);
    record_decline(provider, c->failure ? c->failure : kSuperFxStarFoxIncompleteTiming);
  }
  free(c);
}
