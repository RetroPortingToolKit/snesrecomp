
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <assert.h>

#include "dma.h"
#include "snes.h"
#include "ppu.h"
#include "sdd1.h"
#include "../debug_server.h"

extern Ppu *g_ppu;
static DmaVramNotifyHook g_vram_notify_hook;
static DmaOamXyNotifyHook g_oam_xy_notify_hook;

/* Debug logging gate: set SNESRECOMP_DMA_DEBUG=1 to enable the DMA config /
 * CGRAM / S-DD1 arm trace. Off by default — the trace fires for every DMA
 * the game starts and slows real runs down. */
static int dma_debug_enabled(void) {
    static int v = -1;
    if (v < 0) v = getenv("SNESRECOMP_DMA_DEBUG") ? 1 : 0;
    return v;
}

void dma_set_vram_notify_hook(DmaVramNotifyHook hook) {
  g_vram_notify_hook = hook;
}

void dma_set_oam_xy_notify_hook(DmaOamXyNotifyHook hook) {
  g_oam_xy_notify_hook = hook;
}

static const int bAdrOffsets[8][4] = {
  {0, 0, 0, 0},
  {0, 1, 0, 1},
  {0, 0, 0, 0},
  {0, 0, 1, 1},
  {0, 1, 2, 3},
  {0, 1, 0, 1},
  {0, 0, 0, 0},
  {0, 0, 1, 1}
};

static const int transferLength[8] = {
  1, 2, 2, 4, 4, 4, 2, 4
};

static void dma_transferByte(Dma* dma, uint16_t aAdr, uint8_t aBank, uint8_t bAdr, bool fromB, int channel);

Dma* dma_init(Snes* snes) {
  /* calloc (not malloc): dma_saveload hashes the raw struct region incl.
   * DmaChannel padding bytes; leaving them uninitialized makes save-states
   * (and the co-sim state hash) nondeterministic run-to-run. */
  Dma* dma = calloc(1, sizeof(Dma));
  dma->snes = snes;
  return dma;
}

void dma_free(Dma* dma) {
  free(dma);
}

void dma_reset(Dma* dma) {
  dma->hdmaPendingInit = 0;
  for(int i = 0; i < 8; i++) {
    dma->channel[i].bAdr = 0xff;
    dma->channel[i].aAdr = 0xffff;
    dma->channel[i].aBank = 0xff;
    dma->channel[i].size = 0xffff;
    dma->channel[i].indBank = 0xff;
    dma->channel[i].tableAdr = 0xffff;
    dma->channel[i].repCount = 0xff;
    dma->channel[i].unusedByte = 0xff;
    dma->channel[i].dmaActive = false;
    dma->channel[i].hdmaActive = false;
    dma->channel[i].mode = 7;
    dma->channel[i].fixed = true;
    dma->channel[i].decrement = true;
    dma->channel[i].indirect = true;
    dma->channel[i].fromB = true;
    dma->channel[i].unusedBit = true;
    dma->channel[i].doTransfer = false;
    dma->channel[i].terminated = false;
    dma->channel[i].offIndex = 0;
  }
  dma->dmaTimer = 0;
  dma->dmaBusy = false;
}

void dma_saveload(Dma *dma, SaveLoadInfo *sli) {
  /* hdmaPendingInit moved channel from offset 8 to 10, adding two bytes
   * before dmaTimer and four more tail bytes to the old 216-byte snapshot.
   * Both layouts shipped as RTLS v7. The following PPU header identifies
   * the old layout without guessing from guest data. Write the newer layout
   * explicitly so future host struct alignment cannot change the wire again. */
  _Static_assert(sizeof(dma->channel) == 208, "DMA channel snapshot layout");
  uint8_t wire[222] = {0};
  uint32_t next[2] = {0};
  bool legacy = sli->peek && sli->peek(sli, 216, next, sizeof(next)) &&
      next[0] == 0x30555050u &&
      next[1] == PPU_SAVESTATE_REGS_SIZE + PPU_SAVESTATE_MEM_SIZE;
  size_t timer = legacy ? 208 : 210;
  memcpy(wire, dma->channel, sizeof(dma->channel));
  memcpy(wire + timer, &dma->dmaTimer, sizeof(dma->dmaTimer));
  memcpy(wire + timer + 4, &dma->dmaBusy, sizeof(dma->dmaBusy));
  sli->func(sli, wire, legacy ? 216 : sizeof(wire));
  memcpy(dma->channel, wire, sizeof(dma->channel));
  memcpy(&dma->dmaTimer, wire + timer, sizeof(dma->dmaTimer));
  memcpy(&dma->dmaBusy, wire + timer + 4, sizeof(dma->dmaBusy));
}

