/* See headless_tas.h. The test and comparison tools of headless runs that read or write the running machine: RAM and
 * state dumps at game frames, RAM loads, exit after a game frame and the beam trace window. Kept apart from
 * headless_capture.c, which needs nothing from the runtime. */
#include "headless_tas.h"

#include "headless_capture.h"
#include "../common_cpu_infra.h"
#include "../cpu_trace.h"
#include "../snes/cart.h"
#include "../snes/sa1.h"
#include "../snes/apu.h"
#include "../snes/ppu.h"

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* SNESRECOMP_BEAM_TRACE=FILE with SNESRECOMP_BEAM_TRACE_FROM / _TO (game frames being played, inclusive): the
 * beam trace of cpu_trace.c (trace builds, SNESRECOMP_DEBUG_RINGS) for those frames, with a "frame <host> <game>"
 * line at each host frame. */
static void ht_beam_trace_window(uint32_t host, uint32_t game) {
#if SNESRECOMP_TRACE
  static int init;
  static uint32_t from, to;
  static FILE *f;
  if (!init) {
    init = 1;
    const char *p = getenv("SNESRECOMP_BEAM_TRACE");
    const char *a = getenv("SNESRECOMP_BEAM_TRACE_FROM"), *b = getenv("SNESRECOMP_BEAM_TRACE_TO");
    if (p && p[0] && a && b) {
      from = (uint32_t)strtoul(a, NULL, 10);
      to = (uint32_t)strtoul(b, NULL, 10);
      f = fopen(p, "w");
    }
  }
  if (!f) return;
  g_beam_trace = game >= from && game <= to ? f : NULL;
  if (g_beam_trace) fprintf(f, "frame %u %u\n", host, game);
  else if (game > to) fflush(f);
#else
  (void)host; (void)game;
#endif
}

/* SNESRECOMP_RAM_LOAD=N:WRAM_FILE[:SRAM_FILE]: before host frame N runs, replace all 128 KiB of work RAM (and the
 * cartridge save RAM) with the files' contents, e.g. a dump taken from another emulator at a load screen where the
 * game is idle waiting for NMI. The game then continues from that state with its own code (it reloads graphics and
 * music itself on the next level load). For starting tests part-way through a game. */
extern uint8_t g_ram[0x20000];
extern uint8_t *g_sram;
extern int g_sram_size;

static void ht_load_file(const char *path, uint8_t *dst, long size) {
  FILE *f = fopen(path, "rb");
  if (!f) { fprintf(stderr, "ram load: cannot open %s\n", path); return; }
  long n = (long)fread(dst, 1, (size_t)size, f);
  fclose(f);
  fprintf(stderr, "ram load: %ld of %ld bytes from %s\n", n, size, path);
}

