#ifndef SNESRECOMP_WS_PICTURE_EXTEND_H
#define SNESRECOMP_WS_PICTURE_EXTEND_H

#include <stdbool.h>
#include <stdint.h>

/* Side art for a finite, still picture (docs/WIDESCREEN_PATTERNS.md, P2e).
 *
 * A battle ground or title picture is often exactly 32 tiles wide: nothing in
 * VRAM or the ROM continues it, it does not repeat, and mirroring it folds
 * slanted walls into a V. This continues such a picture with its OWN tiles.
 * Every side cell copies the picture cell a constant step (dx, dy) nearer the
 * middle; cells that share a step join exactly as the art itself does, and the
 * solver picks steps, per region, so that the joins between regions show least.
 * A wall that drops 2 tiles every 4 keeps its slope.
 *
 * The result is tilemap entries, not pixels: palette cycling, fades, flashes
 * and tile animation carry on in the sides by themselves. Presentation only;
 * nothing here reads or writes guest state. The same input always gives the
 * same output. */

enum {
  kWsPictureMaxCols = 64,
  kWsPictureMaxRows = 32,
  kWsPictureMaxSide = 32,
};

/* The seam score of each side: how far its joins are from joins the picture
 * itself has, in 8-bit colour levels, across plus down. 0 is seamless. Most
 * grounds measure 0 to 5; from about 8 up something looks cut off, and a port
 * may prefer its plain border on that side. */
typedef struct WsPictureExtension {
  int cols, rows, side;                 /* side == 0: nothing here */
  float score[2];                       /* left, right */
  uint16_t left[kWsPictureMaxRows * kWsPictureMaxSide];   /* [row*side + col] */
  uint16_t right[kWsPictureMaxRows * kWsPictureMaxSide];
} WsPictureExtension;

/* entries: cols*rows tilemap entries. rgb: the same picture drawn, 3 bytes per
 * pixel, cols*8 wide and rows*8 high. False (and out->side = 0) for sizes out
 * of range or when out of memory. */
bool WsPictureExtend(const uint16_t *entries, const uint8_t *rgb, int cols,
                     int rows, int side, WsPictureExtension *out);

/* The same for a BG layer as the PPU holds it now: rows*cols 8x8 tiles from
 * tile (col0, row0) of the layer's tilemap. bpp is 2, 4 or 8. Uses the current
 * palette, so call it once the picture's colours are loaded; false when the
 * drawn picture is one flat colour (not loaded yet). */
struct Ppu;
bool WsPictureExtendLayer(const struct Ppu *ppu, int layer, int bpp, int col0,
                          int row0, int cols, int rows, int side,
                          WsPictureExtension *out);

/* A value that changes when the layer's picture does (its entries and the
 * tiles they name, not the palette). Compare it to know when to extend again. */
uint64_t WsPictureLayerKey(const struct Ppu *ppu, int layer, int bpp, int col0,
                           int row0, int cols, int rows);

/* The entry for picture column col, which may be -side..cols+side-1. False
 * inside the picture and beyond the sides. */
bool WsPictureExtensionEntry(const WsPictureExtension *ext, int col, int row,
                             uint16_t *entry);

/* Touch-up by hand. Save writes the sides as a text file of tile numbers (no
 * art, so it can be shared); edit any of them, or put "...." where the made
 * tile should stay. TouchUp lays such a file over an extension of the same
 * picture (key from WsPictureLayerKey) and clears its scores: a side a person
 * has looked at needs no gate. A file made at one width fits another; the
 * tiles nearest the picture line up. False, and ext as it was, when the file
 * is missing, damaged or for another picture. */
bool WsPictureExtensionSave(const WsPictureExtension *ext, uint64_t key,
                            const char *path);
bool WsPictureExtensionTouchUp(WsPictureExtension *ext, uint64_t key,
                               const char *path);

#endif