uint8_t dma_read(Dma* dma, uint16_t adr) {
  uint8_t c = (adr & 0x70) >> 4;
  switch(adr & 0xf) {
    case 0x0: {
      uint8_t val = dma->channel[c].mode;
      val |= dma->channel[c].fixed << 3;
      val |= dma->channel[c].decrement << 4;
      val |= dma->channel[c].unusedBit << 5;
      val |= dma->channel[c].indirect << 6;
      val |= dma->channel[c].fromB << 7;
      return val;
    }
    case 0x1: {
      return dma->channel[c].bAdr;
    }
    case 0x2: {
      return dma->channel[c].aAdr & 0xff;
    }
    case 0x3: {
      return dma->channel[c].aAdr >> 8;
    }
    case 0x4: {
      return dma->channel[c].aBank;
    }
    case 0x5: {
      return dma->channel[c].size & 0xff;
    }
    case 0x6: {
      return dma->channel[c].size >> 8;
    }
    case 0x7: {
      return dma->channel[c].indBank;
    }
    case 0x8: {
      return dma->channel[c].tableAdr & 0xff;
    }
    case 0x9: {
      return dma->channel[c].tableAdr >> 8;
    }
    case 0xa: {
      return dma->channel[c].repCount;
    }
    case 0xb:
    case 0xf: {
      return dma->channel[c].unusedByte;
    }
    default: {
      /* Soft for v2 boot: data-as-code reads occasionally hit invalid
       * DMA register offsets (e.g. \$430C/\$430E that don't exist).
       * Real fix is upstream — for now return 0 so boot continues. */
      return 0;
    }
  }
}

