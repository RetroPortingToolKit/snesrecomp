#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
/* setenv on Windows, for the tests that include this file and call it. */
#include "../posix_env_compat.h"

#include "snes/dma.h"
#include "snes/ppu.h"
#include "snes/snes.h"
#include "cpu_state.h"

Ppu *g_ppu;
uint8_t g_snesrecomp_last_hdmaen;
bool g_fail;
int g_interp_apu_driving;
CpuState g_cpu;

void wlog_addr_note_direct(uint32_t wa, uint8_t v, const char *via) {
    (void)wa;
    (void)v;
    (void)via;
}

static uint8_t ram[0x20000];
static uint8_t ppu_regs[0x40];
static Snes *ppu_observed_machine;
static uint16_t ppu_observed_line, ppu_observed_h;
static unsigned ppu_observed_writes;

#ifndef SNES_TEST_REAL_PPU
uint8_t ppu_read(Ppu *ppu, uint8_t adr) {
    (void)ppu;
    return ppu_regs[adr & 0x3f];
}

void ppu_write(Ppu *ppu, uint8_t adr, uint8_t val) {
    (void)ppu;
    ppu_regs[adr & 0x3f] = val;
    if (ppu_observed_machine) {
        ppu_observed_line = ppu_observed_machine->vPos;
        ppu_observed_h = ppu_observed_machine->hPos;
        ++ppu_observed_writes;
    }
}
#endif

/* snes.c's save-state and reset paths call into joypad.c, which this harness
 * does not link. POSIX linkers drop those unreferenced functions under
 * --gc-sections; PE/COFF (MinGW) keeps them and fails the link, which used to
 * stop run_c_tests.sh here on Windows before any later suite ran. */
void joypad_reset_state(void) {}
void joypad_saveload(struct SaveLoadInfo *sli) { (void)sli; }

/* The PPU write journal and raster journal (ppu.c) are not linked into this
 * harness. */
#ifndef SNES_TEST_REAL_PPU
uint8_t g_ppu_wlog_src;
void ppu_wlog_note_reg(uint16_t reg, uint8_t val) { (void)reg; (void)val; }
void ppu_rasterRecord(uint16_t reg, uint16_t line, uint8_t val) {
  (void)reg; (void)line; (void)val;
}
void ppu_rasterFieldBoundary(void) {}
void ppu_rasterReset(void) {}
void (*g_ppu_latch_position_hook)(uint16_t *h_dot, uint16_t *v);
/* ppu.c's beam hook for register accesses during rendering: ppu.c is not linked here. */
bool (*g_ppu_beam_hook)(uint16_t adr, uint16_t *h_clock, uint16_t *v);
/* Every stub register reads back what was written, so each drives the bus. */
bool ppu_reg_drives_bus(uint8_t adr) { (void)adr; return true; }
#endif

void RtlApuLock(void) {}
/* The CPU's open bus (common_rtl.c): what an undriven B-bus read returns. */
uint8_t rtl_cpu_open_bus(void) { return 0; }
void RtlApuUnlock(void) {}
void rtl_sync_apu_to_cpu_locked(void) {}
void rtl_sync_apu_for_access_locked(uint16_t adr) { (void)adr; }
void rtl_port_log_cpu(uint16_t adr, char rw, uint8_t v) { (void)adr; (void)rw; (void)v; }
bool rtl_apu_master_clock(void) { return false; }
#ifndef SNESRECOMP_TEST_OWN_NATIVE_PACE
/* Native Pace (beam_frame_driver.c, common_rtl.c): never on in these builds;
 * the driver hashes WRAM only while it is or SNESRECOMP_LAGSTAT is. */
