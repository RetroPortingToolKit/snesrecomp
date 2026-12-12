/* SPC700 sound-driver recompiler: runtime contract (docs/SPC_RECOMP.md).
 *
 * tools/spcrecomp/spcrecomp.py turns captured ARAM images into C: one switch
 * case per instruction start that the interpreter executed. A case runs only
 * when the instruction's bytes in ARAM still equal the bytes it was compiled
 * from (checked before any side effect), so any upload, self-modification or
 * echo write simply sends that instruction back to the interpreter. The
 * interpreter (spc.c) stays the reference and handles every PC without a case.
 *
 * Generated code includes this header. Every helper here mirrors what
 * spc_read/spc_write in spc.c do for the same access, minus the work that is
 * constant for a known instruction: opcode/operand fetches, the
 * cycle-of-access table lookup and the bus switch for plain RAM.
 */
#ifndef SPC_RECOMP_H
#define SPC_RECOMP_H

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "spc.h"
#include "apu.h"

#ifndef SNESRECOMP_SPC_RECOMP
#define SNESRECOMP_SPC_RECOMP 0
#endif

/* Returned by a compiled probe that cannot decide without the interpreter. */
#define SPCR_PROBE_UNKNOWN (-2)

/* --- runtime API (spc_recomp.c) ------------------------------------------ */

/* > 0 when compiled cases may run (SNESRECOMP_SPC_RECOMP, default 1 when the
 * build carries the runtime), 0 when off, < 0 before the first query. */
extern int g_spcr_enabled;
/* SNESRECOMP_SPC_CAPTURE=<dir>: record executed instruction starts. */
extern int g_spcr_capture;
void spcr_init(void);
/* Run the instruction at spc->pc if a compiled case covers it: its cycle
 * count, or 0 to have the interpreter run it. */
int spcr_run(Spc *spc);
/* spc_probePortCycle's answer for the instruction at spc->pc, or
 * SPCR_PROBE_UNKNOWN. */
int spcr_probe(const Spc *spc);
/* Capture: the interpreter is about to execute `op` at `pc`. */
void spcr_note_exec(const Spc *spc, uint16_t pc, uint8_t op);
/* Write the capture now (also done at exit). */
void spcr_capture_flush(void);
uint64_t spcr_compiled_instructions(void);
uint64_t spcr_compiled_probes(void);

/* Implemented by the generated file (or the empty stub in spc_recomp.c). */
int spcr_gen_run(Spc *spc);
int spcr_gen_probe(const Spc *spc);
extern const char *const spcr_gen_images[];
extern const unsigned spcr_gen_image_count;
extern const unsigned spcr_gen_case_count;

/* --- helpers for generated code ------------------------------------------ */

#if defined(__GNUC__) || defined(__clang__)
#define SPCR_INLINE static inline __attribute__((always_inline))
#else
#define SPCR_INLINE static __forceinline
#endif

/* Builds that count or trace every SPC access (apu.c's diagnostics) send
 * plain RAM through apu_cpuRead/apu_cpuWrite as well. */
#ifndef SNESRECOMP_TRACE
#define SNESRECOMP_TRACE 0
#endif
#ifndef SNESRECOMP_SPC_DIAGNOSTICS
#define SNESRECOMP_SPC_DIAGNOSTICS SNESRECOMP_TRACE
#endif
#if SNESRECOMP_SPC_DIAGNOSTICS || SNESRECOMP_TRACE || defined(SPCR_ALWAYS_BUS)
#define SPCR_PLAIN(adr) 0
#else
/* $00F0-$00FF are the I/O registers, $FFC0-$FFFF may be the IPL ROM; every
 * other address is ARAM with no side effect on a read or write (the S-DSP
 * catch-up apu_cpuRead/Write also do only runs while the per-clock S-DSP is
 * selected, and compiled cases never start then). */
#define SPCR_PLAIN(adr) ((((adr) & 0xfff0u) != 0x00f0u) && ((adr) < 0xffc0u))
#endif

/* Test hooks: the differential fuzzer logs plain-RAM accesses here. */
#ifndef SPCR_HOOK_READ
#define SPCR_HOOK_READ(adr, val, cyc) ((void)0)
#endif
#ifndef SPCR_HOOK_WRITE
#define SPCR_HOOK_WRITE(adr, val, cyc) ((void)0)
#endif

/* Byte check: the instruction's 1-3 bytes at pc as one little-endian word.
 * Compiled PCs never come within 4 bytes of the end of ARAM. */
SPCR_INLINE uint32_t spcr_bytes(const Spc *s, uint16_t pc) {
  uint32_t w;
  memcpy(&w, &s->apu->ram[pc], 4);
  return w;
}

/* `io` becomes true once the instruction touched an I/O register or the IPL
 * ROM window: from then on every access takes the interpreter's full path,
 * so a $F3 write that switches the S-DSP to per-clock stepping is followed
 * exactly as in spc.c. */
SPCR_INLINE uint8_t spcr_rd(Spc *s, bool *io, uint16_t adr, uint8_t cyc) {
  if (!*io && SPCR_PLAIN(adr)) {
    uint8_t v = s->apu->ram[adr];
    SPCR_HOOK_READ(adr, v, cyc);
    return v;
  }
  *io = true;
  s->accessCycle = cyc;
  return apu_cpuRead(s->apu, adr);
}

SPCR_INLINE void spcr_wr(Spc *s, bool *io, uint16_t adr, uint8_t val, uint8_t cyc) {
  if (!*io && SPCR_PLAIN(adr)) {
    SPCR_HOOK_WRITE(adr, val, cyc);
    s->apu->ram[adr] = val;
    return;
  }
  *io = true;
  s->accessCycle = cyc;
  apu_cpuWrite(s->apu, adr, val);
}

/* An operand fetch after a write in the same instruction (only DBNZ dp,rel
 * has one). The write may have changed the byte, so read it; after an I/O
 * access take the interpreter's full bus path. */
SPCR_INLINE uint8_t spcr_fetch(Spc *s, bool io, uint16_t adr, uint8_t cyc) {
  if (!io) return s->apu->ram[adr];
  s->accessCycle = cyc;
  return apu_cpuRead(s->apu, adr);
}

SPCR_INLINE uint8_t spcr_flags(const Spc *s) {
  return (uint8_t)(s->n << 7 | s->v << 6 | s->p << 5 | s->b << 4 |
                   s->h << 3 | s->i << 2 | s->z << 1 | s->c);
}

SPCR_INLINE void spcr_setflags(Spc *s, uint8_t v) {
  s->n = v & 0x80; s->v = v & 0x40; s->p = v & 0x20; s->b = v & 0x10;
  s->h = v & 8; s->i = v & 4; s->z = v & 2; s->c = v & 1;
}

SPCR_INLINE void spcr_zn(Spc *s, uint8_t v) {
  s->z = v == 0;
  s->n = v & 0x80;
}

/* The ALU operations, as spc.c computes them. */
SPCR_INLINE uint8_t spcr_adc(Spc *s, uint8_t a, uint8_t value) {
  int result = a + value + s->c;
  s->v = (a & 0x80) == (value & 0x80) && (value & 0x80) != (result & 0x80);
  s->h = ((a & 0xf) + (value & 0xf) + s->c) > 0xf;
  s->c = result > 0xff;
  spcr_zn(s, (uint8_t)result);
  return (uint8_t)result;
}

SPCR_INLINE void spcr_cmp(Spc *s, uint8_t reg, uint8_t value) {
  int result = reg + (value ^ 0xff) + 1;
  s->c = result > 0xff;
  spcr_zn(s, (uint8_t)result);
}

#endif