void HeadlessTas_BeforeFrame(uint32_t frame) {
  const uint32_t game_done = HeadlessCapture_GameFramesDone();
  ht_beam_trace_window(frame, game_done + 1);
  static int init;
  static unsigned long at;
  static char wram[1024], sram[1024];
  if (!init) {
    init = 1;
    const char *e = getenv("SNESRECOMP_RAM_LOAD");
    if (e && sscanf(e, "%lu:%1023[^:]:%1023s", &at, wram, sram) < 2) at = 0;
  }
  /* SNESRECOMP_RAM_SAVE=DIR:N1,N2,...: write DIR/wram_N.bin (and sram_N.bin) with the state at the end of game
   * frame N: the host frame in which the guest read its controllers for the Nth time since power-on (needs
   * SNESRECOMP_INPUT_CLOCK=joypad). Another emulator's state at the end of its Nth non-lag frame is the same moment,
   * whatever either side's lag frames. */
  {
    static int sinit;
    static char sdir[1024];
    static const char *slist;
    if (!sinit) {
      sinit = 1;
      const char *e = getenv("SNESRECOMP_RAM_SAVE");
      const char *c = e ? strrchr(e, ':') : NULL;
      if (c && (size_t)(c - e) < sizeof sdir) { memcpy(sdir, e, (size_t)(c - e)); sdir[c - e] = 0; slist = c + 1; }
    }
    static uint32_t seen_game;
    if (slist && game_done != seen_game) {
      unsigned long frame_done = game_done;   /* the previous host frame completed this game frame */
      seen_game = game_done;
      for (const char *p = slist; *p;) {
        char *end;
        unsigned long n = strtoul(p, &end, 10);
        if (end == p) break;
        if (n == frame_done) {
          char path[1100];
          snprintf(path, sizeof path, "%s/wram_%06lu.bin", sdir, n);
          FILE *f = fopen(path, "wb");
          if (f) { fwrite(g_ram, 1, 0x20000, f); fclose(f); }
          if (g_sram && g_sram_size > 0) {
            snprintf(path, sizeof path, "%s/sram_%06lu.bin", sdir, n);
            f = fopen(path, "wb");
            if (f) { fwrite(g_sram, 1, (size_t)g_sram_size, f); fclose(f); }
          }
          /* The SPC's 64 KiB (aram_N.bin), run up to this moment first (on the master-clock timeline the SPC is
           * caught up lazily, at port accesses and frame boundaries; catching up early runs the same cycles). */
          if (g_snes && g_snes->apu) {
            extern void RtlApuLock(void);
            extern void RtlApuUnlock(void);
            extern void rtl_sync_apu_to_cpu_locked(void);
            RtlApuLock();
            rtl_sync_apu_to_cpu_locked();
            RtlApuUnlock();
            snprintf(path, sizeof path, "%s/aram_%06lu.bin", sdir, n);
            f = fopen(path, "wb");
            if (f) { fwrite(g_snes->apu->ram, 1, 0x10000, f); fclose(f); }
          }
          /* The PPU's memories (SNESRECOMP_PPU_DUMP=1), next to the RAM dumps:
           *   vram_N.bin   64 KiB VRAM
           *   cgram_N.bin  512 bytes of palette
           *   oam_N.bin    544 bytes: the 512-byte table, then the 32-byte high table
           *   ppu_N.bin    the 0x40-byte register block, then m7prev, m7startX and m7startY as int32 LE
           *   frame_N.png  the last presented frame (needs --capture-out and --capture-size)
           * The PPU is not caught up to the master clock beyond the frame. */
          if (g_snes && g_snes->ppu && getenv("SNESRECOMP_PPU_DUMP")) {
            const Ppu *pp = g_snes->ppu;
            snprintf(path, sizeof path, "%s/vram_%06lu.bin", sdir, n);
            if ((f = fopen(path, "wb"))) { fwrite(pp->vram, 1, sizeof pp->vram, f); fclose(f); }
            snprintf(path, sizeof path, "%s/cgram_%06lu.bin", sdir, n);
            if ((f = fopen(path, "wb"))) { fwrite(pp->cgram, 1, sizeof pp->cgram, f); fclose(f); }
            snprintf(path, sizeof path, "%s/oam_%06lu.bin", sdir, n);
            if ((f = fopen(path, "wb"))) { fwrite(pp->oam, 1, sizeof pp->oam, f); fwrite(pp->highOam, 1, sizeof pp->highOam, f); fclose(f); }
            snprintf(path, sizeof path, "%s/frame_%06lu.png", sdir, n);
            HeadlessCapture_SaveLast(path);
            snprintf(path, sizeof path, "%s/ppu_%06lu.bin", sdir, n);
            if ((f = fopen(path, "wb"))) {
              fwrite(pp, 1, PPU_SAVESTATE_REGS_SIZE, f);
              int32_t x[3] = { pp->m7prev, pp->m7startX, pp->m7startY };
              fwrite(x, sizeof x, 1, f); fclose(f);
            }
          }
          /* SA-1: its 2 KiB I-RAM ($3000-$37FF) */
          uint8_t *iram = (g_snes && cart_has_sa1(g_snes->cart)) ? sa1_cpu_memory_ptr(g_snes->cart->sa1, 0, 0x3000) : NULL;
          if (iram) {
            snprintf(path, sizeof path, "%s/iram_%06lu.bin", sdir, n);
            f = fopen(path, "wb");
            if (f) { fwrite(iram, 1, 0x800, f); fclose(f); }
          }
        }
        p = (*end == ',') ? end + 1 : end;
      }
    }
  }
  /* SNESRECOMP_STATE_SAVE=DIR:N1,N2,...: save a full state to DIR/state_N.state at the end of game frame N (the
   * same moment as SNESRECOMP_RAM_SAVE). Resume one with --load-state DIR/state_N.state and
   * SNESRECOMP_GAME_FRAME_START=N. SNESRECOMP_EXIT_AFTER_GAME_FRAME=N ends the run once game frame N is done (after
   * its dumps), so a run from a state covers exactly one segment of an input script. */
  {
    static int tinit;
    static char tdir[1024];
    static const char *tlist;
    static unsigned long texit;
    static uint32_t tseen;
    if (!tinit) {
      tinit = 1;
      const char *e = getenv("SNESRECOMP_STATE_SAVE");
      const char *c = e ? strrchr(e, ':') : NULL;
      if (c && (size_t)(c - e) < sizeof tdir) { memcpy(tdir, e, (size_t)(c - e)); tdir[c - e] = 0; tlist = c + 1; }
      const char *x = getenv("SNESRECOMP_EXIT_AFTER_GAME_FRAME");
      texit = x ? strtoul(x, NULL, 10) : 0;
      tseen = game_done;
    }
    if (game_done != tseen) {
      tseen = game_done;
      for (const char *q = tlist; q && *q;) {
        char *end;
        unsigned long n = strtoul(q, &end, 10);
        if (end == q) break;
        if (n == tseen) {
          extern bool RtlSaveSnapshot(const char *filename);
          char path[1100];
          snprintf(path, sizeof path, "%s/state_%06lu.state", tdir, n);
          fprintf(stderr, "state save: game frame %lu -> %s: %s\n", n, path, RtlSaveSnapshot(path) ? "ok" : "FAILED");
        }
        q = (*end == ',') ? end + 1 : end;
      }
      if (texit && tseen >= texit) {
        fprintf(stderr, "exit after game frame %lu (host frame %u)\n", texit, (unsigned)frame);
        fflush(NULL);
        exit(0);
      }
    }
  }
  if (!at || frame != at) return;
  ht_load_file(wram, g_ram, 0x20000);
  if (sram[0] && g_sram && g_sram_size > 0) ht_load_file(sram, g_sram, g_sram_size);
}