void dma_write(Dma* dma, uint16_t adr, uint8_t val) {
#if defined(SNESRECOMP_TRACE) && SNESRECOMP_TRACE
  if (dma_debug_enabled())
    fprintf(stderr, "[dma] write $43%02x=%02x (ch=%d)\n", adr & 0xff, val,
            (adr & 0x70) >> 4);
#endif
  uint8_t c = (adr & 0x70) >> 4;
  switch(adr & 0xf) {
    case 0x0: {
      dma->channel[c].mode = val & 0x7;
      dma->channel[c].fixed = val & 0x8;
      dma->channel[c].decrement = val & 0x10;
      dma->channel[c].unusedBit = val & 0x20;
      dma->channel[c].indirect = val & 0x40;
      dma->channel[c].fromB = val & 0x80;
      break;
    }
    case 0x1: {
      dma->channel[c].bAdr = val;
      break;
    }
    case 0x2: {
      dma->channel[c].aAdr = (dma->channel[c].aAdr & 0xff00) | val;
      if (dma_debug_enabled()) {
        static int dma_cfg2_log = 0;
        if (dma_cfg2_log < 40) {
          fprintf(stderr, "[DMA_CFG] ch%d $43%01X(aAdr_lo)=$%02X -> aAdr=$%04X\n",
                  c, adr & 0xf, val, dma->channel[c].aAdr);
          dma_cfg2_log++;
        }
      }
      break;
    }
    case 0x3: {
      dma->channel[c].aAdr = (dma->channel[c].aAdr & 0xff) | (val << 8);
      if (dma_debug_enabled()) {
        static int dma_cfg3_log = 0;
        if (dma_cfg3_log < 40) {
          fprintf(stderr, "[DMA_CFG] ch%d $43%01X(aAdr_hi)=$%02X -> aAdr=$%04X\n",
                  c, adr & 0xf, val, dma->channel[c].aAdr);
          dma_cfg3_log++;
        }
      }
      break;
    }
    case 0x4: {
      dma->channel[c].aBank = val;
      if (dma_debug_enabled()) {
        static int dma_cfg_log = 0;
        if (dma_cfg_log < 40) {
          fprintf(stderr, "[DMA_CFG] ch%d $43%01X(bank)=$%02X (was $%02X) src=$%02X:%04X\n",
                  c, adr & 0xf, val, dma->channel[c].aBank, val, dma->channel[c].aAdr);
          dma_cfg_log++;
        }
      }
      break;
    }
    case 0x5: {
      dma->channel[c].size = (dma->channel[c].size & 0xff00) | val;
      break;
    }
    case 0x6: {
      dma->channel[c].size = (dma->channel[c].size & 0xff) | (val << 8);
      break;
    }
    case 0x7: {
      dma->channel[c].indBank = val;
      break;
    }
    case 0x8: {
      dma->channel[c].tableAdr = (dma->channel[c].tableAdr & 0xff00) | val;
      break;
    }
    case 0x9: {
      dma->channel[c].tableAdr = (dma->channel[c].tableAdr & 0xff) | (val << 8);
      break;
    }
    case 0xa: {
      dma->channel[c].repCount = val;
      break;
    }
    case 0xb:
    case 0xf: {
      dma->channel[c].unusedByte = val;
      break;
    }
    default: {
      break;
    }
  }
}

static void dma_transferNextByte(Dma *dma, DmaMasterClockSlotHook slot,
                                 int *last_channel) {
  // figure out first channel that is active
  int i = 0;
  for(i = 0; i < 8; i++) {
    if(dma->channel[i].dmaActive) {
      break;
    }
  }
  if(i == 8) {
    // no active channels
    dma->dmaBusy = false;
    return;
  }

  if (slot) {
    if (*last_channel != i) {
      *last_channel = i;
      slot(dma->snes, 8);
    }
    slot(dma->snes, 8);
  }

  // do channel i
  g_ppu_wlog_src = kPpuWlogDma;
  dma_transferByte(
    dma, dma->channel[i].aAdr, dma->channel[i].aBank,
    dma->channel[i].bAdr + bAdrOffsets[dma->channel[i].mode][dma->channel[i].offIndex++], dma->channel[i].fromB, i
  );
  g_ppu_wlog_src = kPpuWlogCpu;
  dma->channel[i].offIndex &= 3;
  dma->dmaTimer += 6; // 8 cycles for each byte taken, -2 for this cycle
  if(!dma->channel[i].fixed) {
    dma->channel[i].aAdr += dma->channel[i].decrement ? -1 : 1;
  }
  dma->channel[i].size--;
  if(dma->channel[i].size == 0) {
    dma->channel[i].offIndex = 0; // reset offset index
    dma->channel[i].dmaActive = false;
    dma->dmaTimer += 8; // 8 cycle overhead per channel
  }
}

void dma_doDma(Dma *dma) {
  if (dma->dmaTimer > 0) {
    dma->dmaTimer -= 2;
    return;
  }
  dma_transferNextByte(dma, NULL, NULL);
}

void dma_runDmaTimed(Dma *dma, DmaMasterClockSlotHook slot) {
  int last_channel = -1;
  /* The slot owner replaces only the legacy timer countdown; descriptor,
   * source, read/write, pointer and completion state have one implementation. */
  dma->dmaTimer = 0;
  while (dma->dmaBusy) {
    dma_transferNextByte(dma, slot, &last_channel);
    dma->dmaTimer = 0;
  }
}

