# Widescreen pattern parity — engine doctrine

Mega Man X 1 (`MegamanXRecomp`) was the original surveyed, shipping 16:9
reference for this engine family. The same patterns have since been applied to
the X2 and X3 implementations. Getting X1 right took a long tail of small
corrections, and **every one of them is a pattern, not an address.** A new port
that reimplements widescreen from scratch will rediscover the same bugs in the
same order.

This document is the transferable part. Each entry is a defect X1 actually hit,
the invariant that prevents it, and how to check you have it. Treat it as a
checklist a port must satisfy — not as background reading.

`MegamanX2Recomp/docs/WIDESCREEN.md` and
`MegamanX3Recomp/docs/WIDESCREEN.md` hold the per-title measurements, release
gates, and relocated addresses; both point back here.

---

## Why per-game reimplementation is the wrong shape

X1's hooks live in `MegamanXRecomp/src/mmx_rtl.c` and are injected into the
*generated* C by `MegamanXRecomp/tools/apply_overrides.py`, which pattern-matches
emitted code and rewrites a value or flag in place:

```
/*WS-CULL*/  { cpu->_flag_C = MmxWsCullVerdictX((uint16)(_v12)); }
/*WS-OAM*/   { _v7 = MmxWsOamRightLimit(_v7); }
```

The *mechanism* is game-agnostic. Only the anchors are per-title. So the target
shape is a shared, profile-driven hook layer in the runner — a `WsGameProfile`
supplying gate, window bases, anchor slack, OAM limits, HUD slots and stage bias —
with X1 migrated onto it to prove parity, exactly as parallax was generalized out
of ActRaiser into `runner/src/parallax.c` + `ParallaxProfile`.

Until that extraction happens, a port must at least reproduce every invariant
below by hand, and say in its own doc which ones it has verified.

---

## The invariants

### P1. Scroll phase comes from the PPU, never from a WRAM camera mirror

**Defect:** margins reconstructed from the game's WRAM camera mirror are off by
one against the PPU's actual per-line scroll, producing the "pillar cut in half"
artefact at the margin seam.

**Invariant:** use `g_ppu->hScroll[]` / `vScroll[]` for pixel phase. A WRAM mirror
may be used to recover the *high* bits a wrapped PPU scroll has lost, but never
the phase.

**Check:** `get_ppu_state` scroll vs the WRAM mirror while scrolling; they will
disagree by one for a frame around each update.

### P2. Margin columns must be populated before they are displayed

**Defect:** first-visit margins show stale history or a wrapped copy of the
tilemap, because the game only streams a column when it reaches the native edge.

**Invariant:** seed off-native columns from the game's own retained level data
(`WsShadowPrefillTile`) without advancing the guest's camera, DMA queue, or
rolling-map bookkeeping. Read-only with respect to simulation.

**Check:** enter a room moving left and right; the outermost margin column must be
correct on the first frame it is visible.

### P2b. Bounded arenas reflect about the authored world edge, not the viewport edge

