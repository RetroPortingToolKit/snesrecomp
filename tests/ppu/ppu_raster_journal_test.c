/* ROM-free test of the raster journal (ppu.c): field cut by the beam, every
 * display register journaled, render restores the completed field and
 * RenderEnd puts back what the guest wrote since. Modelled on Doom's frame:
 * vblank write, a split at line 22, a split at 199, and a CPU half that runs
 * past V=225 into the next field. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "snes/ppu.h"
#include "snes/snes.h"

Snes *g_snes;
int snes_frame_counter;
unsigned char g_snesrecomp_last_hdmaen;
uint16_t WsShadowTile(int layer, int x, uint32_t y, uint16_t scroll,
                      uint16_t address, uint16_t tile) {
  (void)layer; (void)x; (void)y; (void)scroll; (void)address; return tile;
}
bool WsShadowLayerActive(int layer) { (void)layer; return false; }
bool WsShadowWorldPixel(int layer, int screen_x, uint32_t y, uint16_t scroll,
                        int32_t *world_x, int32_t *world_y) {
  (void)layer; (void)screen_x; (void)y; (void)scroll;
  (void)world_x; (void)world_y;
  return false;
}
uint32_t WsShadowWorldX(int layer) { (void)layer; return 0; }
uint32_t WsShadowPresentWorldY(int layer, int x) { (void)layer; (void)x; return 0; }
uint32_t WsShadowScrollY(int layer) { (void)layer; return 0; }
static unsigned shadow_writes;
void WsShadowOnVramWrite(uint16_t address, uint16_t value) { (void)address; (void)value; ++shadow_writes; }

#define CHECK(test) do { if (!(test)) { \
  fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #test); exit(1); \
} } while (0)

static Snes s_snes;
static Ppu p;
/* A stream, as the snapshot writers are: any number of transfers in order. */
typedef struct { SaveLoadInfo base; uint8_t *bytes; size_t length, position; bool save; } JournalStream;
static void journal_transfer(SaveLoadInfo *base, void *data, size_t size) {
  JournalStream *stream=(JournalStream *)base;
  CHECK(size<=stream->length-stream->position);
  if(size>stream->length-stream->position)return;
  if(stream->save)memcpy(stream->bytes+stream->position,data,size);
  else memcpy(data,stream->bytes+stream->position,size);
  stream->position+=size;
}
/* A stream that moves no bytes, like a counting pass. */
static void journal_skip(SaveLoadInfo *base, void *data, size_t size) {
  (void)base; (void)data; (void)size;
}

static void write_at(uint16_t line, uint8_t reg, uint8_t val) {
  s_snes.vPos = line;
  ppu_write(&p, reg, val);
}

/* The exact beam at an access, while Snes::vPos (the last synchronization)
 * is still behind it. */
extern bool (*g_ppu_beam_hook)(uint16_t adr, uint16_t *h_clock, uint16_t *v);
static uint16_t beam_h, beam_v;
static bool beam_now(uint16_t adr, uint16_t *h, uint16_t *v) {
  (void)adr; *h = beam_h; *v = beam_v; return true;
}
static void write_beam(uint16_t held, uint16_t v, uint16_t h, uint8_t reg, uint8_t val) {
  beam_v = v; beam_h = h;
  write_at(held, reg, val);
}

/* An HBlank DMA blanks the screen, uploads and turns it back on just before
 * the next line's picture starts: that line must be drawn, with the upload.
 * A write once the picture has started shows from the line after. */