#ifdef SNESRECOMP_INTERP_PROFILE
#include <time.h>
uint64_t dma_prof_bytes = 0;
double dma_prof_ms = 0.0;
#endif
/* DMA and HDMA reads drive the CPU's MDR. A later undriven read in the
 * same transfer observes that byte, including across channel boundaries. */
static uint8_t dma_latch_read(Dma *dma, uint8_t data) {
  if (dma->snes->cpuMdr) *dma->snes->cpuMdr = data;
  return data;
}

static uint8_t dma_read_a(Dma *dma, uint32_t address) {
  return dma_latch_read(dma, snes_read(dma->snes, address));
}

static void dma_transferByte(Dma* dma, uint16_t aAdr, uint8_t aBank, uint8_t bAdr, bool fromB, int channel) {
#ifdef SNESRECOMP_INTERP_PROFILE
  clock_t _t0 = clock();
  { extern uint64_t dma_prof_bytes; extern double dma_prof_ms;
    dma_prof_bytes++; }
#endif
  if (fromB) {
    uint8_t val = dma_latch_read(dma, snes_readBBus(dma->snes, bAdr));
    snes_write(dma->snes, (aBank << 16) | aAdr, val);
  } else {
    uint8_t val;
    Cart* cart = dma->snes->cart;
    if (cart && cart->type == CART_SDD1 && cart->sdd1 && channel >= 0 && channel < 8) {
      if (sdd1_dma_active(cart->sdd1, channel)) {
        val = dma_latch_read(dma, sdd1_dma_get_byte(cart->sdd1, channel));
        if (dma_debug_enabled()) {
          static int sdd1_vram_log = 0;
          if (sdd1_vram_log < 30) {
            fprintf(stderr, "[SDD1_DMA] ch%d bAdr=$%02X val=$%02X\n",
                    channel, bAdr, val);
            sdd1_vram_log++;
          }
        }
        debug_server_on_reg_write((uint16_t)(0x2100u + bAdr), val);
        snes_writeBBus(dma->snes, bAdr, val);
        return;
      }
    }
    val = dma_read_a(dma, (aBank << 16) | aAdr);
    if (dma_debug_enabled() && (bAdr == 0x21 || bAdr == 0x22)) {
      static int cgram_dma_log = 0;
      if (cgram_dma_log < 30) {
        fprintf(stderr, "[DMA_CGRAM] ch%d bAdr=$%02X val=$%02X src=%02X:%04X fullAddr=%06X\n",
                channel, bAdr, val, aBank, aAdr, (aBank << 16) | aAdr);
        cgram_dma_log++;
      }
    }
    debug_server_on_reg_write((uint16_t)(0x2100u + bAdr), val);
    Ppu *ppu = dma->snes->ppu;
    const int xy_slot = bAdr == 4 && g_oam_xy_notify_hook &&
        !ppu->oamInHigh && ppu->oamSecondWrite && !(ppu->oamAdr & 1)
        ? ppu->oamAdr >> 1 : -1;
    snes_writeBBus(dma->snes, bAdr, val);
    if (xy_slot >= 0)
      g_oam_xy_notify_hook(aBank, aAdr, (uint8_t)xy_slot);
  }
#ifdef SNESRECOMP_INTERP_PROFILE
  { extern uint64_t dma_prof_bytes; extern double dma_prof_ms;
    dma_prof_ms += 1000.0 * ((double)(clock() - _t0)) / CLOCKS_PER_SEC;
  }
#endif
}

/* HDMA uses a table descriptor per active channel. It is separate from the
 * regular-DMA cycle engine because the host invokes it at scanline edges. */
uint64_t dma_hdmaMasterEstimate(Dma* dma) {
  static const uint8_t bytesPerUnit[8] = {1, 2, 2, 4, 4, 4, 2, 4};
  uint64_t perLine = 0;
  bool any = false;
  for (int i = 0; i < 8; i++) {
    DmaChannel* ch = &dma->channel[i];
    if (!ch->hdmaActive) continue;
    any = true;
    perLine += 8u + 8u * bytesPerUnit[ch->mode & 7];
    if (ch->indirect) perLine += 16u;
  }
  return any ? (18u + perLine) * 224u + 128u : 0;
}

