#ifndef SNESRECOMP_WS_SHADOW_H
#define SNESRECOMP_WS_SHADOW_H

#include <stdbool.h>
#include <stdint.h>

// Presentation-only, world-keyed BG tilemap storage for streaming games.
// Games opt a layer in each frame; the authentic 256-pixel region reads real
// VRAM unless an explicit presentation override applies. Supports 8x8 and 16x16 (BGMODE big-tile)
// layers, and both 64-wide and streamed 32-wide tilemaps.
enum {
  kWsShadowXTiles = 4096,
  /* X2/X3 layouts span 32 screens vertically. Keep dynamic game writes
   * addressable through that full height, including the rocket hangar. */
  kWsShadowYTiles = 1024,
};

void WsShadowReset(void);

/* True world-space camera origin for shadow keys (tile capture / margins).
 * For games where PPU scroll == camera (SMW-style), pass hScroll/vScroll.
 * For strip-streaming games (Metal Warriors), pass the WRAM camera and also
 * call WsShadowSetScroll with the PPU buffer scroll. */
void WsShadowSetWorld(int layer, uint32_t worldX, uint32_t worldY);
/* Per-frame opt-out for a complete hardware canvas (for example a static
 * parallax texture). Render the actual circular VRAM map in the gutters.
 * The next SetWorld/Frame registration restores world-source lookup. */
void WsShadowUseVram(int layer);
/* Frame-local object-canvas filter. Apply only to tile chunks wholly outside
 * the native256 columns, using the exact tile/map address the renderer read.
 * No history or world-source substitution; native/straddling chunks retain
 * VRAM. Register after WsShadowFrame; the next frame or UseVram clears it. */
struct Ppu;
typedef uint16_t (*WsShadowVramMarginFilter)(void *context,
                                  uint16_t mapWordAdr, uint16_t realTile);
void WsShadowUseFilteredVram(int layer, const struct Ppu *ppu,
                             WsShadowVramMarginFilter filter, void *context);

/* Exact, uncached map source for a streaming title. Register after SetWorld
 * each frame. Queries use the rendered scanline's scroll phase and map-width
 * horizontal aliases, and cover positions beyond the history cache bounds.
 * Native pixels retain VRAM; recent explicit game writes keep precedence,
 * except for an explicit Override result. nativeOverrides additionally allows
 * that result inside the native region. MarginOverride wins over uploads only
 * outside the native region; Exact never replaces native VRAM. */
typedef enum WsShadowSource {
  kWsShadowMiss, kWsShadowExact, kWsShadowOverride, kWsShadowMarginOverride
} WsShadowSource;
/* Override is a presentation substitution (for example the hidden face of a
 * two-sided boss door), which also wins over recent dynamic game uploads. */
typedef WsShadowSource (*WsShadowWorldProvider)(void *context, uint32_t worldTileX,
                                      uint32_t worldTileY, uint16_t *entry);
void WsShadowSetWorldProvider(int layer, WsShadowWorldProvider provider,
                              void *context, bool nativeOverrides);

/* PPU scroll used to address the streaming VRAM tilemap window and to convert
 * scanline-wrapped Y back to world Y. Defaults to the SetWorld values. */
void WsShadowSetScroll(int layer, uint32_t scrollX, uint32_t scrollY);

void WsShadowSetBlankTile(int layer, int blankEntry);

// Periodic-fold mode: for layers whose content is horizontally periodic
// (typical parallax backdrops), margin tiles are folded to the congruent
// column inside the native 32-column window. The period is re-detected
// from the natively displayed columns every frame, so folded margins can
// never be stale and never expose unwritten map regions; rows with no
// exact period keep the plain map-wrap fallback. Mutually exclusive with
// WsShadowSetWorld for the same layer (the last registration wins).
void WsShadowSetPeriodicFold(int layer);