uint8_t g_ram[0x20000];
const char *rtl_native_pace_blocked(void) { return "not linked in this test"; }
void rtl_apu_hold_clock(bool on, uint64_t at) { (void)on; (void)at; }
#endif
uint64_t rtl_cpu_master_now(void) {
#ifdef SNES_TEST_CPU_MASTER_NOW
    return g_cpu.master_cycles;
#else
    return 0;
#endif
}
uint32_t interp_bridge_access_lead(uint16_t adr, uint32_t fallback) { (void)adr; return fallback; }
void RtlApuWrite(uint16_t adr, uint8_t val) { (void)adr; (void)val; }
uint8_t rtl_apu_port_observers_read(uint16_t adr, uint8_t value) {
    (void)adr;
    return value;
}
void audio_trace_on_cpu_port_read(uint8_t port, uint8_t value) {
    (void)port;
    (void)value;
}

Cpu *cpu_init(void) { return NULL; }
void cpu_free(Cpu *cpu) { (void)cpu; }
void cpu_reset(Cpu *cpu) { (void)cpu; }
void cpu_saveload(Cpu *cpu, SaveLoadInfo *sli) { (void)cpu; (void)sli; }

Apu *apu_init(void) { return NULL; }
void apu_free(Apu *apu) { (void)apu; }
void apu_reset(Apu *apu) { (void)apu; }
void apu_cycle(Apu *apu) { (void)apu; }
/* Like the single-cycle stub, the batched entry is outside these DMA/RDNMI
 * tests. Keep the standalone harness linkable with either snes.c caller. */
void apu_runCycles(Apu *apu, uint32_t clocks) { (void)apu; (void)clocks; }
void apu_saveload(Apu *apu, SaveLoadInfo *sli) { (void)apu; (void)sli; }

#ifndef SNES_TEST_REAL_PPU
Ppu *ppu_init(void) { return NULL; }
void ppu_free(Ppu *ppu) { (void)ppu; }
void ppu_reset(Ppu *ppu) { (void)ppu; }
void ppu_runLineState(Ppu *ppu, int line) { (void)ppu; (void)line; }
bool ppu_checkOverscan(Ppu *ppu) { (void)ppu; return false; }
void ppu_handleVblank(Ppu *ppu) { (void)ppu; }
void ppu_saveload(Ppu *ppu, SaveLoadInfo *sli) { (void)ppu; (void)sli; }
void ppu_rb_residue_get(const Ppu *ppu, PpuRollbackResidue *out) {
    (void)ppu; memset(out, 0, sizeof(*out));
}
void ppu_rb_residue_set(Ppu *ppu, const PpuRollbackResidue *in) { (void)ppu; (void)in; }
#endif

Cart *cart_init(Snes *snes) { (void)snes; return NULL; }
void cart_free(Cart *cart) { (void)cart; }
void cart_reset(Cart *cart) { (void)cart; }
void cart_saveload(Cart *cart, SaveLoadInfo *sli) { (void)cart; (void)sli; }

void audio_trace_set_producer(int producer) { (void)producer; }
void joypad_write_strobe(Snes *snes, uint8_t value) { (void)snes; (void)value; }
uint8_t joypad_read_serial(Snes *snes, unsigned port) { (void)snes; (void)port; return 0; }
uint16_t joypad_auto_read_word(uint16_t state) { return state; }
uint8_t joypad_auto_read_reg(uint16_t state, unsigned reg) {
    (void)state;
    (void)reg;
    return 0;
}
/* Multitap-era joypad surface (feat/rollback-multitap-newproject): snes.c
 * now routes $4016/$4017/$4218-$421F and WRIO through joypad.c. Same
 * harness policy as the stubs above — none of it participates in HDMA
 * timing. */
void joypad_write_iobit(struct Snes *snes, uint8_t wrio) { (void)snes; (void)wrio; }
uint8_t joypad_read_iobit(void) { return 0; }
uint8_t joypad_read_port(struct Snes *snes, unsigned port) {
    (void)snes; (void)port; return 0;
}
void joypad_auto_read(struct Snes *snes) { (void)snes; }
uint8_t joypad_auto_read_reg_addr(struct Snes *snes, uint16_t reg) {
    (void)snes; (void)reg; return 0;
}
void ppudma_record_dma(int channel, int fromB, uint8_t aBank, uint16_t aAdr,
                       uint8_t bAdr, uint16_t size) {
    (void)channel;
    (void)fromB;
    (void)aBank;
    (void)aAdr;
    (void)bAdr;
    (void)size;
}

