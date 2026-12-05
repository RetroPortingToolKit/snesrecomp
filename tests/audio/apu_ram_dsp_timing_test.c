/*
 * The SPC700 and the S-DSP share audio RAM, each on its own clocks. The core
 * runs an SPC700 opcode whole at its first clock; an access on cycle k of the
 * opcode must still meet the S-DSP as it is on that cycle: after the S-DSP's
 * clocks of cycles 0 .. k-1, before the one of cycle k.
 *
 * Writes are checked with the echo read: with clock 22 (which reads the echo
 * buffer's left sample) on cycle j of an opcode that writes a byte of the
 * buffer on cycle k, the S-DSP reads the old byte for j < k and the new one
 * for j >= k. Reads are checked the other way round: with clock 29 (which
 * writes the left echo sample) on cycle j, a read on cycle k sees the S-DSP's
 * byte for j < k only. There is one row per row of spc.c's kAccessCycle with
 * an access whose hardware cycle differs from the core's access number, plus
 * plain rows. The cycles are the S-SMP's documented cycle order (cycle 0 is
 * the opcode fetch), e.g. MOV !abs,A: opcode, low, high, dummy read, write 4;
 * PUSH A: opcode, dummy read, write 2, idle; TCALL: opcode, dummy read, idle,
 * push 3, push 4, idle, vector 6, 7.
 * Test memory holds SPC programs, never retail audio data.
 */
#include <stdint.h>
#include <stdlib.h>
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

enum { CODE = 0x0200, ECHO = 0x1000, DP = 0x0030 };
static unsigned g_failures;

/* One opcode at CODE with clock `clock` of the S-DSP on its cycle j; the echo buffer at `echo`, offset 0. */
static void start(Apu *apu, const uint8_t *code, int clock, int j, uint16_t echo) {
  apu_reset(apu);
  apu->romReadable = false;
  apu->cpuCyclesLeft = 0;
  memcpy(apu->ram + CODE, code, 3);
  apu->spc->pc = CODE;
  apu->spc->a = 0x40;
  DspClock *c = &apu->dsp->clk;
  c->esa = (uint8_t)(echo >> 8);
  c->echoOff = echo & 0xff;
  c->step = (uint8_t)((clock - j) & 31);
}

static void check(const char *what, int j, int got, int want) {
  if (got == want) return;
  if (g_failures++ < 20) printf("FAIL %s, clock on cycle %d: %d, want %d\n", what, j, got, want);
}

/* What the case sets up besides the code: X, Y, SP, A, and the [dp]/(Y) pointer at $20 = ECHO. */
static void setRegs(Apu *apu, uint8_t x, uint8_t y, uint8_t sp, uint8_t a) {
  apu->spc->x = x;
  apu->spc->y = y;
  apu->spc->sp = sp;
  apu->spc->a = a;
  apu->ram[0x20] = ECHO & 0xff;
  apu->ram[0x21] = ECHO >> 8;
}

/* An opcode that writes the echo word at `echo`: its low byte on cycle `lo_at`, its high byte on `hi_at` (-1: not
 * written), from `old` to `new`. */
typedef struct {
  const char *name;
  uint8_t code[3];
  uint8_t x, y, sp, a;
  uint16_t echo, old, new;
  int lo_at, hi_at, cycles;
} Case;