/* Keep world-keyed entries across frames instead of clearing every present.
 * The viewport capture still overwrites in-view tiles each frame, so only
 * off-view margins read history. History is dropped automatically when the
 * layer's tilemap base changes (room/scene switch). Off by default. */
void WsShadowSetRetainHistory(int layer, bool retain);

/* Total tilemap columns to capture per frame (default: the 256px viewport
 * plus one fine-scroll overhang column). Games that draw extra valid columns
 * beyond the viewport (streaming headroom) can widen this so margins pick
 * them up. Clamped to the 32/64-column map width. */
void WsShadowSetCaptureCols(int layer, int totalCols);

/* How many tile columns west of the live strip retainHistory keeps (default
 * 12 ≈ 192px at 16×16). Widescreen games should set this to the margin
 * budget in tiles (+ small slop) so left-gutter props despawn once they
 * leave the wide viewport instead of lingering for a full native buffer. */
void WsShadowSetWestKeep(int layer, int tiles);

/* Mirror of WestKeep for the EAST side. Defaults to 0, which reproduces the
 * original behaviour exactly (all history east of the live strip is pruned
 * every frame) so no existing game changes.
 *
 * Set this for a game that scrolls LEFT: east is then the TRAILING edge, and
 * with the default prune its history is discarded before the trailing gutter
 * can ever be served from it. Measured on Mega Man X2 — walking right, the
 * west gutter was served from history; walking left, the east gutter was
 * pixel-identical to no-history at all. */
void WsShadowSetEastKeep(int layer, int tiles);

/* Always-on margin lookup accounting, split by side. Cumulative since process
 * start; never armed. Without this, "the gutter looks unchanged" cannot be
 * told apart from "history was never consulted" or "consulted and missed". */
typedef struct WsShadowMarginStat {
  uint64_t westHit, westMiss, eastHit, eastMiss;
  /* PrefillTile accounting: cells seeded first-time, and guess-origin cells
   * rewritten because the game's CPU-side map re-resolved differently (a
   * nonzero refresh count is the signature of prefill racing a still-
   * streaming room map, e.g. on a clean-launch first widescreen frame). */
  uint64_t prefillSeed, prefillRefresh;
  /* Source selected after a miss. rawFallback is the dangerous case for a
   * rolling tilemap: the renderer consumed wrapped VRAM because no exact,
   * folded, or verified-blank source was available. */
  uint64_t westFold, eastFold;
  uint64_t westBlank, eastBlank;
  uint64_t westRawFallback, eastRawFallback;
} WsShadowMarginStat;
void WsShadowGetMarginStats(int layer, WsShadowMarginStat *out);

/* Read-only diagnostic lookup in the world-keyed store. This does not alter
 * hit/miss counters or renderer state. It lets offline route audits compare
 * the exact tilemap entry served in a margin with the entry later captured
 * when that same world cell reaches the native viewport. */
bool WsShadowLookupWorldTile(int layer, uint32_t worldTileX,
                             uint32_t worldTileY, uint16_t *entry);

/* Debug/observability: read one shadow cell without touching stats.
 * Returns 0 = cell invalid, 1 = captured from real VRAM (authoritative),
 * 2 = prefill guess (still refreshable). *entry is set for 1/2. */
int WsShadowDebugCell(int layer, uint32_t worldTileX, uint32_t worldTileY,
                      uint16_t *entry);

/* When set, capture columns east of the 256px view that match any live
 * view column are cleared instead of stored — kills VRAM-wrap / period
 * phantoms (e.g. a second door) in the right widescreen gutter. */
void WsShadowSetRejectEastEcho(int layer, bool reject);

// Supply a raw tilemap entry resolved from the game's CPU-side map for a
// world tile. This is useful when a game retains full room data in WRAM but
// streams only the native viewport to VRAM. It changes renderer-side state
// only. Never overwrites an entry that Frame/history/OnVramWrite captured
// from real VRAM; it MAY refresh a cell it seeded itself when a later call
// resolves a different value (the game's map was still streaming when the
// first guess was taken — without this, a clean-launch race freezes garbage
// into the margin until the native view sweeps it).
void WsShadowPrefillTile(int layer, uint32_t worldTileX, uint32_t worldTileY,
                         uint16_t entry);