uint8_t cart_read(Cart *cart, uint8_t bank, uint16_t adr) {
    (void)cart;
    (void)bank;
    (void)adr;
    return 0;
}

void cart_write(Cart *cart, uint8_t bank, uint16_t adr, uint8_t val) {
    (void)cart;
    (void)bank;
    (void)adr;
    (void)val;
}

static int check(bool condition, const char *message) {
    if (!condition) fprintf(stderr, "FAIL: %s\n", message);
    return condition ? 0 : 1;
}

int main(void) {
    Snes snes = {0};
    Dma *dma = dma_init(&snes);
    int failures = 0;
    if (!dma) return 2;
    snes.dma = dma;
    snes.ram = ram;
    dma_reset(dma);
    memset(ram, 0, sizeof ram);
    memset(ppu_regs, 0, sizeof ppu_regs);

    ram[0x0100] = 0x81;
    ram[0x0101] = 0x44;
    ram[0x0102] = 0x00;
    dma_write(dma, 0x4300, 0x00);
    dma_write(dma, 0x4301, 0x26);
    dma_write(dma, 0x4302, 0x00);
    dma_write(dma, 0x4303, 0x01);
    dma_write(dma, 0x4304, 0x7e);
    dma_startDma(dma, 0x01, true);
    dma_initHdma(dma);

    snes_advance_master_cycles(&snes, 1103);
    failures += check(ppu_regs[0x26] == 0x00, "HDMA does not fire before the H=1104 request");
    snes_advance_master_cycles(&snes, 1);
    failures += check(ppu_regs[0x26] == 0x44, "HDMA fires at its H=1104 request");
    failures += check(dma->channel[0].tableAdr == 0x0103, "HDMA consumed terminator at timing edge");

    snes_advance_master_cycles(&snes, 1364u * 262u - 1104u);
    failures += check(snes.vPos == 0 && snes.hPos == 0, "beam reached next frame");
    failures += check(dma->channel[0].tableAdr == 0x0101, "frame rollover reloaded line count");
    failures += check(dma->channel[0].hdmaActive, "frame rollover preserved HDMAEN state");

    dma_reset(dma);
    memset(ram, 0, sizeof ram);
    memset(ppu_regs, 0, sizeof ppu_regs);
    snes.hPos = 0;
    snes.vPos = 0;
    snes.beamMasterLast = 0;

    ram[0x0200] = 0x81;
    ram[0x0201] = 0x66;
    ram[0x0202] = 0x00;
    dma_write(dma, 0x4300, 0x00);
    dma_write(dma, 0x4301, 0x27);
    dma_write(dma, 0x4302, 0x00);
    dma_write(dma, 0x4303, 0x02);
    dma_write(dma, 0x4304, 0x7e);
    dma_startDma(dma, 0x01, true);

    dma_initHdma(dma);
    dma_doHdma(dma);
    failures += check(ppu_regs[0x27] == 0x66, "external beam owner can run HDMA HBlank hook");
    failures += check(dma->channel[0].tableAdr == 0x0203, "external beam owner consumed terminator");
    failures += check(dma->channel[0].hdmaActive, "external beam owner preserves HDMAEN state");

    /* Which A-bus DMA sources read as "not cartridge data".
     *
     * The question is asked where the channel is ARMED, from the address the
     * game programmed, because a DMA's source wraps within its bank: a legal
     * transfer that runs off the end of a bank spends its tail at $xx:0000,
     * and the old per-byte check called that a fault. Super Metroid uploads
     * 16 KB from $9A:D200 every intro -- the record is ROM data at $82:8319 --
     * and wrapped into $9A:0000 for the last 4,608 bytes, exactly as hardware
     * does. */
    failures += check(!dma_source_is_offmap(CART_LOROM, false, 0x9a, 0xd200),
                      "a LoROM source at $9A:D200 is ordinary ROM");
    failures += check(dma_source_is_offmap(CART_LOROM, false, 0x9a, 0x0000),
                      "a LoROM source at $9A:0000 is the mirror, not ROM");
    failures += check(!dma_source_is_offmap(CART_LOROM, false, 0x7e, 0x3000),
                      "WRAM bank $7E is a normal source at any address");
    failures += check(!dma_source_is_offmap(CART_LOROM, true, 0x9a, 0x0000),
                      "a PPU-to-CPU transfer has no A-bus source to judge");
    failures += check(!dma_source_is_offmap(CART_HIROM, false, 0xf8, 0x0fa6),
                      "HiROM maps $C0-$FF whole, so $F8:0FA6 is cartridge data");
    failures += check(dma_source_is_offmap(CART_DSP1, false, 0x9a, 0x0000),
                      "a DSP1 cartridge is mapped like LoROM here");

    /* ONE transfer per HBlank, and none at all when the host owns HDMA.
     *
     * Two single-line entries writing different values to the same register:
     * after the first HBlank the register must hold the FIRST entry's value.
     * A beam that ran the table twice in one HBlank would show the second,
     * which is what shipped between 2026-08-28 and 2026-09-12 -- the gate
     * below was added beside the ungated call instead of replacing it, so
     * every table was consumed twice and a host that walked the tables
     * itself got the beam's pass on top of its own. */
    dma_reset(dma);
    memset(ram, 0, sizeof ram);
    memset(ppu_regs, 0, sizeof ppu_regs);
    snes.hPos = 0;
    snes.vPos = 0;
    snes.beamMasterLast = 0;
    snes.hIrqEnabled = snes.vIrqEnabled = false;
    snes.inIrq = false;
    snes.hdmaBeamOff = false;

    ram[0x0300] = 0x01;   /* one line */
    ram[0x0301] = 0x11;
    ram[0x0302] = 0x01;   /* one line */
    ram[0x0303] = 0x22;
    ram[0x0304] = 0x00;   /* terminator */
    dma_write(dma, 0x4300, 0x00);
    dma_write(dma, 0x4301, 0x28);
    dma_write(dma, 0x4302, 0x00);
    dma_write(dma, 0x4303, 0x03);
    dma_write(dma, 0x4304, 0x7e);
    dma_startDma(dma, 0x01, true);
    dma_initHdma(dma);

    snes_advance_master_cycles(&snes, 1104);
    failures += check(ppu_regs[0x28] == 0x11,
                      "beam HDMA transfers once per HBlank, not twice");

    /* Same table, host-owned HDMA: the beam must not touch it at all. */
    dma_reset(dma);
    memset(ppu_regs, 0, sizeof ppu_regs);
    snes.hPos = 0;
    snes.vPos = 0;
    snes.beamMasterLast = 0;
    snes.hdmaBeamOff = true;
    dma_write(dma, 0x4300, 0x00);
    dma_write(dma, 0x4301, 0x28);
    dma_write(dma, 0x4302, 0x00);
    dma_write(dma, 0x4303, 0x03);
    dma_write(dma, 0x4304, 0x7e);
    dma_startDma(dma, 0x01, true);
    dma_initHdma(dma);

    snes_advance_master_cycles(&snes, 1104);
    failures += check(ppu_regs[0x28] == 0x00,
                      "snes_set_hdma_beam_enabled(false) keeps the beam off HDMA");
    snes.hdmaBeamOff = false;

    /* A masked, pending IRQ must not freeze beam polling (Star Fox boot
     * waits for a later raster position before unmasking interrupts). */
    dma_reset(dma);
    snes.hPos = 100;
    snes.vPos = 10;
    snes.inIrq = true;
    snes.hIrqEnabled = snes.vIrqEnabled = false;
    snes_advance_master_cycles(&snes, 200);
    failures += check(snes.hPos == 300 && snes.vPos == 10,
                      "pending IRQ still allows beam progress");
    failures += check(snes.inIrq, "beam advance does not acknowledge pending IRQ");

    /* A NEW IRQ still yields at the comparator edge so hosts can service
     * it promptly, before clocks after that edge have been consumed. The
     * edge is the H match point, (HTIME + 1) * 4 = 404 for HTIME 100; the
     * beam stops one clock past it. */
    snes.inIrq = false;
    snes.hIrqEnabled = true;
    snes.hTimer = 100;
    snes_advance_master_cycles(&snes, 200);
    failures += check(snes.inIrq && snes.hPos == SNES_IRQ_TARGET_H(&snes) + 1,
                      "new IRQ stops at its comparator edge");
    snes_advance_master_cycles(&snes, 50);
    failures += check(snes.hPos == SNES_IRQ_TARGET_H(&snes) + 1 + 50,
                      "subsequent clocks advance while IRQ remains pending");

    /* A terminating counter on an indirect channel still reads its address: the first byte when no later
     * channel is live, both when one is (bsnes hdmaReload / hdmaFinished; MiSTer HDS_INIT_IND). A direct
     * channel reads nothing more, and a counter that does not terminate reads both bytes. Prices are the
     * work's own: the counter slot (8) and 8 per byte on every line, + the reads of the reload. */
    {
        enum { kIndirect = 0x40 };
        /* table at $7E:0300: 1 line, pointer $0400; then the terminator. Channel 1 (when armed): direct, 1 line,
         * then a long run. */
        for (int variant = 0; variant < 4; variant++) {
            dma_reset(dma);
            memset(ram, 0, sizeof ram);
            ram[0x0300] = 0x01; ram[0x0301] = 0x00; ram[0x0302] = 0x04;
            ram[0x0303] = (variant == 3) ? 0x05 : 0x00;     /* terminator, or a long run */
            ram[0x0304] = 0x00; ram[0x0305] = 0x04;
            ram[0x0400] = 0x11;
            ram[0x0500] = 0x7f; ram[0x0501] = 0x22; ram[0x0502] = 0x33;
            dma_write(dma, 0x4300, (variant == 1) ? 0x00 : kIndirect);   /* variant 1: direct */
            dma_write(dma, 0x4301, 0x28);
            dma_write(dma, 0x4302, 0x00); dma_write(dma, 0x4303, 0x03); dma_write(dma, 0x4304, 0x7e);
            dma_write(dma, 0x4307, 0x7e);
            uint8_t mask = 0x01;
            if (variant == 2) {
                dma_write(dma, 0x4310, 0x00); dma_write(dma, 0x4311, 0x29);
                dma_write(dma, 0x4312, 0x00); dma_write(dma, 0x4313, 0x05); dma_write(dma, 0x4314, 0x7e);
                mask = 0x03;
            }
            dma_startDma(dma, mask, true);
            /* The *WithClocks totals include a fixed 18-clock set-up cost: take it off. */
            const uint32_t init = dma_initHdmaWithClocks(dma) - 18;
            const uint32_t line0 = dma_doHdmaWithClocks(dma) - 18;
            if (variant == 0) {
                failures += check(init == 8 + 16, "indirect set-up reads the counter and both address bytes");
                failures += check(line0 == 8 + 8 + (8 + 8 - 8),
                                  "indirect terminator, last live channel: one address byte");
            } else if (variant == 1) {
                failures += check(line0 == 8 + 8 + (8 - 8), "direct terminator reads nothing more");
            } else if (variant == 2) {
                /* channel 0: 8 + 8 + (8 + 16 - 8); channel 1: 8 + 8 on a hold line */
                failures += check(line0 == (8 + 8 + 16) + (8 + 8),
                                  "indirect terminator with a later live channel: both address bytes");
            } else {
                failures += check(line0 == 8 + 8 + (8 + 16 - 8),
                                  "indirect reload that does not terminate: both address bytes");
            }
        }
    }

    dma_free(dma);
    if (failures) return 1;
    puts("hdma_timing_test: ok");
    return 0;
}