static const Case kCases[] = {
  { "MOV !abs,A", { 0xc5, 0x00, 0x10 }, 0, 0, 0xef, 0x40, ECHO, 0x0000, 0x0040, 4, -1, 5 },
  { "PUSH A", { 0x2d, 0, 0 }, 0, 0, 0x10, 0x40, 0x0110, 0x0000, 0x0040, 2, -1, 4 },
  { "MOV !abs+X,A", { 0xd5, 0x00, 0x10 }, 2, 0, 0xef, 0x40, ECHO + 2, 0x0000, 0x0040, 5, -1, 6 },
  { "MOV !abs+Y,A", { 0xd6, 0x00, 0x10 }, 0, 2, 0xef, 0x40, ECHO + 2, 0x0000, 0x0040, 5, -1, 6 },
  { "MOV [dp]+Y,A", { 0xd7, 0x20, 0 }, 0, 4, 0xef, 0x40, ECHO + 4, 0x0000, 0x0040, 6, -1, 7 },
  { "MOV [dp+X],A", { 0xc7, 0x1e, 0 }, 2, 0, 0xef, 0x40, ECHO, 0x0000, 0x0040, 6, -1, 7 },
  { "CALL !abs", { 0x3f, 0x00, 0x03 }, 0, 0, 0xff, 0x40, 0x01fe, 0x0000, 0x0203, 5, 4, 8 },
  { "PCALL", { 0x4f, 0x00, 0 }, 0, 0, 0xff, 0x40, 0x01fe, 0x0000, 0x0202, 4, 3, 6 },
  { "TCALL 0", { 0x01, 0, 0 }, 0, 0, 0xff, 0x40, 0x01fe, 0x0000, 0x0201, 4, 3, 8 },
  { "BRK", { 0x0f, 0, 0 }, 0, 0, 0xff, 0x40, 0x01fe, 0x0000, 0x0201, 3, 2, 8 },
  { "INCW dp", { 0x3a, DP, 0 }, 0, 0, 0xef, 0x40, DP, 0x00ff, 0x0100, 3, 5, 6 },
  { "DECW dp", { 0x1a, DP, 0 }, 0, 0, 0xef, 0x40, DP, 0x0100, 0x00ff, 3, 5, 6 },
  { "MOVW dp,YA", { 0xda, DP, 0 }, 0, 0x12, 0xef, 0x40, DP, 0x0000, 0x1240, 3, 4, 5 },
  { "INC dp+X", { 0xbb, DP - 2, 0 }, 2, 0, 0xef, 0x40, DP, 0x0000, 0x0001, 4, -1, 5 },
  { "MOV dp+X,A", { 0xd4, DP - 2, 0 }, 2, 0, 0xef, 0x40, DP, 0x0000, 0x0040, 4, -1, 5 },
  { "MOV dp+Y,X", { 0xd9, DP - 2, 0 }, 0x40, 2, 0xef, 0x40, DP, 0x0000, 0x0040, 4, -1, 5 },
  { "MOV (X),A", { 0xc6, 0, 0 }, DP, 0, 0xef, 0x40, DP, 0x0000, 0x0040, 3, -1, 4 },
  { "MOV (X)+,A", { 0xaf, 0, 0 }, DP, 0, 0xef, 0x40, DP, 0x0000, 0x0040, 3, -1, 4 },
  { "OR (X),(Y)", { 0x19, 0, 0 }, DP, 0x21, 0xef, 0x40, DP, 0x0000, ECHO >> 8, 4, -1, 5 },
  { "OR dp,dp", { 0x09, 0x21, DP }, 0, 0, 0xef, 0x40, DP, 0x0000, ECHO >> 8, 5, -1, 6 },
  { "MOV dp,dp", { 0xfa, 0x21, DP }, 0, 0, 0xef, 0x40, DP, 0x0000, ECHO >> 8, 4, -1, 5 },
  { "OR dp,#imm", { 0x18, 0x40, DP }, 0, 0, 0xef, 0x40, DP, 0x0000, 0x0040, 4, -1, 5 },
  { "MOV dp,#imm", { 0x8f, 0x40, DP }, 0, 0, 0xef, 0x40, DP, 0x0000, 0x0040, 4, -1, 5 },
  { "DBNZ dp,rel", { 0x6e, DP, 0x10 }, 0, 0, 0xef, 0x40, DP, 0x0001, 0x0000, 3, -1, 5 },
  { "TSET1 !abs", { 0x0e, DP, 0 }, 0, 0, 0xef, 0x40, DP, 0x0000, 0x0040, 5, -1, 6 },
  { "TCLR1 !abs", { 0x4e, DP, 0 }, 0, 0, 0xef, 0x40, DP, 0x0041, 0x0001, 5, -1, 6 },
  { "MOV1 m.b,C", { 0xca, DP, 0 }, 0, 0, 0xef, 0x40, DP, 0x0001, 0x0000, 5, -1, 6 },
};

/* An opcode that reads the echo word at `echo`: its low byte on cycle `lo_at`, its high byte on `hi_at` (-1: not
 * read). The S-DSP writes 0x1234 there on clock 29; `seen` says where the opcode's result shows. */
enum { SEEN_A, SEEN_PC, SEEN_YA, SEEN_Z };
typedef struct {
  const char *name;
  uint8_t code[3];
  uint8_t x, y, sp, a;
  uint16_t echo;
  int lo_at, hi_at, cycles, seen;
} ReadCase;

static const ReadCase kReads[] = {
  { "MOV A,!abs", { 0xe5, 0x00, 0x10 }, 0, 0, 0xef, 0, ECHO, 3, -1, 4, SEEN_A },
  { "MOV A,!abs+X", { 0xf5, 0x00, 0x10 }, 0, 0, 0xef, 0, ECHO, 4, -1, 5, SEEN_A },
  { "MOV A,!abs+Y", { 0xf6, 0x00, 0x10 }, 0, 0, 0xef, 0, ECHO, 4, -1, 5, SEEN_A },
  { "MOV A,dp+X", { 0xf4, DP - 2, 0 }, 2, 0, 0xef, 0, DP, 3, -1, 4, SEEN_A },
  { "MOV A,[dp+X]", { 0xe7, 0x1e, 0 }, 2, 0, 0xef, 0, ECHO, 5, -1, 6, SEEN_A },
  { "MOV A,[dp]+Y", { 0xf7, 0x20, 0 }, 0, 0, 0xef, 0, ECHO, 5, -1, 6, SEEN_A },
  { "MOV A,(X)", { 0xe6, 0, 0 }, DP, 0, 0xef, 0, DP, 2, -1, 3, SEEN_A },
  { "MOV A,(X)+", { 0xbf, 0, 0 }, DP, 0, 0xef, 0, DP, 2, -1, 4, SEEN_A },
  { "POP A", { 0xae, 0, 0 }, 0, 0, 0x2f, 0, 0x0130, 3, -1, 4, SEEN_A },
  { "MOVW YA,dp", { 0xba, DP, 0 }, 0, 0, 0xef, 0, DP, 2, 4, 5, SEEN_YA },
  { "CMPW YA,dp", { 0x5a, DP, 0 }, 0, 0x12, 0xef, 0x34, DP, -1, 3, 4, SEEN_Z },
  { "RET", { 0x6f, 0, 0 }, 0, 0, 0x2d, 0, 0x012e, 3, 4, 5, SEEN_PC },
  { "RETI", { 0x7f, 0, 0 }, 0, 0, 0x2c, 0, 0x012e, 4, 5, 6, SEEN_PC },
  { "JMP [!abs+X]", { 0x1f, 0x00, 0x10 }, 0, 0, 0xef, 0, ECHO, 4, 5, 6, SEEN_PC },
  { "TCALL 0", { 0x01, 0, 0 }, 0, 0, 0xef, 0, 0xffde, 6, 7, 8, SEEN_PC },
  { "BRK", { 0x0f, 0, 0 }, 0, 0, 0xef, 0, 0xffde, 6, 7, 8, SEEN_PC },
};

