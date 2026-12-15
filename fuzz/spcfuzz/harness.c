/* SPC700 single-instruction differential fuzzer harness (docs/SPC_RECOMP.md).
 *
 * Every case is one instruction compiled by tools/spcrecomp/spcrecomp.py.
 * Two APUs are built from the case's seed; one runs the instruction through
 * spc_runOpcode with the recompiler off (the interpreter), the other through
 * spc_runOpcode with the case installed as the compiled driver. Then the
 * harness compares the cycle count, every Spc field, ARAM, the I/O registers,
 * timers, port queue and clock, the whole S-DSP state, and the ordered list of
 * writes and I/O/IPL-ROM reads with the cycle each landed on. The compiled
 * port probe is compared with spc_probePortCycle's dry run the same way.
 *
 * spc.c and the case files are compiled with apu_cpuRead/apu_cpuWrite renamed
 * to the logging wrappers below; apu.c keeps the real ones.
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
#include "spcfuzz.h"

/* ---- host seams (as tests/spc/spc_div_addw_test.c) ---- */
Snes *g_snes;
uint64_t g_apu_timer0_total_ticks;
int snes_frame_counter;
void cpu_saveload(Cpu *cpu, SaveLoadInfo *sli) { (void)cpu; (void)sli; }
void ppu_saveload(Ppu *ppu, SaveLoadInfo *sli) { (void)ppu; (void)sli; }
void dma_saveload(Dma *dma, SaveLoadInfo *sli) { (void)dma; (void)sli; }
void cart_saveload(Cart *cart, SaveLoadInfo *sli) { (void)cart; (void)sli; }
void audio_trace_on_cpu_port_apply(uint8_t port, uint8_t value) { (void)port; (void)value; }
void audio_trace_on_spc_port_read(uint8_t port, uint8_t value) { (void)port; (void)value; }
void audio_trace_on_spc_port_write(uint8_t port, uint8_t value) { (void)port; (void)value; }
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

/* ---- the recompiler runtime, with the case under test as the driver ---- */
int g_spcr_enabled = 0;
int g_spcr_capture = 0;
static const SpcFuzzCase *s_case;
static int s_ran, s_probed;
void spcr_init(void) {}
void spcr_note_exec(const Spc *spc, uint16_t pc, uint8_t op) { (void)spc; (void)pc; (void)op; }
int spcr_run(Spc *spc) {
  if (dsp_usesClock(spc->apu->dsp)) return 0;   /* as spc_recomp.c */
  int c = s_case->run(spc);
  if (c) s_ran++;
  return c;
}
int spcr_probe(const Spc *spc) {
  int r = s_case->probe(spc);
  if (r != SPCR_PROBE_UNKNOWN) s_probed++;
  return r;
}

/* ---- access log ---- */
typedef struct { char rw; uint16_t adr; uint8_t val, cyc; } Acc;
typedef struct { Acc a[64]; int n; } Log;
static Log *s_log;
static const Spc *s_logspc;
static int plain(uint16_t adr) { return (adr & 0xfff0) != 0x00f0 && adr < 0xffc0; }
static void note(char rw, uint16_t adr, uint8_t val, uint8_t cyc) {
  if (!s_log || (rw == 'R' && plain(adr))) return;   /* plain reads: results compare them */
  if (s_log->n < 64) s_log->a[s_log->n++] = (Acc){ rw, adr, val, cyc };
}
uint8_t fz_cpuRead(Apu *apu, uint16_t adr) {
  uint8_t v = apu_cpuRead(apu, adr);
  if (!apu->spc->dry) note('R', adr, v, s_logspc ? s_logspc->accessCycle : 0);
  return v;
}
void fz_cpuWrite(Apu *apu, uint16_t adr, uint8_t val) {
  note('W', adr, val, apu->spc->accessCycle);
  apu_cpuWrite(apu, adr, val);
}
void spcfuzz_hook_write(uint16_t adr, uint8_t val, uint8_t cyc) { note('W', adr, val, cyc); }

/* ---- state from a seed ---- */
static uint64_t rs;
static uint32_t rnd(void) {
  rs ^= rs << 13; rs ^= rs >> 7; rs ^= rs << 17;
  return (uint32_t)(rs >> 16);
}