/* Is a channel after `index` still taking part in HDMA? Terminated channels are out; at the field's set-up
 * every enabled channel is (none has been read yet). */
static bool dma_hdmaLaterChannelLive(const Dma* dma, int index, bool setup) {
  for (int j = index + 1; j < 8; j++) {
    const DmaChannel* c = &dma->channel[j];
    if (c->hdmaActive && (setup || !c->terminated || (dma->hdmaPendingInit & (1u << j)))) return true;
  }
  return false;
}

/* A reload reads the counter byte (8); an
 * indirect channel then reads its address, two bytes (16) -- but a terminating counter reads only the first
 * (8) when no later channel is live, and both when one is. Same in bsnes (hdmaReload, hdmaFinished) and in the
 * MiSTer core (HDS_INIT_IND). */
static uint32_t dma_hdmaLoadDescriptor(Dma* dma, int index, bool setup) {
  DmaChannel* ch = &dma->channel[index];
  uint32_t clocks = 8;
  ch->repCount = dma_read_a(dma, (ch->aBank << 16) | ch->tableAdr++);
  ch->terminated = ch->repCount == 0;
  if (ch->indirect) {
    if (!ch->terminated) {
      clocks += 16;
      ch->size = dma_read_a(dma, (ch->aBank << 16) | ch->tableAdr++);
      ch->size |= dma_read_a(dma, (ch->aBank << 16) | ch->tableAdr++) << 8;
    } else {
      const uint32_t reads = dma_hdmaLaterChannelLive(dma, index, setup) ? 2u : 1u;
      const uint8_t first = dma_read_a(dma, (ch->aBank << 16) | ch->tableAdr++);
      ch->size = (uint16_t)first << 8;
      if (reads == 2u)
        ch->size = (dma_read_a(dma, (ch->aBank << 16) | ch->tableAdr++) << 8) | first;
      clocks += 8 * reads;
    }
  }
  ch->doTransfer = !ch->terminated;
  return clocks;
}

void dma_initHdma(Dma* dma) {
  (void)dma_initHdmaWithClocks(dma);
}

uint32_t dma_initHdmaWithClocks(Dma* dma) {
  const uint32_t clocks = dma_initHdmaWork(dma);
  /* Match the shared general-DMA clock model's fixed sync/setup cost. The
   * descriptor and payload slots below are eight master clocks each. This
   * is not a claim of sub-instruction CPU/DMA divider alignment precision. */
  return clocks ? clocks + 18 : 0;
}

uint32_t dma_initHdmaWork(Dma* dma) {
  uint32_t clocks = 0;
  for (int i = 0; i < 8; i++) {
    DmaChannel* ch = &dma->channel[i];
    if (!ch->hdmaActive) continue;
    dma->hdmaPendingInit &= (uint8_t)~(1u << i);
    ch->tableAdr = ch->aAdr;
    clocks += dma_hdmaLoadDescriptor(dma, i, true);
    ch->offIndex = 0;
  }
  return clocks;
}

void dma_primeHdmaFirstLine(Dma* dma) {
  for (int i = 0; i < 8; i++) {
    DmaChannel* ch = &dma->channel[i];
    if (!ch->hdmaActive || ch->terminated || !ch->doTransfer) continue;
    DmaChannel save = *ch;
    int len = transferLength[ch->mode & 7];
    for (int j = 0; j < len; j++) {
      uint8_t bAdr = (uint8_t)(ch->bAdr + bAdrOffsets[ch->mode & 7][j]);
      g_ppu_wlog_src = kPpuWlogHdma;
      if (ch->indirect)
        dma_transferByte(dma, ch->size++, ch->indBank, bAdr, false, i);
      else
        dma_transferByte(dma, ch->tableAdr++, ch->aBank, bAdr, false, i);
      g_ppu_wlog_src = kPpuWlogCpu;
    }
    *ch = save;
  }
}

