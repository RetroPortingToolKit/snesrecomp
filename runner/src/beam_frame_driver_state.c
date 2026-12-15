#include "beam_frame_driver.h"
#include "cpu_state.h"
#include "common_rtl.h"
#include "snes/saveload.h"
#include "snes/ppu.h"
#include <stddef.h>
#include <string.h>

typedef struct {
  uint32_t magic, size, resume_pc, wai_halted;
  /* What the WAI resume clock is computed from (beam_frame_driver.c): 0 unless
   * halted. */
  uint64_t wai_done, wai_rise;
  /* BFS3: the last instruction the current slice started and the DMA clocks
   * charged since it started. An interrupt taken before the next instruction
   * is timed from them (beam_frame_driver.c, take_interrupt and the NMI/IRQ
   * approach), so a state that drops them resumes a few clocks off: measured
   * as SMW's run-ahead real frames ending 2 master clocks late after
   * rollbacks. Both 0 when no instruction has started, so equal machines save
   * equal bytes (netplay compares them). */
  uint32_t last_pc, pad;
  uint64_t dma_since_last;
} BeamFrameState;
#define BEAM_STATE_MAGIC 0x33534642u /* BFS3 */
/* A BFS2 chunk is the same layout without the last-instruction fields. It
 * still loads, as a driver that has started no instruction: exactly what a
 * fresh process resumed it with before BFS3. */
#define BEAM_STATE_V2_MAGIC 0x32534642u /* BFS2 */
#define BEAM_STATE_V2_SIZE offsetof(BeamFrameState, last_pc)
_Static_assert(offsetof(BeamFrameState, last_pc) == 32 && sizeof(BeamFrameState) == 48,
               "BFS2 is the first 32 bytes of BFS3");

/* The size of the chunk a magic number announces; 0 for none. */
static size_t beam_state_size(uint32_t magic) {
  return magic == BEAM_STATE_MAGIC ? sizeof(BeamFrameState)
      : magic == BEAM_STATE_V2_MAGIC ? BEAM_STATE_V2_SIZE : 0;
}

static bool beam_state_valid(const BeamFrameState *s) {
  size_t size = beam_state_size(s->magic);
  return size && s->size == size &&
      s->wai_halted <= 1 && s->resume_pc <= 0xffffffu &&
      (!s->wai_done || s->wai_done >= 12u) &&
      (s->wai_halted || (!s->wai_done && !s->wai_rise)) &&
      (!s->resume_pc || cpu_pc24_resumable(s->resume_pc)) &&
      s->last_pc <= 0xffffffu && !s->pad && (s->last_pc || !s->dma_since_last);
}

/* The bridge identity names the envelope, not this chunk's layout: BFS2 saves
 * keep loading, so it stays. */
const char *snes_beam_frame_driver_state_identity(void) {
  return "beam-frame-state-v2";
}

bool snes_beam_frame_driver_state_preflight(const void *data, size_t size) {
  if (!data || size < 8) return false;
  uint32_t expected_version, version;
  size_t guest = RtlSnapshotGuestSize(&expected_version);
  size_t execution = RtlExecutionStateSize();
  size_t raster = ppu_rasterStateSize();
  size_t extra = sizeof(BeamFrameState) + execution + raster;
  memcpy(&version, (const uint8_t *)data + 4, sizeof version);
  if (!guest || guest > SIZE_MAX - extra || version != expected_version ||
      size < guest + 8) return false;
  BeamFrameState state;
  memset(&state, 0, sizeof state);
  const uint8_t *chunk = (const uint8_t *)data + guest;
  memcpy(&state, chunk, 8);
  size_t beam = beam_state_size(state.magic);
  if (!beam || size != guest + beam + execution + raster) return false;
  memcpy(&state, chunk, beam);
  return beam_state_valid(&state) &&
      RtlExecutionStateValid(chunk + beam, execution) &&
      ppu_rasterStateValid(chunk + beam + execution, raster);
}

void snes_beam_frame_driver_state_save(SaveLoadInfo *sli) {
  BeamFrameState state;
  memset(&state, 0, sizeof state);
  state.magic = BEAM_STATE_MAGIC;
  state.size = sizeof state;
  bool wai;
  snes_beam_frame_driver_get_position(&state.resume_pc, &wai);
  state.wai_halted = wai;
  snes_beam_frame_driver_get_wai_clocks(&state.wai_done, &state.wai_rise);
  snes_beam_frame_driver_get_last_instruction(&state.last_pc, &state.dma_since_last);
  sli->func(sli, &state, sizeof state);
  RtlSaveExecutionState(sli);
  if (!ppu_rasterStateSave(sli)) RtlStateStreamFail(sli);
}

void snes_beam_frame_driver_state_load(SaveLoadInfo *sli, uint32_t version) {
  (void)version;
  BeamFrameState state;
  memset(&state, 0, sizeof state);
  sli->func(sli, &state, 8); /* magic and size: which layout follows */
  size_t size = beam_state_size(state.magic);
  if (!size || state.size != size) {
    RtlStateStreamFail(sli);
    return;
  }
  sli->func(sli, (uint8_t *)&state + 8, size - 8);
  if (!beam_state_valid(&state) || !RtlLoadExecutionState(sli) ||
      !ppu_rasterStateLoad(sli)) {
    RtlStateStreamFail(sli);
    return;
  }
  snes_beam_frame_driver_set_position(state.resume_pc, state.wai_halted != 0);
  snes_beam_frame_driver_set_wai_clocks(state.wai_done, state.wai_rise);
  snes_beam_frame_driver_set_last_instruction(state.last_pc, state.dma_since_last);
}

void snes_beam_frame_driver_state_loaded(uint32_t version) {
  (void)version;
  /* Restore the existing full CPU/bridge/APU/MMIO residue after the generic
   * loader's beam reconciliation. Do not maintain a partial second copy. */
  RtlApplyExecutionState();
}