static void setup(Apu *apu, const SpcFuzzCase *c, uint32_t seed) {
  rs = 0x9e3779b97f4a7c15ull ^ ((uint64_t)seed * 0x2545f4914f6cdd1dull);
  for (int i = 0; i < 4; i++) rnd();
  apu_reset(apu);
  for (unsigned a = 0; a < 0x10000; a++) apu->ram[a] = (uint8_t)rnd();
  for (int i = 0; i < 3; i++) apu->ram[(uint16_t)(c->pc + i)] = c->bytes[i];
  Spc *s = apu->spc;
  s->a = (uint8_t)rnd(); s->x = (uint8_t)rnd(); s->y = (uint8_t)rnd(); s->sp = (uint8_t)rnd();
  /* Index registers that land the operand on the I/O page now and then. */
  if (rnd() % 4 == 0) s->x = (uint8_t)(0xf0 + rnd() % 16 - c->bytes[1]);
  if (rnd() % 4 == 0) s->y = (uint8_t)(0xf0 + rnd() % 16 - c->bytes[1]);
  uint8_t f = (uint8_t)rnd();
  s->n = f & 0x80; s->v = f & 0x40; s->p = f & 0x20; s->b = f & 0x10;
  s->h = f & 8; s->i = f & 4; s->z = f & 2; s->c = f & 1;
  if (rnd() % 3 == 0) s->p = false;
  s->pc = c->pc;
  s->stopped = false;
  apu->romReadable = rnd() & 1;
  apu->dspAdr = (uint8_t)rnd();
  apu->cycles = rnd();
  for (int i = 0; i < 4; i++) { apu->inPorts[i] = (uint8_t)rnd(); apu->outPorts[i] = (uint8_t)rnd(); }
  apu->inPorts[4] = (uint8_t)rnd(); apu->inPorts[5] = (uint8_t)rnd();
  for (int i = 0; i < 3; i++) {
    apu->timer[i].enabled = rnd() & 1;
    apu->timer[i].target = (uint8_t)rnd();
    apu->timer[i].divider = (uint8_t)rnd();
    apu->timer[i].counter = rnd() & 15;
    apu->timer[i].cycles = (uint8_t)(1 + rnd() % (i == 2 ? 16 : 128));
    apu->timerAhead[i] = 0;
  }
  apu->dspAhead = 0;
  apu->portClock = rnd();
  apu->portQHead = apu->portQTail = 0;
  unsigned q = rnd() % 4;
  uint64_t at = apu->portClock;
  for (unsigned i = 0; i < q; i++) {
    at += rnd() % 5;
    ApuPortWrite *w = &apu->portQueue[apu->portQTail++ & (APU_PORT_QUEUE_LEN - 1u)];
    w->target_cycle = at; w->port = rnd() & 3; w->val = (uint8_t)rnd();
  }
  apu->holdActive = false;
  apu->held = false;
  apu->cpuCyclesLeft = 0;
}

static int diff(const void *a, const void *b, size_t n, const char *what, char *msg, size_t cap) {
  if (!memcmp(a, b, n)) return 0;
  size_t i = 0;
  while (((const uint8_t *)a)[i] == ((const uint8_t *)b)[i]) i++;
  snprintf(msg, cap, "%s[+%zu] interp=%02x recomp=%02x", what, i,
           ((const uint8_t *)a)[i], ((const uint8_t *)b)[i]);
  return 1;
}

static const char *const kSpcField[] = {
  "a", "x", "y", "sp", "pc", "c", "z", "v", "n", "i", "h", "p", "b", "stopped",
  "cyclesUsed", "busIdx", "opPc", "op", "accessCycle", "dry", "dryLastPort" };

static int check_spc(const Spc *a, const Spc *b, char *msg, size_t cap) {
#define F(name) if (a->name != b->name) { snprintf(msg, cap, "Spc.%s interp=%x recomp=%x", #name, \
    (unsigned)a->name, (unsigned)b->name); return 1; }
  F(a) F(x) F(y) F(sp) F(pc) F(c) F(z) F(v) F(n) F(i) F(h) F(p) F(b) F(stopped)
  F(cyclesUsed) F(busIdx) F(opPc) F(op) F(accessCycle) F(dry) F(dryLastPort)