void dma_doHdma(Dma* dma) {
  (void)dma_doHdmaWithClocks(dma);
}

uint32_t dma_doHdmaWithClocks(Dma* dma) {
  const uint32_t clocks = dma_doHdmaWork(dma);
  return clocks ? clocks + 18 : 0;
}

uint32_t dma_doHdmaWork(Dma* dma) {
  uint32_t clocks = 0;
  for (int i = 0; i < 8; i++) {
    DmaChannel* ch = &dma->channel[i];
    if (!ch->hdmaActive) continue;
    /* A channel switched on part-way through a frame spends its first HDMA
     * slot loading the table header, and only transfers from the slot after.
     * Measured against Mesen on Gundam Wing's pre-fight screen, which enables
     * $420C at line 21 and whose first HDMA write of $212C lands on line 23. */
    if (dma->hdmaPendingInit & (1u << i)) {
      dma->hdmaPendingInit &= (uint8_t)~(1u << i);
      ch->tableAdr = ch->aAdr;
      clocks += dma_hdmaLoadDescriptor(dma, i, false);
      ch->offIndex = 0;
      continue;
    }
    if (ch->terminated) continue;

    /* Every live channel has a line-counter/descriptor bus slot even on
     * non-repeat lines. Indirect address reads are charged only on reload. */
    clocks += 8;

    if (ch->doTransfer) {
      int len = transferLength[ch->mode & 7];
      clocks += 8u * (uint32_t)len;
      for (int j = 0; j < len; j++) {
        uint8_t bAdr = (uint8_t)(ch->bAdr + bAdrOffsets[ch->mode & 7][j]);
        g_ppu_wlog_src = kPpuWlogHdma;
        if (ch->indirect)
          dma_transferByte(dma, ch->size++, ch->indBank, bAdr, false, i);
        else
          dma_transferByte(dma, ch->tableAdr++, ch->aBank, bAdr, false, i);
        g_ppu_wlog_src = kPpuWlogCpu;
      }
    }

    ch->repCount--;
    ch->doTransfer = (ch->repCount & 0x80) != 0;
    if ((ch->repCount & 0x7f) == 0)
      clocks += dma_hdmaLoadDescriptor(dma, i, false) - 8;
  }
  return clocks;
}

/* ── HDMA ────────────────────────────────────────────────────────────────
 *
 * dma_startDma(..., hdma=true) has always set channel[i].hdmaActive from
 * $420C, and DmaChannel has carried tableAdr / repCount / doTransfer /
 * terminated / indBank since forever — but nothing ever consumed any of it.
 * There was no HDMA transfer engine in the tree at all, so a game's per-
 * scanline register stream simply never happened.
 *
 * Measured on Gundam Wing Endless Duel: through the intro cutscene, channel 1
 * is HDMA-active onto $212C (TM, main-screen layer enable), rewriting which
 * BG layers are on per scanline. That is the letterbox — BG off on the top
 * and bottom bands, on in the middle, with OBJ left enabled so the characters
 * still draw over the bars. Without the engine every line got one TM value
 * and the whole effect was lost.
 *
 * Standard algorithm: dma_initHdma() reloads each enabled channel's table
 * pointer at the top of the field; dma_doHdma() runs once per scanline.
 * `size` doubles as the indirect address, as the struct comment notes. */

/* Estimated master clocks one frame of HDMA steals from the CPU.
 *
 * Hardware pauses the CPU during every active channel's per-line transfer:
 * ~18 clocks of per-line overhead when any channel is live, plus per channel
 * 8 clocks of address work and 8 per byte moved (1/2/2/4/4/4/2/4 bytes for
 * modes 0-7), plus 16 more when the channel reloads an indirect address.
 * With the six-channel gradient/scroll setup this title runs on its menu and
 * VS screens that is ~170 clocks x 224 lines = ~10.7%% of the frame -- more
 * than DRAM refresh -- and it was never charged: measured, our menu lag
 * blocks ran one frame short of Mesen's (7 vs 8) while the HDMA-off loading
 * screens matched exactly. The phase error that mispairs the sprite-table
 * and tile-art updates at scene entry rides on exactly that deficit.
 *
 * An estimate from the live channel state at frame start; terminated-early
 * tables overcharge slightly, which is the conservative side. */