**Defect:** a single-screen arena (a fighter's stage) has a tilemap that is
authored only over a fixed pixel span, with tile 0 either side, and a camera
clamped so the native 256 view never leaves that span. Widening the view then
has two distinct regimes, and the existing policies each get one of them wrong:

- `PpuSetWidescreenLayerMirror`/`RepeatBand` fold the rendered scanline at
  screen x=0/255, so **mid-scroll** they discard the genuine authored art that
  the margins are now showing and replace it with a fold of the centre.
- Natural rendering is right mid-scroll but **at the camera clamps** runs the
  margins straight off the end of the authored span into tile 0 (or, on a
  smaller map, into a wrapped copy of the opposite side).

**Invariant:** reflect in *tilemap* space about the authored world's own edges,
not in screen space about the viewport's. Per pixel, with `x` = this line's
hScroll + screen x (map pixels, before the map's wrap): `x < left` samples
`2*left-1-x`, `x >= right` samples `2*right-1-x`, everything else renders
naturally. Columns the tilemap really authors — margin columns included —
survive untouched, and synthesis happens only where content ran out.
`PpuSetWidescreenLayerWorldMirrorBand(ppu, layer, y0, y1, left, right)`.

The band is per-layer and per-scanline because a raster-split status bar
re-points hScroll for its own lines, where a world bound is meaningless; every
other per-line policy (clamp band, layer mask, mirror/repeat/stretch, BG3
widen) therefore wins over this one, so a status band is excluded simply by
clamping it.

**Which way the margins move.** A world band's margins move with the picture. The
viewport mirror (`PpuSetWidescreenLayerMirror`) turns the picture round at the
screen edge, so its margins move against it: use that one only for a layer that
does not scroll. Correcting its direction in screen space instead tears a seam at
the edge that grows with the scroll. A layer that really scrolls round its own
map needs no band at all, since the map's wrap is already right.

**Case:** GWED (`GundamWingEndlessDuelSNESRecomp`). BG1 is a 64x64 map authored
only in map px [64,448); the camera X clamp is [64,192], so the native 256 view
spans exactly [64,448) at the walls and the 43px margins are the only thing
that can leave the world. Lines 22-72 are a raster-split HUD band pinned to
hScroll 0 / vScroll 440 and are clamped instead. BG2 is a 256px skyline with
hScroll pinned to 0, where the map's own wrap already is the right answer.

**Check:** at both camera clamps the outermost margin column must be non-blank
and must equal the reflected source column; mid-scroll the margin must equal
what the tilemap authors there (i.e. must be byte-identical to the natural
render), which is the assertion that catches a viewport-space fold.

Reflection also copies dynamic changes. If an arena can destroy its interior
floor, use `PpuSetWidescreenLayerWorldRepeatBand` to repeat a short undamaged
strip at each world edge instead. All authored room columns, including real
offscreen damage, and every native column remain unchanged. This keeps a
floor pit or entrance from being duplicated outside the room. Width0 disables
the band; larger widths are bounded by the authored span. As with reflection,
the source strip must be in the rendered line.

For bounded travel rooms, obtain the outer canvas bounds from the loaded
layout, retaining transparent cells inside that span. Split the policy when
the visible frame crosses source rows with different bounds. Layer4 of
`PpuSetWidescreenLayerWorldClipBand[Slot]` clips guest OAM outside the same
room using the reference BG's actual per-line scroll. Native256 pixels,
configured HUD slots and authentic OBJ quotas remain intact; host extra
objects are independent. Use this with wall-edge continuation so projectiles
cannot appear beyond a closed room. The policy expires each frame.

Finite object canvases need a different source rule from scenery. X3's Maoh
paints its BG2 body over a reused circular map: neighboring map entries still
contain old level tiles. A complete map is not necessarily a complete authored
canvas. `WsShadowUseFilteredVram(layer, ppu, filter, context)`, registered after
`WsShadowFrame`, lets a title retain the renderer's current object entries and
omit known unrelated entries in the margins. It reads the exact live tile and
map address, bypasses terrain history, and leaves native and edge-straddling
chunks untouched. Registration expires next frame. Combine it with a world
clip if wrapping the map could repeat the object; supply skyline and terrain
from their own layers. Qualify the character range from the actual game data,
including moving/destroyed pieces, rather than guessing from a screenshot.

### P2c. A continuous status bar anchors its rigid groups and stretches only elastic material

**Defect:** `PpuSetWidescreenLayerAnchorBand` moves a raster status bar's left
and right groups out to the widened viewport edges and keeps its middle
centered. That is the right *placement*, and it is only half an answer whenever
the bar is **one continuous graphic** with no transparent column to hide the
seam: anchoring then opens an `extra`-px transparent gap on each side of the
centre group, through which lower layers and the backdrop show. The two
existing ways out are both wrong here. `PpuSetWidescreenLayerStretchBand`
closes the gap but scales the *whole* line, so every glyph on it -- names,
digits, labels -- is resampled. `PpuSetWidescreenLayerClampBand` avoids both
problems by giving up: the bar stays native-centered inside a 16:9 frame, with
the widened world visible past both of its ends.

**Invariant:** decide per *column group*, not per line. Measure which source
spans are **rigid** (they carry glyphs, markers, or any shape whose proportions
read as intentional) and which are **elastic** -- a run of columns identical to
one another (plain chrome), or a gauge's interior. Then map the native 256
columns onto `[-extraLeft, 256+extraRight)` piecewise: rigid segments copy 1:1
at a shifted destination, elastic segments resample. Rigid segments are then
byte-exact wherever they land, which is the property that keeps glyphs
pixel-perfect while they move, and elastic segments absorb the whole margin.

`PpuSetWidescreenLayerElasticBand(ppu, layer, y0, y1, segs, nseg)` takes the
explicit segment list `{srcX0, srcX1, dstX0, dstX1}` (ascending and
non-overlapping in destination space, or the band is rejected outright).
`PpuSetWidescreenLayerElasticSplitBandSlot(ppu, slot, layer, y0, y1, lx0, lx1,
rx0, rx1)` builds the symmetric five-segment layout from the two elastic runs
alone, and with both runs empty installs an identity band -- i.e. a clamp --
which is how a transitional scanline is expressed in the same vocabulary.

Two properties do the work and both are asserted:

- **the resample is centre-nearest**, `sx = srcX0 + ((2*o+1)*sw)/(2*dw)`. It is
  exactly 1:1 when `sw == dw`, so a rigid segment needs no special case; it is
  symmetric under reflection, so a **mirror-image pair of gauges stretches to
  the same length**, which `floor(o*sw/dw)` does not (measured: 111 of 113 fill
  levels came out 1px asymmetric with the floor form, 1 of 113 with the centre
  form);
- **fill fraction is preserved**: `k` filled of `n` source columns become
  `round(k*dw/n)` of `dw` destination columns within a pixel, so a full gauge
  stays full, an empty one stays empty, and 37% stays 37%. This is what makes
  stretching a *gauge* legitimate at all -- the bar is longer, and it still
  reads the same health.

Implemented at the merge step of the Mode-1 policy dispatchers, so it covers
the 4bpp, 2bpp, big-tile and mosaic paths at once, and only source columns
`[0,256)` -- the picture the game actually authored -- are ever sampled. It
shares the world band's precedence rule (clamp band, layer mask,
mirror/repeat/stretch and the BG3-widen gate all win over it) and beats the
world band where the two overlap, since it is the more specific statement about
that scanline.

**Case:** GWED (`GundamWingEndlessDuelSNESRecomp`). The fight HUD is BG1 map
rows 58-63 on scanlines 24-71, mirror-symmetric about px 128, with **no fully
transparent column anywhere in px 1..254** -- so anchoring alone would have
opened two 43px holes. Four bands, one per distinct tile-row layout, each with
its elastic runs measured as spans whose columns are identical in all three HUD
scenes: row 58 (name plates + the `TIME` label) stretches the plain chrome at
px [88,112) / [144,168); row 59 stretches the health bar interior [8,120) /
[136,248); row 60 the boost bar [24,120) / [136,232); rows 61-63 a SINGLE
column of chrome, px [62,63) / [193,194). Line 72 gets an identity band because
its hScroll is the arena camera, not the HUD's pinned 0, and lines 22-23 keep a
plain clamp.

That single column is the sub-lesson worth carrying to the next title:
**"identical in every scene recon captured" is not the same as "identical in
every state the game can draw."** Recon measured px 62-67 as six identical
columns in all three HUD scenes, and stretching those six 6 -> 49 px came out
as six 8-9 px steps as soon as a multi-hit combo replaced the energy box with a
wider readout whose right cap, charge arrow and shoulder land exactly there. A
one-column elastic run can only ever be REPEATED, so it is flat in *every*
state -- plain plate normally, the readout box's own interior during a combo.
Prefer the widest run that is flat in every state you can enumerate, and fall
back to one column rather than to a wider run that is only usually flat.
Corollary: measure the runs on the layer **in isolation**
(`SNESRECOMP_LAYER_MASK`), never on the composite, where the bar's transparent
pixels show whatever is behind them and vary per column and per frame.

**Check:** rigid segments byte-exact against the unpolicied render at their
shifted destination; the centre group byte-identical to it; no destination
column left unpainted; a uniform source run stretching to a uniform
destination run; and the gauge sweep -- every `k` from 0 to `n`, both gauges,
within 1px of `round(k*dw/n)` of each other and of the ideal.
`tests/ppu/ppu_elastic_band_test.c`.

### P2d. A view can slide inside room bounds without moving the guest camera

`PpuSetWidescreenViewAnchor` and `PpuSetExtraSideSpace` let a consumer
allocate its total horizontal expansion to the open side of a room. The
physical frame origin follows the live margins. Native background and OBJ
coordinates stay unchanged; HUD groups keep their screen positions. Clear
padding when a room cannot fill the requested span. The policy resets each
frame and stays outside guest save-state spans.

This mechanism reuses the accepted, parked X1 experiment `c3dc50a` with its
physical-centre HUD correction. The parked X1 worktrees remain untouched.
Consumers must validate their own camera bounds, streaming and spawn envelope;
this engine change does not enable anchoring for any title automatically.
`ppu_view_anchor_test` checks actual image placement, both edges, narrow rooms,
HUD, native/default-off output, reset and storage boundaries. Priority buffers
reserve the entire maximum expansion on either side: `kPpuMaxFrameExtra` caps
the symmetric output budget at 272 and `kPpuLineBorder` is the signed-column
storage origin. The old `kPpuExtraLeftRight` name remains an origin alias so
existing line enhancers keep indexing the same native columns. Presented
frames remain capped at 800 pixels. The 684/800 tests use independent 256px
renders as their oracle, including both extremes and physical HUD placement.
Ordinary 9-bit OBJ coordinates still require title-owned positioning/hints;
larger background buffers alone do not establish ultra-wide sprite coverage.

### P2e. A finite still picture continues from its own tiles

A battle ground or title picture can be exactly 32 tiles wide, with nothing
past it in VRAM or the ROM. It does not repeat (P3 has no period to find) and a
mirror folds every slanted wall into a V (P2b suits a flat floor only).

`WsPictureExtendLayer` (`snes/ws_picture_extend.h`) makes tilemap entries for
both sides. Every side cell copies the picture cell a constant step nearer the
middle. Cells with one step join as the art itself does, so a wall that falls 2
tiles every 4 keeps its slope; the solver chooses steps per region so the joins
between regions show least. The entries go through the ordinary renderer, so
palette cycling, fades and flashes reach the sides too.

1. When the picture is up and its colours are loaded, compare
   `WsPictureLayerKey` with the last one; extend again only when it changed.
2. Register a `WsShadowSetWorldProvider` that answers side columns from
   `WsPictureExtensionEntry` with `kWsShadowOverride`, and pass
   `nativeOverrides = true`. A screen shake moves the picture a few pixels, and
   the tile across the native edge is then a side tile; with
   `kWsShadowMarginOverride` it is read from VRAM and leaves an 8-pixel gap.
3. Check `score[0]` (left) and `score[1]` (right). Keep the plain border on a
   side that scores badly; `PpuSetExtraSideSpace` takes each side separately.
4. Accept the picture on the main or the sub screen when testing whether it is
   up: a spell can move it to the sub screen for colour maths.
5. When an effect turns the picture off for a few frames (lightning, a flash),
   keep the side space open with the layers clamped, so the backdrop colour
   fills the sides instead of the border flickering in.
6. Optional: `WsPictureExtensionSave` writes the sides as a text file of tile
   numbers, and `WsPictureExtensionTouchUp` lays an edited one back over the
   made sides. Fix the few bad pictures by hand and keep the rest automatic.
7. Optional: `WsPictureExtendLayerWith(..., &kWsPictureWide, ...)` solves with a
   second method, made for 32:9 (below). Look at both before choosing.
8. A picture that moves (animation frames stacked in one tilemap, or a map that
   scrolls) must keep one side through the fight: extend once, then match each
   map row to a solved row with the same entries instead of extending again.

Measured on Breath of Fire's 103 battle grounds (32x20 tiles): 9 tiles a side
(16:9) takes 5 ms on average and 9 ms at worst, once per battle; 22 tiles (32:9)
takes 10 and 23 ms. At 16:9, 9 of the 206 sides score above 8, and those are the
ones that look wrong: a pillar cut by the edge, a wall nothing in the picture
continues. Repeats show towards the outer edge at 32:9. A side made this way is
invented: it looks like the picture, but says nothing about what is there.
Sprites, windows and other layers still follow their own rules (P7 to P9).

**The wide method.** Three things differ. A slope that leaves the picture's
height goes on along the edge row, so the area behind a wall fills with wall
instead of stairs. A join may also rest on the touching pixels alone, and one
hard cut costs more than many soft ones. Colours are compared lifted
(value^0.6), because cuts in dark art show more than their numbers say. It
solves along rows as well as down columns. All of it came from the Breath of
Fire II port.

Compared by eye on Breath of Fire's 103 grounds and 56 of Breath of Fire II, it
looked better in most of those where the two methods differ most, at 16:9 and
at 28 tiles a side. A few got worse: a rim or a wall that stops where the first
method carried it on. It takes 11 ms on average and 30 at worst at 9 tiles a
side (6 and 13 with the first method), and 39 and 89 ms at 28 tiles (19 and
44), on a desktop PC, once per picture.

Its scores are counted differently. A wall filled from one repeated row can
score 20 and look right, so do not use the limit of 8 with it; look at the
pictures.

### P2f. Check the margin source against what is on screen, every frame

Inside the native 256 pixels VRAM holds the right answer, so a resolver can be
tested on every frame it is used. Two ports wrote this proof by hand, on 40
sampled cells; `WsGuard` (`snes/ws_guard.h`) is the shared one, on every whole
visible cell. Wrap the port's `WsShadowWorldProvider` in `WsGuardCheck` and
register `WsGuardProvide` in its place:

- When the source reads the wrong room, base or scroll, the check returns false
  on that same frame: keep that layer clamped instead of showing another room.
- Tiles the game writes straight into VRAM (an opened door, a lowered bridge)
  are remembered by world cell and served in the margins once they have been on
  screen, until the map's own answer for the cell changes.
- With `WsGuardConfig.offscreen_writes` on, so are tiles the game draws while
  their place is still in the margins: a bridge that extends before the player
  reaches it. On a map 512 pixels wide or more, a margin cell that held the
  map's own tile and then changes in place was drawn over; a streamer writing
  the next column there is told apart, because that tile is the map's own one
  map width away. Off by default: proved by the unit test, not yet in a game.
- **Name the lines that show the world** when a status bar covers some
  (`WsGuardConfig.first_line`, `end_line`). A game may keep other tiles in the map
  behind the bar; without the range they are learnt as part of the room. On Final
  Fantasy Mystic Quest that made 30,174 of 37.6 million side tiles wrong at places
  already seen, against 0 with lines 8-175 only.
- The memory also answers for cells the port's own source covers on purpose (an
  edge fill, a neighbouring room left out). Where a port does that, check the
  result in the game: two rooms there looked patchy.