int main(void) {
  if (!dsp_perClock()) { puts("per-clock S-DSP off: skipped"); return 0; }
  const char *ac = getenv("SNESRECOMP_SPC_ACCESS_CYCLES");
  if (ac && ac[0] == '0') { puts("access-cycle timing off: skipped"); return 0; }
  Apu *apu = apu_init();
  for (size_t n = 0; n < sizeof(kCases) / sizeof(kCases[0]); n++) {
    const Case *t = &kCases[n];
    for (int j = 0; j < t->cycles; j++) {
      start(apu, t->code, 22, j, t->echo);
      setRegs(apu, t->x, t->y, t->sp, t->a);
      apu->ram[t->echo] = (uint8_t)t->old;
      apu->ram[t->echo + 1] = (uint8_t)(t->old >> 8);
      for (int i = 0; i < t->cycles; i++) apu_cycle(apu);
      int lo = j >= t->lo_at ? t->new & 0xff : t->old & 0xff;
      int hi = t->hi_at >= 0 && j >= t->hi_at ? t->new >> 8 : t->old >> 8;
      DspClock *c = &apu->dsp->clk;
      check(t->name, j, c->echoHist[c->echoHistPos][0], (int16_t)(lo | hi << 8) >> 1);
      check(t->name, j, apu->ram[t->echo] | apu->ram[t->echo + 1] << 8, t->new);
    }
  }
  for (size_t n = 0; n < sizeof(kReads) / sizeof(kReads[0]); n++) {
    const ReadCase *t = &kReads[n];
    for (int j = 0; j < t->cycles; j++) {
      start(apu, t->code, 29, j, t->echo);
      setRegs(apu, t->x, t->y, t->sp, t->a);
      if (t->seen == SEEN_Z) apu->ram[t->echo] = 0x34;  /* the low byte matches either way */
      DspClock *c = &apu->dsp->clk;
      c->echoPtr = t->echo;
      c->echoOn = true;
      c->echoOut[0] = 0x1234;
      c->regs[0x6c] = 0x00;   /* FLG: echo writes on */
      for (int i = 0; i < t->cycles; i++) apu_cycle(apu);
      int lo = t->lo_at < 0 ? 0x34 : j < t->lo_at ? 0x34 : 0x00;
      int hi = t->hi_at >= 0 && j < t->hi_at ? 0x12 : 0x00;
      switch (t->seen) {
        case SEEN_A: check(t->name, j, apu->spc->a, lo); break;
        case SEEN_YA: check(t->name, j, apu->spc->a | apu->spc->y << 8, lo | hi << 8); break;
        case SEEN_PC: check(t->name, j, apu->spc->pc, lo | hi << 8); break;
        case SEEN_Z: check(t->name, j, apu->spc->z, (lo | hi << 8) == 0x1234); break;
      }
    }
  }
  /* INCW reads its high byte on cycle 4, after writing the low byte on 3: with the S-DSP's 0x1234 written on
   * cycle j, the word ends as each of these. */
  static const uint16_t kIncw[6] = { 0x1235, 0x1235, 0x1201, 0x1234, 0x0034, 0x1234 };
  for (int j = 0; j < 6; j++) {
    static const uint8_t incw[] = { 0x3a, DP, 0 };
    start(apu, incw, 29, j, DP);
    DspClock *c = &apu->dsp->clk;
    c->echoPtr = DP;
    c->echoOn = true;
    c->echoOut[0] = 0x1234;
    c->regs[0x6c] = 0x00;
    for (int i = 0; i < 6; i++) apu_cycle(apu);
    check("INCW dp read", j, apu->ram[DP] | apu->ram[DP + 1] << 8, kIncw[j]);
  }
  apu_free(apu);
  if (g_failures) { printf("%u failures\n", g_failures); return 1; }
  puts("SPC700 / S-DSP shared RAM at the access cycle PASS");
  return 0;
}
