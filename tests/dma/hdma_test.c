#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "snes/dma.h"
#include "snes/ppu.h"
#include "snes/snes.h"

Ppu *g_ppu;
bool g_fail;

static uint8_t bus[0x1000000];
static uint8_t bbus[0x100];
static unsigned bbus_writes;

static int check(bool condition, const char *message) {
    if (!condition) fprintf(stderr, "FAIL: %s\n", message);
    return condition ? 0 : 1;
}

/* The PPU write journal (ppu.c) is not linked into this harness; dma.c only
 * tags who is writing. */
uint8_t g_ppu_wlog_src;

uint8_t snes_read(Snes *snes, uint32_t adr) {
    if (snes->cpuMdr && adr == 0x807fff) return *snes->cpuMdr;
    return bus[adr & 0xffffffu];
}

void snes_write(Snes *snes, uint32_t adr, uint8_t val) {
    (void)snes;
    bus[adr & 0xffffffu] = val;
}

uint8_t snes_readBBus(Snes *snes, uint8_t adr) {
    (void)snes;
    return bbus[adr];
}

void snes_writeBBus(Snes *snes, uint8_t adr, uint8_t val) {
    (void)snes;
    bbus[adr] = val;
    bbus_writes++;
}

static void clear_bus(void) {
    memset(bus, 0, sizeof bus);
    memset(bbus, 0, sizeof bbus);
    bbus_writes = 0;
}

static int test_dma_bus_latch(void) {
    uint8_t mdr = 0x82;
    Snes snes = {.cpuMdr = &mdr};
    Dma *dma = dma_init(&snes);
    if (!dma) return 1;
    snes.dma = dma;
    dma_reset(dma);
    clear_bus();
    int failures = 0;
    for (unsigned pass = 0; pass < 2; pass++) {
        uint8_t driven = pass ? 0xb5 : 0x4d;
        bus[0x808000] = driven;
        dma_write(dma, 0x4300, 0x11);  /* decrementing A, B and B+1 */
        dma_write(dma, 0x4301, 0x26);
        dma_write(dma, 0x4302, 0x00);
        dma_write(dma, 0x4303, 0x80);
        dma_write(dma, 0x4304, 0x80);
        dma_write(dma, 0x4305, 2);
        dma_write(dma, 0x4306, 0);
        dma_startDma(dma, 1, false);
        while (dma_cycle(dma)) {}
        failures += check(mdr == driven && bbus[0x26] == driven && bbus[0x27] == driven,
                          "undriven A read must repeat the preceding DMA byte");
    }
    bbus[0x26] = 0xc3;
    dma_write(dma, 0x4300, 0x80);
    dma_write(dma, 0x4305, 1);
    dma_startDma(dma, 1, false);
    while (dma_cycle(dma)) {}
    failures += check(mdr == 0xc3 && bus[0x807ffe] == 0xc3, "B-to-A must drive the latch");
    dma_free(dma);
    return failures;
}

static int test_direct_hdma(void) {
    Snes snes = {0};
    Dma *dma = dma_init(&snes);
    int failures = 0;
    if (!dma) return 1;
    snes.dma = dma;
    dma_reset(dma);
    clear_bus();

    bus[0x808000] = 0x82; /* two lines, transfer on each line */
    bus[0x808001] = 0x11;
    bus[0x808002] = 0x22;
    bus[0x808003] = 0x00;

    dma_write(dma, 0x4300, 0x00);
    dma_write(dma, 0x4301, 0x26);
    dma_write(dma, 0x4302, 0x00);
    dma_write(dma, 0x4303, 0x80);
    dma_write(dma, 0x4304, 0x80);
    dma_startDma(dma, 0x01, true);
    dma_initHdma(dma);

    failures += check(dma->channel[0].hdmaActive, "frame init must not clear hdmaActive");
    failures += check(!dma->channel[0].terminated, "enabled channel should start active");

    dma_doHdma(dma);
    failures += check(bbus[0x26] == 0x11, "direct line 1 wrote first table byte");
    failures += check(dma->channel[0].tableAdr == 0x8002, "direct line 1 advanced table");
    failures += check(dma->channel[0].repCount == 0x81, "direct line 1 decremented repeat count");
    failures += check(dma->channel[0].doTransfer, "direct line 1 reports transfer");

    dma_doHdma(dma);
    failures += check(bbus[0x26] == 0x22, "direct line 2 wrote second table byte");
    failures += check(dma->channel[0].tableAdr == 0x8004, "direct line 2 consumed terminator");
    failures += check(dma->channel[0].repCount == 0x00, "direct line 2 loaded zero line count");
    failures += check(dma->channel[0].terminated, "direct line 2 terminates channel");
    failures += check(!dma->channel[0].doTransfer, "direct terminator reports no transfer");

    dma_doHdma(dma);
    failures += check(dma->channel[0].terminated, "zero line count terminates channel");
    failures += check(!dma->channel[0].doTransfer, "terminator reports no transfer");
    failures += check(bbus_writes == 2, "terminator does not write B-bus");

    dma_free(dma);
    return failures;
}