static void test_writes_before_the_line_starts(void) {
  ppu_reset(&p);
  s_snes.ppuBeamState = true;
  g_ppu_beam_hook = beam_now;
  beam_v = 225; beam_h = 0;
  write_at(225, 0x00, 0x0F);
  ppu_rasterReset();
  ppu_rasterBegin(&p);
  write_beam(50, 50, 1100, 0x00, 0x80);
  write_beam(50, 51, 40, 0x26, 0x31);
  write_beam(51, 51, 84, 0x00, 0x0F);
  write_beam(60, 60, 88, 0x00, 0x03);   /* the picture has started */
  write_beam(70, 71, 400, 0x00, 0x05);  /* held line behind the beam */
  write_beam(80, 90, 400, 0x2D, 0x02);
  g_ppu_wlog_src = kPpuWlogHdma;        /* the CPU's clock is lines ahead */
  write_beam(80, 90, 400, 0x27, 0x66);
  g_ppu_wlog_src = 0;
  write_beam(224, 225, 30, 0x00, 0x8A); /* next field, not cut off yet */
  s_snes.vPos = 225;
  ppu_rasterFieldBoundary();
  ppu_rasterRenderBegin(&p);
  ppu_rasterApplyLine(&p, 49);
  CHECK(p.inidisp == 0x0F);
  ppu_rasterApplyLine(&p, 50);          /* what line 51 is drawn with */
  CHECK(p.inidisp == 0x0F && p.window1left == 0x31);
  ppu_rasterApplyLine(&p, 59);
  CHECK(p.inidisp == 0x0F);
  ppu_rasterApplyLine(&p, 60);
  CHECK(p.inidisp == 0x03);
  ppu_rasterApplyLine(&p, 70);
  CHECK(p.inidisp == 0x03);
  ppu_rasterApplyLine(&p, 71);
  CHECK(p.inidisp == 0x05);
  CHECK(p.window1right != 0x66);
  ppu_rasterApplyLine(&p, 80);
  CHECK(p.window1right == 0x66 && p.screenEnabled[1] == 0);
  ppu_rasterApplyLine(&p, 90);
  CHECK(p.screenEnabled[1] == 0x02);
  ppu_rasterApplyLine(&p, 223);         /* the last line drawn */
  CHECK(p.inidisp == 0x05);
  ppu_rasterRenderEnd(&p);
  s_snes.vPos = 225;
  ppu_rasterFieldBoundary();
  ppu_rasterRenderBegin(&p);
  CHECK(p.inidisp == 0x8A);             /* the next picture starts with it */
  ppu_rasterRenderEnd(&p);
  ppu_rasterReset();
  g_ppu_beam_hook = NULL;
  s_snes.ppuBeamState = false;
  ppu_reset(&p);
}

