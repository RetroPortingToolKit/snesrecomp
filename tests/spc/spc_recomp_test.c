/*
 * SPC700 recompiler against the interpreter on a whole program
 * (docs/SPC_RECOMP.md). No ROM: the program and its translation are in
 * spc_recomp_test_gen.c (tests/spc/make_spc_recomp_test.py).
 *
 * Two APUs run the same program from the same state, one with compiled cases
 * off (the interpreter alone), one with them on. The CPU side queues port
 * writes on exact cycles and runs the APUs through apu_runThroughCycle, so
 * the port-access hold and its probe run too. After every slice the whole
 * APU, SPC and S-DSP state must match. The program rewrites one of its own
 * operands, so the byte check must send that instruction to the interpreter.
 */
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "snes/apu.h"
#include "snes/dsp.h"
#include "snes/dsp_shadow.h"
#include "snes/snes.h"
#include "snes/spc.h"
#include "snes/spc_recomp.h"

Snes *g_snes;
uint64_t g_apu_timer0_total_ticks;
int snes_frame_counter;
void cpu_saveload(Cpu *cpu, SaveLoadInfo *sli) { (void)cpu; (void)sli; }
void ppu_saveload(Ppu *ppu, SaveLoadInfo *sli) { (void)ppu; (void)sli; }
void dma_saveload(Dma *dma, SaveLoadInfo *sli) { (void)dma; (void)sli; }
void cart_saveload(Cart *cart, SaveLoadInfo *sli) { (void)cart; (void)sli; }
void audio_trace_on_cpu_port_apply(uint8_t p, uint8_t v) { (void)p; (void)v; }
void audio_trace_on_spc_port_read(uint8_t p, uint8_t v) { (void)p; (void)v; }
void audio_trace_on_spc_port_write(uint8_t p, uint8_t v) { (void)p; (void)v; }
void audio_trace_on_sample(int16_t l, int16_t r, int d, uint32_t f) { (void)l; (void)r; (void)d; (void)f; }
void audio_trace_on_reg_write(uint8_t a, uint8_t v) { (void)a; (void)v; }
void audio_trace_on_consume(uint64_t r, uint32_t c, uint32_t a) { (void)r; (void)c; (void)a; }
void audio_trace_on_faithful_div(double d) { (void)d; }
void audio_trace_on_brr_compare(uint16_t b, uint8_t h, uint8_t s, int c, int r, int o, int p) {
  (void)b; (void)h; (void)s; (void)c; (void)r; (void)o; (void)p;
}
void audio_trace_on_echo_div(double d) { (void)d; }
DspShadow *dsp_shadow_create(void) { return NULL; }
void dsp_shadow_free(DspShadow *shadow) { (void)shadow; }
void dsp_shadow_process(DspShadow *shadow, Dsp *dsp, int cl, int cr, int *ol, int *or_) {
  (void)shadow; (void)dsp; *ol = cl; *or_ = cr;
}

extern const unsigned short spcr_test_org;
extern const unsigned spcr_test_size;
extern const unsigned char spcr_test_program[];

static uint32_t rng = 0x5bd1e995u;
static uint32_t rnd(void) { rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5; return rng; }

static void same(const Apu *a, const Apu *b, unsigned step) {
  const char *what = NULL;
  if (memcmp(a->ram, b->ram, offsetof(Apu, pad) + 6u - offsetof(Apu, ram))) what = "APU RAM/ports/timers";
  else if (memcmp(&a->spc->a, &b->spc->a, sizeof(Spc) - offsetof(Spc, a))) what = "SPC state";
  else if (memcmp(a->dsp->ram, b->dsp->ram, sizeof(Dsp) - offsetof(Dsp, ram))) what = "S-DSP state";
  else if (memcmp(a->portQueue, b->portQueue, sizeof(Apu) - offsetof(Apu, portQueue))) what = "port queue/clock";
  if (!what) return;
  fprintf(stderr, "FAIL step %u: %s differs (pc %04x vs %04x)\n", step, what, a->spc->pc, b->spc->pc);
  exit(1);
}

static void load(Apu *apu) {
  apu_reset(apu);
  memcpy(&apu->ram[spcr_test_org], spcr_test_program, spcr_test_size);
  apu->spc->pc = spcr_test_org;
}

int main(void) {
  Apu *ref = apu_init(), *rec = apu_init();
  load(ref);
  load(rec);
  uint64_t compiled_before = spcr_compiled_instructions(), fallback = 0;
  for (unsigned step = 0; step < 20000; step++) {
    /* A CPU write to a port lands on an exact SPC cycle a little ahead. */
    if (rnd() % 3 == 0) {
      uint8_t port = rnd() & 1, val = (uint8_t)rnd();
      uint64_t at = ref->portClock + rnd() % 40;
      apu_enqueuePortWriteAt(ref, port, val, at);
      apu_enqueuePortWriteAt(rec, port, val, at);
    }
    uint64_t last = ref->portClock + 1 + rnd() % 64;
    g_spcr_enabled = 0;
    apu_runThroughCycle(ref, last, 100000);
    g_spcr_enabled = 1;
    uint64_t interp = spc_interpreted_instructions();
    apu_runThroughCycle(rec, last, 100000);
    fallback += spc_interpreted_instructions() - interp;
    same(ref, rec, step);
  }
  uint64_t compiled = spcr_compiled_instructions() - compiled_before;
  printf("spc_recomp_test: %llu compiled instructions, %llu interpreted (rewritten operand), "
         "%llu compiled probes, state identical\n", (unsigned long long)compiled,
         (unsigned long long)fallback, (unsigned long long)spcr_compiled_probes());
  /* The rewritten `mov y,#imm` matches its compiled bytes only when the
   * counter wraps to 0, so the interpreter must have run it. */
  if (compiled < 10000 || !spcr_compiled_probes() || !fallback || fallback * 10 > compiled) {
    fprintf(stderr, "FAIL: the compiled program did not run\n");
    return 1;
  }
  return 0;
}