#undef F
  (void)kSpcField;
  return 0;
}

int main(int argc, char **argv) {
  int verbose = argc > 1 && !strcmp(argv[1], "-v");
  unsigned fails = 0, probes = 0, refused = 0;
  Apu *A = apu_init(), *B = apu_init();
  static Log la, lb;
  for (unsigned k = 0; k < spcfuzz_case_count; k++) {
    const SpcFuzzCase *c = &spcfuzz_cases[k];
    s_case = c;
    char msg[256] = "";
    int bad = 0;

    /* Probe first: a dry run leaves the state as it was. */
    setup(A, c, c->seed); setup(B, c, c->seed);
    g_spcr_enabled = 0;
    int pa = spc_probePortCycle(A->spc);
    g_spcr_enabled = 1;
    s_probed = 0;
    int pb = spc_probePortCycle(B->spc);
    if (s_probed) {
      probes++;
      if (pa != pb) { snprintf(msg, sizeof msg, "probe interp=%d recomp=%d", pa, pb); bad = 1; }
    }

    setup(A, c, c->seed); setup(B, c, c->seed);
    la.n = lb.n = 0;
    g_spcr_enabled = 0;
    s_log = &la; s_logspc = A->spc;
    int ca = spc_runOpcode(A->spc);
    g_spcr_enabled = 1;
    s_ran = 0;
    s_log = &lb; s_logspc = B->spc;
    int cb = spc_runOpcode(B->spc);
    s_log = NULL;
    if (!s_ran) { refused++; snprintf(msg, sizeof msg, "compiled case refused the instruction"); bad = 1; }
    if (!bad && ca != cb) { snprintf(msg, sizeof msg, "cycles interp=%d recomp=%d", ca, cb); bad = 1; }
    if (!bad) bad = check_spc(A->spc, B->spc, msg, sizeof msg);
    if (!bad) bad = diff(A->ram, B->ram, sizeof A->ram, "ARAM", msg, sizeof msg);
    if (!bad) bad = diff(&A->romReadable, &B->romReadable,
                         offsetof(Apu, pad) + 6 - offsetof(Apu, romReadable), "io/timers", msg, sizeof msg);
    if (!bad) bad = diff(A->portQueue, B->portQueue, sizeof(Apu) - offsetof(Apu, portQueue),
                         "port queue/clock/ahead", msg, sizeof msg);
    if (!bad) bad = diff(A->dsp->ram, B->dsp->ram, sizeof(Dsp) - offsetof(Dsp, ram), "S-DSP", msg, sizeof msg);
    if (!bad && (la.n != lb.n || memcmp(la.a, lb.a, sizeof(Acc) * (size_t)la.n))) {
      int i = 0;
      while (i < la.n && i < lb.n && !memcmp(&la.a[i], &lb.a[i], sizeof(Acc))) i++;
      snprintf(msg, sizeof msg, "access %d: interp %c%04x=%02x@%d recomp %c%04x=%02x@%d (counts %d/%d)", i,
               i < la.n ? la.a[i].rw : '-', i < la.n ? la.a[i].adr : 0, i < la.n ? la.a[i].val : 0,
               i < la.n ? la.a[i].cyc : 0, i < lb.n ? lb.a[i].rw : '-', i < lb.n ? lb.a[i].adr : 0,
               i < lb.n ? lb.a[i].val : 0, i < lb.n ? lb.a[i].cyc : 0, la.n, lb.n);
      bad = 1;
    }
    if (bad) {
      fails++;
      printf("MISMATCH case=%u op=%02x bytes=%02x %02x %02x pc=%04x seed=%u: %s\n", c->index, c->bytes[0],
             c->bytes[0], c->bytes[1], c->bytes[2], c->pc, c->seed, msg);
    } else if (verbose) {
      printf("ok case=%u op=%02x\n", c->index, c->bytes[0]);
    }
  }
  printf("spcfuzz: %u cases, %u mismatches, %u compiled probes compared, %u refused\n",
         spcfuzz_case_count, fails, probes, refused);
  return fails ? 1 : 0;
}
