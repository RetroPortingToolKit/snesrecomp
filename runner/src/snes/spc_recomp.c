/* SPC700 sound-driver recompiler runtime (docs/SPC_RECOMP.md).
 *
 * Compiled only with -DSNESRECOMP_SPC_RECOMP=ON. Without a generated driver
 * file (SNESRECOMP_SPC_RECOMP_GEN=0) the runtime still offers capture, and
 * every instruction runs in the interpreter.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "spc_recomp.h"
#include "dsp.h"

#ifndef SNESRECOMP_SPC_RECOMP_GEN
#define SNESRECOMP_SPC_RECOMP_GEN 0
#endif

int g_spcr_enabled = -1;
int g_spcr_capture = 0;

static uint64_t s_compiled, s_compiled_probes, s_probe_unknown;
static char s_capture_dir[1024];
/* Capture: which ARAM addresses the interpreter executed an instruction at,
 * and the opcode it last found there. */
static uint8_t s_exec[0x10000], s_exec_op[0x10000];
static const Apu *s_capture_apu;
static bool s_reported;

uint64_t spcr_compiled_instructions(void) { return s_compiled; }
uint64_t spcr_compiled_probes(void) { return s_compiled_probes; }

#if !SNESRECOMP_SPC_RECOMP_GEN
int spcr_gen_run(Spc *spc) { (void)spc; return 0; }
int spcr_gen_probe(const Spc *spc) { (void)spc; return SPCR_PROBE_UNKNOWN; }
const char *const spcr_gen_images[] = { 0 };
const unsigned spcr_gen_image_count = 0;
const unsigned spcr_gen_case_count = 0;
#endif

static void spcr_exit(void) {
  if (g_spcr_capture) spcr_capture_flush();
  if (s_reported) return;
  s_reported = true;
  if (!g_spcr_enabled && !g_spcr_capture) return;
  fprintf(stdout, "{\"snesrecomp_spc_recomp\":{\"enabled\":%s,\"images\":%u,\"cases\":%u,"
          "\"compiled_instructions\":%llu,\"compiled_probes\":%llu,\"probe_fallbacks\":%llu,"
          "\"capture\":%s}}\n",
          g_spcr_enabled > 0 ? "true" : "false", spcr_gen_image_count, spcr_gen_case_count,
          (unsigned long long)s_compiled, (unsigned long long)s_compiled_probes,
          (unsigned long long)s_probe_unknown, g_spcr_capture ? "true" : "false");
  fflush(stdout);
}

void spcr_init(void) {
  if (g_spcr_enabled >= 0) return;
  const char *e = getenv("SNESRECOMP_SPC_RECOMP");
  g_spcr_enabled = !(e && e[0] == '0');
  if (!spcr_gen_case_count) g_spcr_enabled = 0;
  e = getenv("SNESRECOMP_SPC_CAPTURE");
  if (e && *e) {
    snprintf(s_capture_dir, sizeof s_capture_dir, "%s", e);
    g_spcr_capture = 1;
    /* A capture records what the interpreter runs; with compiled cases on,
     * the instructions they cover would be missing from it. */
    g_spcr_enabled = 0;
  }
  atexit(spcr_exit);
}

int spcr_run(Spc *spc) {
  /* The per-clock S-DSP is stepped at each bus access: leave it to spc.c. */
  if (dsp_usesClock(spc->apu->dsp)) return 0;
  int c = spcr_gen_run(spc);
  if (c) s_compiled++;
  return c;
}

int spcr_probe(const Spc *spc) {
  int r = spcr_gen_probe(spc);
  if (r == SPCR_PROBE_UNKNOWN) s_probe_unknown++;
  else s_compiled_probes++;
  return r;
}

void spcr_note_exec(const Spc *spc, uint16_t pc, uint8_t op) {
  s_capture_apu = spc->apu;
  s_exec[pc] = 1;
  s_exec_op[pc] = op;
}

/* File: "SPCCAP1\n", 64 KiB ARAM, 64 KiB executed flags, 64 KiB last
 * executed opcode. Named by an FNV-1a hash of the executed addresses and
 * their current opcode bytes, so a driver captured twice gets one name. */
void spcr_capture_flush(void) {
  if (!g_spcr_capture || !s_capture_apu) return;
  uint64_t h = 0xcbf29ce484222325ull;
  for (unsigned a = 0; a < 0x10000; a++) {
    if (!s_exec[a]) continue;
    const uint8_t k[3] = { (uint8_t)a, (uint8_t)(a >> 8), s_capture_apu->ram[a] };
    for (int i = 0; i < 3; i++) { h ^= k[i]; h *= 0x100000001b3ull; }
  }
  char path[1200];
  snprintf(path, sizeof path, "%s/spccap-%016llx.bin", s_capture_dir, (unsigned long long)h);
  FILE *f = fopen(path, "wb");
  if (!f) { fprintf(stderr, "[spc_recomp] cannot write %s\n", path); return; }
  fwrite("SPCCAP1\n", 1, 8, f);
  fwrite(s_capture_apu->ram, 1, 0x10000, f);
  fwrite(s_exec, 1, sizeof s_exec, f);
  fwrite(s_exec_op, 1, sizeof s_exec_op, f);
  fclose(f);
  fprintf(stderr, "[spc_recomp] capture written: %s\n", path);
}