Measured on Breath of Fire at 16:9: 69 saves, a 510-frame walk each, 6.0 million
side tiles compared with what the game itself drew in the same place. With the
port's own patch reader removed, wrong tiles at places the player had already
seen fell from 10,754 to 218 (656 with the port's reader and no guard; the rest
is animation a step out of phase). Tiles at places not seen yet stayed at 6,201:
the guard cannot know a bridge the player has never seen, so a port still needs
the game's own patch data for those. Cost: about 0.1 ms a layer per drawn frame.

### P2h. Keep the other rooms on the map sheet out of the margins

**Defect:** many games lay several rooms on one map with empty cells between them.
The console never shows two at once; a wider view does. The source is right about
every cell, so the check in P2f passes.

**Fix:** `WsRegion` (`snes/ws_region.h`) keeps the filled cells connected to what the
native picture shows. Call `WsRegionUpdate` once per drawn frame with the cells on
screen and a number that changes with the map; in the provider, answer a cell for
which `WsRegionHas` is false with the map's own empty cell. A cell can be a tile, a
metatile or a larger chunk. Two rooms that touch count as one: a game that packs
them wall to wall needs its own rule.

Measured on Breath of Fire at 32:9, 110 saves with a short walk: without a rule 43
of 880 pictures showed part of another room, in 12 saves. With `WsRegion` all 880
were the same as with the port's own hand-written rule. Cost: about 1 microsecond a
frame; working a full 512x512 map out again, about 2 ms, happens only when the room
changes or a filled cell comes on or goes off screen. Use large cells on a large map.