/* Like PrefillTile but always writes (DMA-pad VRAM beats $7F guesses). */
void WsShadowForceTile(int layer, uint32_t worldTileX, uint32_t worldTileY,
                       uint16_t entry);

/* ForceTile yields to world cells the game itself wrote (via
 * WsShadowOnVramWrite) within the last `frames` frames (0 = off, max 250).
 * Required by games that draw moving objects INTO the BG tilemap
 * (platforms, elevators): widened object windows make the game draw them
 * in the margins, and an exact margin refill would erase them at the
 * native boundary on the very next frame. */
void WsShadowSetRespectGameWrites(int layer, int frames);

/* retainHistory layers only: force a west-of-view tile at a viewport-row Y
 * key (not world Y). Same ownership model as live capture: every present
 * overwrites. Games call this with strip memory west of the DMA base so the
 * left gutter tracks current source like the 4:3 strip / right headroom.
 * worldTileX must be < tx0. */
void WsShadowForceWestViewportTile(int layer, uint32_t worldTileX,
                                   uint32_t viewportRow, uint16_t entry);

/* Like ForceWestViewportTile but only fills missing cells. Use when the ROM
 * strip base barely moves with the camera — Force every present would drag
 * the same west decoration through world space (sticky left chains). */
void WsShadowPrefillWestViewportTile(int layer, uint32_t worldTileX,
                                     uint32_t viewportRow, uint16_t entry);

/* Drop a world-keyed entry (e.g. reject stale DMA-pad echo columns). */
void WsShadowInvalidateTile(int layer, uint32_t worldTileX,
                            uint32_t worldTileY);

/* After WsShadowFrame: fill still-missing margin columns by repeating the
 * nearest captured viewport-edge column. Used when the game only streams a
 * 256px strip and no CPU-side map buffer is available to prefill from.
 * marginPixels is the per-side widescreen budget (e.g. g_ws_extra). */
void WsShadowExtendEdges(int layer, int marginPixels);

/* Like ExtendEdges, but searches inward for the nearest non-zero tile and
 * fills missing/zero margin cells (and zero overhang) so layers continue
 * into the gutter under transparent holes. */
void WsShadowExtendSolidEdges(int layer, int marginPixels);

/* BG1 seam only: copy the last captured view column into the first missing
 * column past the view (at most one tile each side). No full-gutter smear. */
void WsShadowContinueSeam(int layer);

// Capture the known-good native viewport for later margin use.
struct Ppu;
void WsShadowFrame(const struct Ppu *ppu);

// Feed a VRAM word write (post-merge value) from the emulation's write
// paths. Writes landing inside a registered wide layer's tilemap are
// captured into the world-keyed history, bound to the world chunk the
// upload was staged for (half parity + travel direction). No-op for
// inactive layers/addresses.
void WsShadowOnVramWrite(uint16_t wordAdr, uint16_t value);

// mapWordAdr = the VRAM word address the renderer fetched realTile from
// (used by fold mode to recover the exact map row/column, independent of
// scroll bias and window splits). hScroll = the layer's live per-line
// scroll: parallax strips change it mid-frame, so fold anchoring must
// use the value the renderer used for THIS line, never a frame sample.
uint16_t WsShadowTile(int layer, int screenX, uint32_t wrappedY,
                      uint16_t hScroll, uint16_t mapWordAdr,
                      uint16_t realTile);
bool WsShadowLayerActive(int layer);

/* Latched world/scroll origins for margin pixel-phase (must match tile keys). */
uint32_t WsShadowWorldX(int layer);
uint32_t WsShadowWorldY(int layer);
/* Presentation Y for a margin screenX (west may use a frozen follow origin). */
uint32_t WsShadowPresentWorldY(int layer, int screenX);
uint32_t WsShadowScrollX(int layer);
uint32_t WsShadowScrollY(int layer);