int main(void) {
  memset(&s_snes, 0, sizeof(s_snes));
  memset(&p, 0, sizeof(p));
  ppu_reset(&p);
  g_snes = &s_snes;
  s_snes.ppu = &p;

  test_writes_before_the_line_starts();

  /* Resume a half-written colour and a VRAM upload at their saved ports. */
  p.vramPointer=0x123;p.vramReadBuffer=0x4567;p.vramIncrement=32;
  p.vramIncrementOnHigh=true;p.cgramPointer=7;
  ppu_write(&p,0x22,0x34);
  p.scrollPrev=0x56;p.scrollPrev2=0x78;p.m7prev=0x9a;
  p.hCount=123;p.vCount=234;p.hCountSecond=true;p.countersLatched=true;
  PpuRollbackResidue ports;
  ppu_rb_residue_get(&p,&ports);
  p.vramPointer=0x7000;p.vramIncrement=1;p.cgramPointer=9;
  p.cgramSecondWrite=false;p.vramIncrementOnHigh=false;p.scrollPrev=0;
  ppu_rb_residue_set(&p,&ports);
  ppu_write(&p,0x22,0x12);CHECK(p.cgram[7]==0x1234 && p.cgramPointer==8);
  ppu_write(&p,0x18,0x57);ppu_write(&p,0x19,0xa5);
  CHECK(p.vram[0x123]==0xa557 && p.vramPointer==0x143);
  CHECK(p.vramReadBuffer==0x4567 && p.scrollPrev==0x56 && p.scrollPrev2==0x78 && p.m7prev==0x9a);
  CHECK(p.hCount==123 && p.vCount==234 && p.hCountSecond && p.countersLatched);
  ppu_reset(&p);

  /* $2105 bits 4-7 are the per-background 16x16 tile-size bits: stored and
   * readable through PPU_bigTiles, not treated as an invalid write. */
  {
    Ppu *ppu = &p;
    ppu_write(ppu,0x05,0x11);
    CHECK(ppu->bgmode==0x11 && PPU_bigTiles(ppu,0) && !PPU_bigTiles(ppu,1));
    ppu_write(ppu,0x05,0x01);
    CHECK(ppu->bgmode==0x01 && !PPU_bigTiles(ppu,0));
  }
  ppu_reset(&p);

  /* Unarmed: writes are not journaled and a render leaves state alone. */
  write_at(100, 0x26, 0x33);
  ppu_rasterRenderBegin(&p);
  ppu_rasterApplyLine(&p, 223);
  ppu_rasterRenderEnd(&p);
  CHECK(p.window1left == 0x33);

  /* Field A starts here (the host arms at its frame start, beam at V=225). */
  write_at(225, 0x00, 0x80);
  write_at(225, 0x26, 0xFF);
  ppu_rasterBegin(&p);
  write_at(230, 0x00, 0x0F);        /* vblank: before line 0 of field A */
  write_at(22, 0x26, 0x14);         /* top split: window, not on the old list */
  write_at(22, 0x27, 0xEB);
  write_at(199, 0x00, 0x80);        /* bottom split */
  write_at(199, 0x26, 0xFF);
  write_at(150, 0x18, 0x55);        /* VMDATA: an upload, never replayed */
  /* The bottom split's DMA carries the CPU across V=225 ... */
  s_snes.vPos = 225;
  ppu_rasterFieldBoundary();
  /* ... and what it writes after that belongs to field B. */
  write_at(10, 0x26, 0x20);
  write_at(12, 0x02, 0x40);         /* OAMADDL moves the guest's OAM port */
  p.oamAdr = 0x41;                  /* ... which a following $2104 advanced */
  size_t state_size=ppu_rasterStateSize();
  uint8_t *saved=malloc(state_size); CHECK(saved!=NULL);
  JournalStream state={{&journal_transfer,NULL},saved,state_size,0,true};
  CHECK(ppu_rasterStateSave(&state.base));
  CHECK(state.position==state_size);
  CHECK(ppu_rasterStateValid(saved,state_size));
  for(size_t n=0;n<state_size;++n)CHECK(!ppu_rasterStateValid(saved,n));

  /* Render field A. */
  ppu_rasterRenderBegin(&p);
  CHECK(p.inidisp == 0x80 && p.window1left == 0xFF);   /* field A's start */
  ppu_rasterApplyLine(&p, 0);
  CHECK(p.inidisp == 0x0F && p.window1left == 0xFF);   /* vblank write */
  ppu_rasterApplyLine(&p, 21);
  CHECK(p.window1left == 0xFF);
  ppu_rasterApplyLine(&p, 22);
  CHECK(p.window1left == 0x14 && p.window1right == 0xEB);
  ppu_rasterApplyLine(&p, 198);
  CHECK(p.inidisp == 0x0F);
  ppu_rasterApplyLine(&p, 199);
  CHECK(p.inidisp == 0x80 && p.window1left == 0xFF);
  ppu_rasterApplyLine(&p, 224);
  /* Field B's writes are not part of field A's picture. */
  CHECK(p.window1left == 0xFF);
  ppu_rasterRenderEnd(&p);
  /* The guest resumes with the register file it last wrote ... */
  CHECK(p.window1left == 0x20 && p.oamaddl == 0x40);
  /* ... and its OAM port where its own writes left it. */
  CHECK(p.oamAdr == 0x41);

  /* Writes made during a render (replay, render-walk HDMA) are not new
   * history: field B must hold only its two entries, so rendering it after
   * the next boundary starts from field B's baseline. */
  s_snes.vPos = 225;
  ppu_rasterFieldBoundary();
  ppu_rasterRenderBegin(&p);
  CHECK(p.window1left == 0xFF);      /* field B started at field A's end */
  ppu_rasterApplyLine(&p, 10);
  CHECK(p.window1left == 0x20);
  ppu_rasterRenderEnd(&p);

  /* A machine reset disarms. */
  ppu_rasterReset();
  write_at(50, 0x26, 0x77);
  ppu_rasterRenderBegin(&p);
  CHECK(p.window1left == 0x77);
  ppu_rasterRenderEnd(&p);

  /* A different scene must not supply the loaded scene's register waveform.
   * Restore both the completed field A and the recording field B. */
  state.save=false; state.position=0; CHECK(ppu_rasterStateLoad(&state.base));
  /* Saving the loaded journal writes the same bytes, unused capacity
   * included: the state is a pure function of the journal. */
  {
    uint8_t *again=malloc(state_size); CHECK(again!=NULL);
    JournalStream resave={{&journal_transfer,NULL},again,state_size,0,true};
    CHECK(ppu_rasterStateSave(&resave.base));
    CHECK(resave.position==state_size && !memcmp(again,saved,state_size));
    free(again);
  }
  /* A stream that fills nothing does not load whatever the last load left. */
  {
    SaveLoadInfo skip={&journal_skip,NULL};
    CHECK(!ppu_rasterStateLoad(&skip));
  }
  ppu_rasterRenderBegin(&p);
  CHECK(p.inidisp==0x80 && p.window1left==0xFF);
  ppu_rasterApplyLine(&p,22);
  CHECK(p.inidisp==0x0F && p.window1left==0x14 && p.window1right==0xEB);
  ppu_rasterApplyLine(&p,199);
  CHECK(p.inidisp==0x80 && p.window1left==0xFF);
  ppu_rasterRenderEnd(&p);
  CHECK(p.window1left==0x20);
  saved[0]^=1; state.position=0; CHECK(!ppu_rasterStateLoad(&state.base));
  ppu_rasterRenderBegin(&p);ppu_rasterApplyLine(&p,22);
  CHECK(p.window1left==0x14);ppu_rasterRenderEnd(&p);
  free(saved);

  printf("ppu_raster_journal_test: ok\n");
  return 0;
}