uint8_t dma_hdma_pending_init_get(const Dma* dma) {
  return dma ? dma->hdmaPendingInit : 0u;
}

void dma_hdma_pending_init_set(Dma* dma, uint8_t mask) {
  if(dma) dma->hdmaPendingInit = mask;
}

bool dma_cycle(Dma* dma) {
  if(dma->dmaBusy) {
    dma_doDma(dma);
    return true;
  }
  return false;
}

/* Does this A-bus DMA source look like a wild pointer rather than data?
 *
 * A LoROM cartridge maps ROM at $8000-$FFFF of each bank, so a source in a
 * $80+ bank BELOW $8000 is the system-area mirror -- WRAM and registers --
 * which a graphics upload has no business reading. HiROM maps $C0-$FF across
 * the whole address range, so sources such as DKC2's $F8:0FA6 are ordinary
 * cartridge data and the question does not apply.
 *
 * Pure, and separate from the reporting, so the policy can be tested without
 * a machine: see tests/dma/hdma_timing_test.c.
 */
bool dma_source_is_offmap(int cart_type, bool from_b, uint8_t a_bank,
                          uint16_t a_adr) {
  if (from_b) return false;                 /* PPU -> CPU; no A-bus source */
  if (cart_type != CART_LOROM && cart_type != CART_DSP1) return false;
  return (a_bank & 0x80) != 0 && (a_adr & 0x8000) == 0;
}