/* Margin audit (opt-in): judge the margins against the game's own picture.
 * Hardware has no margins, so nothing else can say whether a margin tile was
 * right. But when the camera moves, a world cell that was in a margin later
 * scrolls into the native view, where the game draws it itself. The audit
 * logs every tilemap entry it supplies to a margin (layer, world tile,
 * entry, source) and, when that world tile is later drawn natively, compares
 * the logged entry with the game's own VRAM entry there. A mismatch is a
 * margin that showed something the game never drew at that place: a wrong
 * or stale tile, another layer or room, the wrapped far side of the map.
 * Tilemap entries, not pixels: sprites, CHR animation, fades and colour math
 * cannot cause a mismatch.
 *
 * Rules, so a mismatch means something:
 *  - Only margin tiles the engine resolved are logged (provider Exact,
 *    history, periodic fold, blank tile, raw map wrap). A provider's
 *    Override and MarginOverride results are deliberate substitutions and
 *    are never judged: return those for cells a title fills on purpose.
 *  - A native observation counts only well inside the view (8 px in from
 *    either edge), where a column upload cannot be in flight, and only
 *    once the game has shown the same entry there on two consecutive
 *    frames (a cell mid-stream can hold a stale tile for a frame). A cell
 *    seen natively on one frame only is never judged.
 *  - Prediction and observation must lie in one unbroken run of widened
 *    frames of that layer (a frame without WsShadowFrame for it, or with
 *    the layer inactive, or mosaic larger than 1 on that layer at
 *    WsShadowFrame, ends the run), on different frames, at most the
 *    window apart. Each prediction is judged once.
 *  - retainHistory and VRAM-filter layers are not audited (no world key).
 *  - Detached lines (PpuDrawDetachedLine) are not told apart: audit with
 *    titles' detached extra rows (e.g. a zoomed-out view) turned off.
 *
 * SNESRECOMP_WS_AUDIT=1 turns it on (read at the first WsShadowFrame);
 * SNESRECOMP_WS_AUDIT_WINDOW=<frames> (default 120) bounds the age;
 * SNESRECOMP_WS_AUDIT_LOG=<n> (default 200) caps the per-mismatch lines
 * ("[ws_audit] mismatch ..." on stderr). A summary per layer is printed at
 * exit. Presentation-only: never changes a drawn pixel. */
typedef enum WsShadowAuditSource {
  kWsAuditExact, kWsAuditHistory, kWsAuditFold, kWsAuditBlank,
  kWsAuditRaw, kWsAuditSources
} WsShadowAuditSource;
typedef struct WsShadowAuditStat {
  uint64_t predictions;  /* margin tiles logged */
  uint64_t checks;       /* predictions later seen natively and judged */
  uint64_t mismatches;
  uint64_t checksBySource[kWsAuditSources];
  uint64_t mismatchesBySource[kWsAuditSources];
} WsShadowAuditStat;
/* For hosts and tests: on/off and window without the environment.
 * window <= 0 keeps the current window. Clears the log and the stats. */
void WsShadowAuditEnable(bool on, int window);
void WsShadowGetAuditStats(int layer, WsShadowAuditStat *out);
/* End the current run of every layer now: nothing seen later is judged
 * against predictions made before. Call on a room or map change, where
 * world keys are reused by a different place. */
void WsShadowAuditBreak(void);
/* Judge native cells only on screen lines [first, end) of the layer (line =
 * the wrapped line through the frame's WsShadowSetScroll Y); end 0 = all.
 * For rows the game leaves unstreamed under a HUD or window. Margin
 * predictions are still logged on every line. Sticky; cleared by
 * WsShadowAuditEnable, not by WsShadowReset. */
void WsShadowAuditSetJudgedRows(int layer, int first, int end);

#endif