### P3. Periodic layers fold; world-anchored layers use history

**Defect:** treating a horizontally periodic layer (sky, repeating city glow) as
world-anchored history exposes stale content at the seam until it scrolls through.

**Invariant:** prove a per-row period from natively-displayed columns and fold
(`WsShadowSetPeriodicFold`); only use captured history for rows that are genuinely
world-anchored. Layer serving order: periodic fold, then world-keyed history, then
plain map wrap.

### P4. Presentation keys to the scroll actually rendered this frame

**Defect:** the game advances its WRAM shadow before the corresponding PPU write,
so keying margin history to the shadow makes margins alternate one frame early.

**Invariant:** key any presentation-only history to the values the PPU rendered
with, and unwrap them into a monotonic world coordinate yourself.

### P5. The HUD gate must be a real game-state discriminator

**Defect:** X1 gated partly on `$00C3`, an HDMAEN mirror. Any effect that
temporarily enabled extra HDMA channels (Spark Mandrill's light streaks) made the
HUD snap back to native placement mid-effect.

**Invariant:** gate on a byte that means "in live stage gameplay" and nothing
else. Verify it across every mode — menus, intro, boss intro, mode 7, pause.

**Check:** watch the candidate byte with `set_wram_watch` while moving through all
modes before trusting it.

### P6. A game-mode byte proves the mode, not liveness

**Defect:** in-stage cutscenes report the gameplay mode while the player pipeline
is idle, so a mode-only gate enables widescreen behavior during scripted scenes.

**Invariant:** where liveness matters, require an observable consequence, not a
mode byte alone.

### P7. Cull windows widen symmetrically, with the base window preserved

**Defect:** culling keyed to the native edge deletes objects still visible in the
margins.

**Invariant:** `carry = (v + m) >= (base + 2*m)`, keeping each routine's own base
window. Enemies and projectiles have *different* bases (X1: `0x40`/`0x180` and
`0x20`/`0x140`) — do not unify them.

### P8. The OAM emitter is a SECOND gate, and its compare is unsigned

**Defect — the most easily missed:** widening the metasprite X *reject limit* is
not enough. The reject is a single **unsigned** compare, so negative screen X
wraps high and always rejects; sprites still vanish at the native left edge no
matter how far the limit is widened.

**Invariant:** widen the limit **and** replace the compare:

```c
uint16 WsOamXReject(uint16 x_plus_16, uint16 widened_limit) {
  if (x_plus_16 < widened_limit) return 0;                   /* right window */
  if (m && x_plus_16 >= (uint16)(0u - (uint16)m)) return 0;   /* left margin  */
  return 1;
}
```

The PPU's 9-bit OAM X path already renders negative and 256+ coordinates.

Margin-only objects and slivers must not consume the native32-object and
34-sliver budgets. Account in the original screen coordinates before HUD
relocation, then render additional margin work in OAM order. Genuine native
overflow and the explicit NoSpriteLimits option retain their behavior; native
views also retain their early exit. Otherwise adding margin residency can
erase native sprite pixels and set guest-visible overflow flags. X3's busy
final corridor exposed this: three native OBJ pixels disappeared and both
overflow flags were raised solely because the wider margins were active.
The synthetic margin-quota cases fail on the old evaluator in both renderers;
the fixed evaluator matches a zero-extra replay of12 captured corridor inputs.

For anchored views wider than512 columns, nine bits cannot identify every
screen coordinate. X3 retains the full X computed by its original HG51B
microcode through `cx4_set_ram_write_observer`, then attaches it to the actual
OAM XY upload through `dma_set_oam_xy_notify_hook` and `PpuWsSetOamFullX`.
The PPU uses it only when explicitly enabled and its low nine bits still
match guest OAM. Ordinary XY writes invalidate it. Titles must serialize both
pending producer coordinates and uploaded coordinates in their state extension,
which also participates in rollback. This observes original execution; it does
not replace the sprite builder or change guest OAM, camera or sequence state.

Keep the viewport budget at least16 bits through the host-to-PPU call. A
272-column budget cast to eight bits became16 and collapsed800px output to288.
The built X3 regression checks actual684/800px images, not just buffer sizes.

**Check:** an enemy must remain drawn while straddling both margin edges, not just
the right one.

### P9. Spawn anchors need margin **+ one column** of slack

**Defect:** an anchor of exactly the margin lands spawns on the outermost
*visible* wide column — visible pop-in.

**Invariant:** `margin + 32`. Spawned objects still sit inside the widened cull
window's hysteresis on either side.

### P10. Widened spawning must not widen progression records

**Defect:** widening the spawn anchor for *everything* fires camera staging,
minibosses and stage controllers early, changing progression and RNG.

**Invariant:** dual pass. The widened pass admits **only ordinary enemy records**;
a second pass at the **unmodified 4:3 anchor** admits everything else. Per-record
flags make an already-created enemy a no-op in the native pass.

### P11. The native pass must be a balanced synthetic call

**Defect:** re-entering the record walk without preserving guest state corrupts
the stack.

**Invariant:** save/restore `CpuState` around `cpu_dispatch_call_pc`, and restore
the anchor bytes afterwards so the caller's remaining logic sees what it wrote.

### P12. Large objects need their activation distance widened

**Defect:** a big sprite's controller wakes only when its centre reaches the
widened edge, so its outer tiles pop in.

**Invariant:** widen the activation distance by `margin + 32` as well as the
spawn anchor.

### P13. Stage-trigger lead must not exceed the margin

**Defect:** firing tilemap/CHR staging too early swaps a section's shared OBJ
graphics before the old section has left the screen — garbled CHR.

**Invariant:** bias the trigger line *into the travel direction* by the margin
only, and keep the two direction conditions complementary at every instant so
there is no fire-loop. Bias only X-axis staging watchers; Y staging has no
vertical margin, and other trigger classes (camera locks) must fire natively.

### P14. Every widening gets its own kill-switch

**Invariant:** independent env gates (X1: `SNESRECOMP_WS_SPAWN`,
`SNESRECOMP_WS_STAGE`) so one misbehaving part can fall back to authentic 4:3
while the rest stays active. A single global toggle makes bisection impossible.

### P15. Renderer-side previews must stand down when real objects arrive

**Defect:** a margin preview that composites a static duplicate over a
now-genuinely-spawned enemy.

**Invariant:** a predicate like `WsRealSpawnActive()` that disables any
preview/prefill layer once real spawning populates the margins.

### P16. Simulation must be untouched, and 4:3 must stay bit-identical

**Invariant:** camera, collision, AI, RNG and save-state data unchanged. 16:9 is
presentation plus spawn/cull bounds.

**Check — this is the release gate:** capture frames with the enhancement OFF
before and after the work and diff them. Use the PPU frame-diff tooling; disable
widescreen and any sprite-limit removal for the comparison.

---

## Order of work

Doing these out of order wastes time, because a later step's symptoms mimic an
earlier step's bug:

1. **P16 gate first.** Establish the 4:3 baseline capture before touching anything.
2. **P5/P6** — find and prove the gameplay discriminator. Everything else keys off it.
3. **P1-P4** — background layers. Visible, self-checking, no simulation risk.
4. **P7 + P8** — cull and the OAM emitter together. Fixing cull alone looks broken
   because the emitter still clips.
5. **P9-P12** — spawning, with the dual pass from the start rather than retrofitted.
6. **P13** — staging bias last; it interacts with everything above.

## Status

| game | state |
|---|---|
| Mega Man X 1 | surveyed and shipping; source of every entry above |
| Mega Man X2 | HUD, exact BG margins, object windows, dynamic record frontier, and weather margins implemented as a default-disabled mod; broad stage playtest remains pending |
| Mega Man X3 | 342x224 rendering, HUD, exact BG margins, and widened activation/culling implemented; authentic 4:3 remains the default |
| others | use title-specific strategies until their reusable patterns are catalogued here |

A port claiming widescreen support should record which of P1-P16 it has verified,
and by what measurement.
