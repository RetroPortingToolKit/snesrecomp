/*
 * The SPC700 and the S-DSP share audio RAM, each on its own clocks. The core
 * runs an SPC700 opcode whole at its first clock; an access on cycle k of the
 * opcode must still meet the S-DSP as it is on that cycle: after the S-DSP's
 * clocks of cycles 0 .. k-1, before the one of cycle k.
 *
 * Checked with the echo read (clock 22 reads the echo buffer's left sample):
 * MOV !abs,A writes on cycle 4 (opcode, low, high, dummy read, write). With
 * clock 22 on cycle j of that opcode, the S-DSP reads the old byte for j < 4
 * and the new one for j >= 4. And the other way round: MOV A,!abs reads on
 * cycle 3, so the S-DSP's echo write of clock 29 shows for j < 3 only.
 * Test memory holds SPC programs, never retail audio data.
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "snes/apu.h"
#include "snes/dsp.h"
#include "snes/dsp_shadow.h"
#include "snes/snes.h"
#include "snes/spc.h"

Snes *g_snes;
uint64_t g_apu_timer0_total_ticks;
int snes_frame_counter;
void RtlApuLock(void) {}
void RtlApuUnlock(void) {}

void cpu_saveload(Cpu *cpu, SaveLoadInfo *sli) { (void)cpu; (void)sli; }
void ppu_saveload(Ppu *ppu, SaveLoadInfo *sli) { (void)ppu; (void)sli; }
void dma_saveload(Dma *dma, SaveLoadInfo *sli) { (void)dma; (void)sli; }
void cart_saveload(Cart *cart, SaveLoadInfo *sli) { (void)cart; (void)sli; }
void audio_trace_on_cpu_port_apply(uint8_t port, uint8_t value) { (void)port; (void)value; }
void audio_trace_on_spc_port_read(uint8_t port, uint8_t value) { (void)port; (void)value; }
void audio_trace_on_spc_port_write(uint8_t port, uint8_t value) { (void)port; (void)value; }
void audio_trace_on_sample(int16_t left, int16_t right, int dropped, uint32_t ring_fill) {
  (void)left; (void)right; (void)dropped; (void)ring_fill;
}
void audio_trace_on_reg_write(uint8_t address, uint8_t value) { (void)address; (void)value; }
void audio_trace_on_consume(uint64_t read_index, uint32_t count, uint32_t available_after) {
  (void)read_index; (void)count; (void)available_after;
}
void audio_trace_on_faithful_div(double divergence) { (void)divergence; }
void audio_trace_on_brr_compare(uint16_t block, uint8_t header, uint8_t sample,
                                int canon, int reference, int old, int older) {
  (void)block; (void)header; (void)sample; (void)canon; (void)reference; (void)old; (void)older;
}
void audio_trace_on_echo_div(double divergence) { (void)divergence; }
DspShadow *dsp_shadow_create(void) { return NULL; }
void dsp_shadow_free(DspShadow *shadow) { (void)shadow; }
void dsp_shadow_process(DspShadow *shadow, Dsp *dsp, int canonical_left, int canonical_right,
                        int *out_left, int *out_right) {
  (void)shadow; (void)dsp;
  *out_left = canonical_left;
  *out_right = canonical_right;
}

enum { CODE = 0x0200, ECHO = 0x1000, OPCODE_CYCLES = 5 };
static unsigned g_failures;

/* One opcode at CODE with clock `clock` of the S-DSP on its cycle j; the echo buffer at ECHO, offset 0. */
static void start(Apu *apu, const uint8_t *code, int clock, int j) {
  apu_reset(apu);
  apu->romReadable = false;
  apu->cpuCyclesLeft = 0;
  memcpy(apu->ram + CODE, code, 3);
  apu->spc->pc = CODE;
  apu->spc->a = 0x40;
  DspClock *c = &apu->dsp->clk;
  c->esa = ECHO >> 8;
  c->echoOff = 0;
  c->step = (uint8_t)((clock - j) & 31);
}

static void check(const char *what, int j, int got, int want) {
  if (got == want) return;
  if (g_failures++ < 8) printf("FAIL %s, clock on cycle %d: %d, want %d\n", what, j, got, want);
}

int main(void) {
  if (!dsp_perClock()) { puts("per-clock S-DSP off: skipped"); return 0; }
  Apu *apu = apu_init();
  for (int j = 0; j < OPCODE_CYCLES; j++) {
    /* MOV !$1000,A: the S-DSP's echo read on clock 22 sees the byte only from the write's cycle on. */
    static const uint8_t store[] = { 0xc5, ECHO & 0xff, ECHO >> 8 };
    start(apu, store, 22, j);
    for (int i = 0; i < OPCODE_CYCLES; i++) apu_cycle(apu);
    DspClock *c = &apu->dsp->clk;
    check("S-DSP read after an SPC write", j, c->echoHist[c->echoHistPos][0], j >= 4 ? 0x40 >> 1 : 0);
    if (apu->ram[ECHO] != 0x40) check("SPC write", j, apu->ram[ECHO], 0x40);

    /* MOV A,!$1000 (4 cycles, read on cycle 3): the S-DSP's echo write on clock 29 shows only before it. */
    static const uint8_t load[] = { 0xe5, ECHO & 0xff, ECHO >> 8 };
    start(apu, load, 29, j);
    apu->dsp->clk.echoPtr = ECHO;
    apu->dsp->clk.echoOn = true;
    apu->dsp->clk.echoOut[0] = 0x1234;
    apu->dsp->clk.regs[0x6c] = 0x00;   /* FLG: echo writes on */
    for (int i = 0; i < 4; i++) apu_cycle(apu);
    check("SPC read after an S-DSP write", j, apu->spc->a, j < 3 ? 0x34 : 0x00);
  }
  apu_free(apu);
  if (g_failures) { printf("%u failures\n", g_failures); return 1; }
  puts("SPC700 / S-DSP shared RAM at the access cycle PASS");
  return 0;
}
