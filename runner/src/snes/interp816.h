/*
 * interp816 — 65816 interpreter core (the interpreter-fallback tier).
 *
 * Vendored from LakeSnes (https://github.com/angelo-wf/lakesnes), MIT,
 * Copyright (c) 2021-2023 angelo_wf and contributors. See
 * THIRD_PARTY_ATTRIBUTION.md for the full notice.
 *
 * snesrecomp adaptation:
 *   - namespaced to Interp816 / interp816_ so it coexists with the legacy
 *     `Cpu` debug shadow (runner/src/snes/cpu.{c,h}) without symbol clashes;
 *   - memory access goes through a caller-supplied callback bus, so the
 *     production adapter can point it at the AOT cpu_read8 / cpu_write8 HLE
 *     bus — one memory map, zero divergence (see docs/MULTI_TIER.md);
 *   - the snesrecomp debug instrumentation (pc_hist / DumpCpuHistory / the
 *     top-of-doOpcode assert tripwire) was stripped;
 *   - BRK can retain the fallback tier's historical marker behavior or use
 *     architectural 65816 vectoring for coprocessors such as SA-1.
 */
#ifndef INTERP816_H
#define INTERP816_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include "saveload.h"

typedef struct Interp816 Interp816;

/* Caller-supplied memory bus. `mem` is opaque to the core. */
typedef uint8_t (*Interp816ReadHandler)(void *mem, uint32_t adr);
typedef void    (*Interp816WriteHandler)(void *mem, uint32_t adr, uint8_t val);

/* Optional word-width bus hooks. The core's word accesses are two byte
 * accesses (hardware bus order); a 16-bit access to a HW register then
 * releases the bus between the bytes, which a concurrently-cycled APU (the
 * runner's audio thread) can observe — on silicon the two bus cycles are
 * 6-8 master clocks apart, inside ONE SPC cycle, i.e. atomic. A handler may
 * claim a (adrl, adrh) pair and perform it through a width-preserving path
 * (the AOT bus's ReadRegWord/WriteRegWord protections); return false to fall
 * back to the two byte accesses (the handler MUST NOT have performed any
 * access in that case). `reversed` mirrors interp816_writeWord (RMW
 * write-back order, high byte first). */
typedef bool (*Interp816ReadWordHandler)(void *mem, uint32_t adrl, uint32_t adrh,
                                         uint16_t *out);
typedef bool (*Interp816WriteWordHandler)(void *mem, uint32_t adrl, uint32_t adrh,
                                          uint16_t val, bool reversed);

struct Interp816 {
  /* memory bus */
  void *mem;
  Interp816ReadHandler  read;
  Interp816WriteHandler write;
  /* optional word bus (NULL => byte-pair behavior, bit-for-bit as before) */
  Interp816ReadWordHandler  read_word;
  Interp816WriteWordHandler write_word;
  /* optional: called for each internal (no bus access) cycle, in bus order,
   * so a caller can time every cycle of an instruction (SA-1). NULL => none;
   * cycle counting (cyclesUsed) is the same either way. */
  void (*idle)(void *mem);
  /* registers (saved block begins at `a`) */
  uint16_t a;
  uint16_t x;
  uint16_t y;
  uint16_t sp;
  uint16_t pc;
  uint16_t dp;  /* direct page (D) */
  uint8_t  k;   /* program bank (PB) */
  uint8_t  db;  /* data bank (DBR) */
  /* flags */
  bool c, z, v, n, i, d, xf, mf, e;
  /* interrupts */
  bool irqWanted, nmiWanted;
  /* power state (WAI / STP) */
  bool waiting, stopped;
  /* The main-CPU fallback tier historically treats BRK as a host bridge
   * marker. Coprocessor users (notably SA-1) execute ordinary cartridge code
   * and need architectural BRK vectoring instead. */
  bool brkHookEnabled;
  /* internal: cycles consumed by the last opcode (saved block ends here) */
  uint8_t cyclesUsed;
};

Interp816 *interp816_init(void *mem, Interp816ReadHandler read,
                          Interp816WriteHandler write);
void     interp816_free(Interp816 *cpu);
void     interp816_reset(Interp816 *cpu);
void     interp816_set_brk_hook_enabled(Interp816 *cpu, bool enabled);
void     interp816_set_idle_handler(Interp816 *cpu, void (*idle)(void *mem));
int      interp816_runOpcode(Interp816 *cpu);   /* runs one opcode; returns cycles */
/* The same opcode run for its bus cycles only, by a caller that replays an
 * instruction already executed elsewhere (the bridge placing a DMA edge in a
 * compiled instruction) on a scratch context: the core's tallies, current-PC
 * report and operand-override state stay as they were. Interrupts are not
 * taken (the scratch's requests are cleared); the caller's handlers must not
 * touch devices. */
int      interp816_replayOpcode(Interp816 *cpu);
/* cfg `mod_operand`: asked, while an immediate is fetched, whether a mod has
 * given the instruction at pc24 another operand (runner/src/mod_operand.c). */
typedef bool (*Interp816OperandOverride)(uint32_t pc24, uint16_t *value);
void     interp816_set_operand_override(Interp816OperandOverride fn);
uint8_t  interp816_getFlags(Interp816 *cpu);
void     interp816_setFlags(Interp816 *cpu, uint8_t val);
void     interp816_saveload(Interp816 *cpu, SaveLoadInfo *sli);

/* Whole-run interpreted-execution tallies (always-on, every configuration). */
uint64_t interp816_insns_total(void);
uint64_t interp816_cycles_total(void);

/* Per-core accounting. interp816_*_total() above sums every Interp816 instance
 * (the S-CPU bridge and the SA-1 core both run interp816_runOpcode), so it
 * cannot say whose cycles they were. Each owner reports what it charged here:
 * the bridge for the S-CPU, sa1.c for the SA-1. Units are that core's own
 * clock cycles (the S-CPU's are the ones charged to g_cpu.cycles). */
typedef enum {
    INTERP816_DOMAIN_SCPU = 0,
    INTERP816_DOMAIN_SA1,
    INTERP816_DOMAIN_COUNT
} Interp816Domain;
void     interp816_account(Interp816Domain domain, uint64_t cycles);
uint64_t interp816_domain_cycles(Interp816Domain domain);
uint64_t interp816_domain_insns(Interp816Domain domain);

/* Always-on interpreted-execution map, indexed by guest page (pc24 >> 8):
 * which code the interpreter is actually running, so a static-coverage
 * burndown can name its dominant class from measurement instead of from a
 * guess. See the comment block at the definitions in interp816.c. */
uint64_t interp816_page_cycles(unsigned page);
uint64_t interp816_page_insns(unsigned page);
unsigned interp816_page_count(void);

/* Historical bridge callback retained for source compatibility. Current
 * bridge dispatch uses explicit JSR/JSL interception rather than BRK traps. */
extern int interp816_opcode_hook(uint32_t addr);

#endif /* INTERP816_H */