static int test_indirect_hdma(void) {
    Snes snes = {0};
    Dma *dma = dma_init(&snes);
    int failures = 0;
    if (!dma) return 1;
    snes.dma = dma;
    dma_reset(dma);
    clear_bus();

    bus[0x818100] = 0x81; /* one line, mode 1 transfers two bytes */
    bus[0x818101] = 0x34;
    bus[0x818102] = 0x12;
    bus[0x7e1234] = 0xaa;
    bus[0x7e1235] = 0xbb;

    dma_write(dma, 0x4310, 0x41);
    dma_write(dma, 0x4311, 0x0d);
    dma_write(dma, 0x4312, 0x00);
    dma_write(dma, 0x4313, 0x81);
    dma_write(dma, 0x4314, 0x81);
    dma_write(dma, 0x4317, 0x7e);
    dma_startDma(dma, 0x02, true);
    dma_initHdma(dma);
    dma_doHdma(dma);

    failures += check(bbus[0x0d] == 0xaa, "indirect mode wrote first byte");
    failures += check(bbus[0x0e] == 0xbb, "indirect mode wrote offset byte");
    failures += check(dma->channel[1].terminated, "indirect line consumed terminator");
    failures += check(!dma->channel[1].doTransfer, "indirect terminator reports no transfer");
    /* The final channel also reads one indirect byte after the terminator,
     * latching it as the pointer's high byte (the cleared table contains 0). */
    failures += check(dma->channel[1].size == 0, "indirect terminator latched pointer high byte");
    failures += check(dma->channel[1].tableAdr == 0x8105, "indirect table consumed terminator and pointer byte");

    dma_free(dma);
    return failures;
}

static int test_repeat_skip_hdma(void) {
    Snes snes = {0};
    Dma *dma = dma_init(&snes);
    int failures = 0;
    if (!dma) return 1;
    snes.dma = dma;
    dma_reset(dma);
    clear_bus();

    bus[0x828200] = 0x02; /* two lines, transfer only on first line */
    bus[0x828201] = 0x77;
    bus[0x828202] = 0x00;
    bus[0x828203] = 0x00;

    dma_write(dma, 0x4320, 0x00);
    dma_write(dma, 0x4321, 0x2c);
    dma_write(dma, 0x4322, 0x00);
    dma_write(dma, 0x4323, 0x82);
    dma_write(dma, 0x4324, 0x82);
    dma_startDma(dma, 0x04, true);
    dma_initHdma(dma);

    dma_doHdma(dma);
    failures += check(bbus[0x2c] == 0x77, "non-repeat descriptor transfers first line");
    failures += check(!dma->channel[2].doTransfer, "non-repeat first line arms skip");
    failures += check(dma->channel[2].repCount == 0x01, "non-repeat first line decremented count");

    dma_doHdma(dma);
    failures += check(bbus[0x2c] == 0x77, "non-repeat descriptor skips second line");
    failures += check(dma->channel[2].terminated, "non-repeat skipped line consumed terminator");
    failures += check(!dma->channel[2].doTransfer, "non-repeat terminator reports no transfer");
    failures += check(dma->channel[2].tableAdr == 0x8203, "skipped line consumed terminator only");
    failures += check(dma->channel[2].repCount == 0x00, "non-repeat second line loaded zero line count");

    dma_doHdma(dma);
    failures += check(dma->channel[2].terminated, "non-repeat terminator reached after skipped line");
    failures += check(bbus_writes == 1, "non-repeat descriptor wrote once");

    dma_free(dma);
    return failures;
}

static int test_mid_frame_enable_disable(void) {
    Snes snes = {0};
    Dma *dma = dma_init(&snes);
    int failures = 0;
    if (!dma) return 1;
    snes.dma = dma;
    dma_reset(dma);
    clear_bus();

    bus[0x838300] = 0x81;
    bus[0x838301] = 0x55;
    bus[0x838302] = 0x00;

    dma_write(dma, 0x4330, 0x00);
    dma_write(dma, 0x4331, 0x2d);
    dma_write(dma, 0x4332, 0x00);
    dma_write(dma, 0x4333, 0x83);
    dma_write(dma, 0x4334, 0x83);

    dma_startDma(dma, 0x00, true);
    dma_initHdma(dma);
    dma_startDma(dma, 0x08, true);
    dma_doHdma(dma);
    failures += check(bbus_writes == 0, "mid-frame enable spends first slot on init");
    failures += check(!dma->channel[3].terminated, "mid-frame enabled channel initializes live");
    failures += check(dma->channel[3].doTransfer, "mid-frame enabled channel arms transfer");
    failures += check(dma->channel[3].tableAdr == 0x8301, "mid-frame init loaded table header");

    dma_initHdma(dma);
    dma_doHdma(dma);
    failures += check(bbus[0x2d] == 0x55, "next frame init arms newly enabled channel");
    failures += check(bbus_writes == 1, "newly enabled channel writes after frame init");

    dma_startDma(dma, 0x00, true);
    dma_doHdma(dma);
    failures += check(bbus_writes == 1, "mid-frame disable suppresses further HDMA");
    failures += check(!dma->channel[3].hdmaActive, "mid-frame disable clears enable bit");

    dma_free(dma);
    return failures;
}

int main(void) {
    int failures = 0;
    failures += test_dma_bus_latch();
    failures += test_direct_hdma();
    failures += test_indirect_hdma();
    failures += test_repeat_skip_hdma();
    failures += test_mid_frame_enable_disable();
    if (failures) return 1;
    puts("hdma_test: ok");
    return 0;
}