void dma_startDma(Dma* dma, uint8_t val, bool hdma) {
  /* Checked HERE, when the channel is armed, and not once per transferred
   * byte as it used to be.
   *
   * A DMA's source address wraps within its bank: a transfer that starts in
   * ROM and runs off the end of the bank spends its tail at $xx:0000, which
   * is the mirror region and trips the test above. Super Metroid does exactly
   * that every time it uploads 16 KB from $9A:D200 -- the record is ROM data
   * at $82:8319, and hardware wraps the same way -- so the per-byte check
   * reported an authentic transfer as a fault, on stdout, where it landed in
   * a different place in the log from the host's own breadcrumbs. Judging the
   * source once, as the game programmed it, tells a wild pointer apart from a
   * legal wrap.
   *
   * It also no longer sets g_fail. That latch gates the off-rails ROM-pointer
   * report, so one false positive here used to silence a real diagnostic for
   * the rest of the session. */
  if (!hdma && dma->snes && dma->snes->cart) {
    static bool s_reported;
    for (int i = 0; i < 8 && !s_reported; i++) {
      if (!(val & (1 << i))) continue;
      if (!dma_source_is_offmap(dma->snes->cart->type, dma->channel[i].fromB,
                                dma->channel[i].aBank, dma->channel[i].aAdr))
        continue;
      fprintf(stderr,
              "[dma] channel %d armed from $%02X:%04X, which is not ROM on "
              "this cartridge (%u bytes to $21%02X)\n",
              i, dma->channel[i].aBank, dma->channel[i].aAdr,
              (unsigned)dma->channel[i].size, dma->channel[i].bAdr);
      s_reported = true;
    }
  }
  for(int i = 0; i < 8; i++) {
    if(hdma) {
      /* Only a channel going from off to on owes an initialization; rewriting
       * $420C with a channel already running must not restart its table. */
      bool now_on = (val & (1 << i)) != 0;
      if(now_on && !dma->channel[i].hdmaActive)
        dma->hdmaPendingInit |= (uint8_t)(1u << i);
      else if(!now_on)
        dma->hdmaPendingInit &= (uint8_t)~(1u << i);
      dma->channel[i].hdmaActive = now_on;
    } else {
      dma->channel[i].dmaActive = val & (1 << i);
    }
  }
  if(!hdma) {
    dma->dmaBusy = val;
    dma->dmaTimer += dma->dmaBusy ? 16 : 0; // 12-24 cycle overhead for entire dma transfer
    /* Diagnostic: log ALL DMA triggers with source addresses */
    if (dma_debug_enabled() && dma->snes && dma->snes->cart &&
        dma->snes->cart->type == CART_SDD1) {
      static int dma_sdd1_log = 0;
      if (dma_sdd1_log < 20) {
        for (int j = 0; j < 8; j++) {
          if (val & (1 << j)) {
            const DmaChannel *ch = &dma->channel[j];
            fprintf(stderr, "[DMA_SDD1_ARM] ch%d mode=%d bAdr=$%02X src=%02X:%04X size=$%04X r4800=$%02X r4801=$%02X\n",
                    j, ch->mode, ch->bAdr, ch->aBank, ch->aAdr, ch->size,
                    dma->snes->cart->sdd1->r4800, dma->snes->cart->sdd1->r4801);
            dma_sdd1_log++;
          }
        }
      }
    }
    /* S-DD1: arm a decompression session for every channel that is DMAing
     * from the chip's C0-FF MMC window with both hard ($4800) and soft
     * ($4801) enable set for that channel. The session produces the
     * decompressed bytes in dma_transferByte. */
    if (dma->snes && dma->snes->cart &&
        dma->snes->cart->type == CART_SDD1 && dma->snes->cart->sdd1) {
      for (int i = 0; i < 8; i++) {
        if (!(val & (1 << i)))
          continue;
        const DmaChannel *ch = &dma->channel[i];
        if (ch->fromB)
          continue;
        if ((ch->aBank & 0xFF) < 0xC0)
          continue;
        sdd1_dma_init(dma->snes->cart->sdd1, i,
                      ((uint32_t)ch->aBank << 16) | ch->aAdr, ch->size);
#if defined(SNESRECOMP_TRACE) && SNESRECOMP_TRACE
        if (dma_debug_enabled() && sdd1_dma_active(dma->snes->cart->sdd1, i)) {
          fprintf(stderr, "[sdd1] DMA session armed ch=%d src=%06x size=%u\n",
                  i, ((uint32_t)ch->aBank << 16) | ch->aAdr, ch->size);
        } else if (dma_debug_enabled()) {
          fprintf(stderr, "[sdd1] DMA arm REJECTED ch=%d src=%06x size=%u\n",
                  i, ((uint32_t)ch->aBank << 16) | ch->aAdr, ch->size);
        }
#endif
      }
    }
    if (val && g_ppu) {
      for (int i = 0; i < 8; i++) {
        if (!(val & (1 << i)))
          continue;
        const DmaChannel *ch = &dma->channel[i];
        if (ch->bAdr == 0x18 || ch->bAdr == 0x19) {
          if (g_vram_notify_hook)
            g_vram_notify_hook(ch->aBank, ch->aAdr, g_ppu->vramPointer, ch->size);
        }
        /* Log ALL CGRAM DMA and VRAM DMA */
        if (dma_debug_enabled() && (ch->bAdr == 0x18 || ch->bAdr == 0x19 ||
            ch->bAdr == 0x21 || ch->bAdr == 0x22)) {
          static int dma_all_log = 0;
          if (dma_all_log < 50) {
            fprintf(stderr, "[DMA_CH%d] mode=%d bAdr=$%02X src=%02X:%04X size=$%04X vmadd=$%04X fixed=%d dec=%d fromB=%d\n",
                    i, ch->mode, ch->bAdr, ch->aBank, ch->aAdr, ch->size,
                    g_ppu->vramPointer, ch->fixed, ch->decrement, ch->fromB);
            dma_all_log++;
          }
        }
      }
    }
  }
}
