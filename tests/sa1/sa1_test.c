#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "sa1.h"
#include "interp816.h"

/* sa1.c reads the savestate version (snes.c); these tests save none. */
uint32_t snes_saveload_get_version(void) { return 13; }

/* sa1.c reads the savestate version (snes.c); these tests save none. */
uint32_t snes_saveload_get_version(void) { return 13; }

static int check(int condition, const char *message) {
  if (!condition) {
    fprintf(stderr, "FAIL: %s\n", message);
    return 1;
  }
  return 0;
}

typedef struct ObservationLog {
  unsigned calls;
  uint32_t pc[8];
  uint8_t value[8];
  uint64_t clock[8];
  int valid_views;
} ObservationLog;
static void observe(void *context, const Sa1Observation *view) {
  ObservationLog *log = context;
  unsigned i = log->calls++;
  if (i < 8) {
    log->pc[i] = view->pc;
    log->value[i] = view->iram[0];
    log->clock[i] = view->master_clock;
  }
  log->valid_views = view->iram_size == 2048 && view->bwram_size == 32768 &&
                     view->iram && view->bwram;
}

int main(void) {
  int fails = 0;
  const size_t rom_size = 4u * 1024u * 1024u;
  uint8_t *rom = (uint8_t *)calloc(1, rom_size);
  uint8_t *bwram = (uint8_t *)calloc(1, 32u * 1024u);
  if (!rom || !bwram) return 2;

  /* SA-1 reset program at $00:8000 (physical ROM offset zero):
   * enable all I-RAM pages and BW-RAM writes, exercise arithmetic, publish
   * results to shared memories, raise the S-CPU IRQ flag, then sleep. */
  static const uint8_t program[] = {
      0xa9, 0xff,       0x8d, 0x2a, 0x22, /* CIWP = ff */
      0xa9, 0x80,       0x8d, 0x27, 0x22, /* CWBE = 80 */
      0xa9, 0x42,       0x8d, 0x00, 0x30, /* I-RAM[0] = 42 */
      0xa9, 0x03,       0x8d, 0x51, 0x22, /* MA = 0003 */
      0xa9, 0x00,       0x8d, 0x52, 0x22,
      0xa9, 0x04,       0x8d, 0x53, 0x22, /* MB = 0004 */
      0xa9, 0x00,       0x8d, 0x54, 0x22, /* multiply */
      0xad, 0x06, 0x23, 0x8d, 0x01, 0x30, /* I-RAM[1] = result */
      0xa9, 0x99,       0x8d, 0x00, 0x60, /* BW-RAM[0] = 99 */
      0xa9, 0x80,       0x8d, 0x09, 0x22, /* signal S-CPU IRQ */
      0xcb                                      /* WAI */
  };
  memcpy(rom, program, sizeof(program));

  Sa1 *sa1 = sa1_create(rom, (uint32_t)rom_size, bwram, 32u * 1024u);
  fails += check(sa1 != NULL, "sa1_create");
  if (!sa1) return 2;
  ObservationLog log = {0};
  uint32_t watched[] = {0x800c, 0x800f, 0x8000 + sizeof(program)};
  fails += check(sa1_set_observer(sa1, watched, 3, observe, &log), "install observer");
  uint32_t invalid = 0x1000000;
  fails += check(!sa1_set_observer(sa1, &invalid, 1, observe, &log), "reject invalid watch address");
  fails += check(!sa1_set_observer(sa1, NULL, 1, observe, &log), "reject missing watch addresses");

  /* The chip powers up held in reset. */
  sa1_sync(sa1, 1000);
  fails += check(sa1_instructions_executed(sa1) == 0,
                 "SA-1 stays idle while reset is asserted");
  fails += check(log.calls == 0, "no observer calls while held in reset");

  sa1_cpu_write(sa1, 0, 0x2203, 0x00);
  sa1_cpu_write(sa1, 0, 0x2204, 0x80);
  sa1_cpu_write(sa1, 0, 0x2200, 0x00);
  sa1_sync(sa1, 10000);
  fails += check(log.calls == 2 && log.pc[0] == 0x800c && log.pc[1] == 0x800f,
                 "only actual watched instructions are observed, not WAI idle cycles");
  fails += check(log.valid_views && log.value[0] == 0 && log.value[1] == 0x42 &&
                 log.clock[1] > log.clock[0], "observation precedes execution with valid read-only views");

  uint8_t *control_bwram = calloc(1, 32768);
  Sa1 *control = sa1_create(rom, (uint32_t)rom_size, control_bwram, 32768);
  if (!control_bwram || !control) return 2;
  sa1_sync(control, 1000);
  sa1_cpu_write(control, 0, 0x2203, 0);
  sa1_cpu_write(control, 0, 0x2204, 0x80);
  sa1_cpu_write(control, 0, 0x2200, 0);
  sa1_sync(control, 10000);
  fails += check(sa1_master_clock(control) == sa1_master_clock(sa1) &&
                 sa1_instructions_executed(control) == sa1_instructions_executed(sa1) &&
                 memcmp(control_bwram, bwram, 32768) == 0 &&
                 memcmp(sa1_cpu_memory_ptr(control, 0, 0x3000),
                        sa1_cpu_memory_ptr(sa1, 0, 0x3000), 2048) == 0,
                 "observer preserves all shared memory and execution clocks");
  sa1_destroy(control);
  free(control_bwram);

  fails += check(sa1_cpu_read(sa1, 0, 0x3000, 0xff) == 0x42,
                 "SA-1 CPU writes shared I-RAM");
  fails += check(sa1_cpu_read(sa1, 0, 0x3001, 0xff) == 12,
                 "SA-1 signed multiplier result is readable");
  fails += check(sa1_cpu_read(sa1, 0, 0x6000, 0xff) == 0x99,
                 "SA-1 CPU writes shared BW-RAM");
  fails += check((sa1_cpu_read(sa1, 0, 0x2300, 0) & 0x80) != 0,
                 "SA-1 raises the S-CPU IRQ flag");

  sa1_cpu_write(sa1, 0, 0x2201, 0x80);
  fails += check(sa1_cpu_irq_pending(sa1),
                 "pending S-CPU IRQ asserts when enabled");
  sa1_cpu_write(sa1, 0, 0x2202, 0x80);
  fails += check(!sa1_cpu_irq_pending(sa1),
                 "S-CPU IRQ clear deasserts the line");

  /* Super MMC selection applies to the low bank-C window. */
  rom[0x200000] = 0x5a;
  sa1_cpu_write(sa1, 0, 0x2220, 0x82);
  fails += check(sa1_cpu_read(sa1, 0, 0x8000, 0xff) == 0x5a,
                 "Super MMC remaps bank C to selected one-megabyte page");

  fails += check(sa1_master_clock(sa1) >= 10000,
                 "SA-1 synchronizes to the requested master clock");
  fails += check(sa1_instructions_executed(sa1) > 10,
                 "SA-1 interpreter executed the reset program");
  /* Execution accounting: the SA-1's interpreted work lands in its own
   * domain and never in the S-CPU's. */
  fails += check(interp816_domain_insns(INTERP816_DOMAIN_SA1) >=
                 sa1_instructions_executed(sa1) &&
                 interp816_domain_cycles(INTERP816_DOMAIN_SA1) >=
                 interp816_domain_insns(INTERP816_DOMAIN_SA1),
                 "SA-1 interpreted cycles/instructions are counted");
  fails += check(interp816_domain_insns(INTERP816_DOMAIN_SCPU) == 0 &&
                 interp816_domain_cycles(INTERP816_DOMAIN_SCPU) == 0,
                 "SA-1 work is not counted as S-CPU interpreted work");

  sa1_reset(sa1);
  sa1_cpu_write(sa1, 0, 0x2203, 0);
  sa1_cpu_write(sa1, 0, 0x2204, 0x80);
  sa1_cpu_write(sa1, 0, 0x2200, 0);
  sa1_sync(sa1, 10000);
  fails += check(log.calls == 4, "reset retains host observer configuration");
  fails += check(sa1_set_observer(sa1, NULL, 0, NULL, NULL), "disable observer");
  sa1_reset(sa1);
  sa1_cpu_write(sa1, 0, 0x2203, 0);
  sa1_cpu_write(sa1, 0, 0x2204, 0x80);
  sa1_cpu_write(sa1, 0, 0x2200, 0);
  sa1_sync(sa1, 10000);
  fails += check(log.calls == 4, "disabled observer receives no calls");

  sa1_destroy(sa1);

  {
    /* IRQ is a level. An S-CPU IRQ to the SA-1 is taken through CIV; the
     * handler (I set) acknowledges it at $220B and then executes CLI. No IRQ
     * may follow: a request left over from before the acknowledge would be
     * taken with no source, i.e. without the CIV override, through the
     * header's $FFEE (here $8200, which marks I-RAM[1]). */
    static const uint8_t reset_code[] = {        /* $00:8000 */
        0x18, 0xfb,                              /* CLC; XCE: native */
        0xa9, 0xff, 0x8d, 0x2a, 0x22,            /* CIWP = ff */
        0xa9, 0x80, 0x8d, 0x0a, 0x22,            /* SIE: S-CPU IRQ enable */
        0x58,                                    /* CLI */
        0x80, 0xfe                               /* BRA $ */
    };
    static const uint8_t irq_code[] = {          /* $00:8100 (CIV) */
        0xee, 0x00, 0x30,                        /* INC I-RAM[0] */
        0xa9, 0x80, 0x8d, 0x0b, 0x22,            /* SIC: acknowledge */
        0x58,                                    /* CLI */
        0xea, 0xea,                              /* NOP; NOP */
        0x80, 0xfe                               /* BRA $ */
    };
    static const uint8_t stray_code[] = {        /* $00:8200 ($FFEE) */
        0xa9, 0xee, 0x8d, 0x01, 0x30, 0x80, 0xfe /* I-RAM[1] = ee; BRA $ */
    };
    uint8_t *irq_rom = (uint8_t *)calloc(1, rom_size);
    uint8_t *irq_bwram = (uint8_t *)calloc(1, 32u * 1024u);
    if (!irq_rom || !irq_bwram) return 2;
    memcpy(irq_rom, reset_code, sizeof(reset_code));
    memcpy(irq_rom + 0x100, irq_code, sizeof(irq_code));
    memcpy(irq_rom + 0x200, stray_code, sizeof(stray_code));
    irq_rom[0x7fee] = 0x00; irq_rom[0x7fef] = 0x82;
    Sa1 *irq = sa1_create(irq_rom, (uint32_t)rom_size, irq_bwram, 32u * 1024u);
    if (!irq) return 2;
    sa1_cpu_write(irq, 0, 0x2203, 0x00);
    sa1_cpu_write(irq, 0, 0x2204, 0x80);
    sa1_cpu_write(irq, 0, 0x2207, 0x00);
    sa1_cpu_write(irq, 0, 0x2208, 0x81);
    sa1_cpu_write(irq, 0, 0x2200, 0x00);
    sa1_sync(irq, 2000);
    sa1_cpu_write(irq, 0, 0x2200, 0x80);          /* S-CPU IRQ to the SA-1 */
    sa1_sync(irq, 6000);
    fails += check(sa1_cpu_read(irq, 0, 0x3000, 0xff) == 1,
                   "S-CPU IRQ is taken once through CIV");
    fails += check(sa1_cpu_read(irq, 0, 0x3001, 0xff) == 0,
                   "acknowledged IRQ does not fire again after CLI");
    sa1_destroy(irq);
    free(irq_bwram);
    free(irq_rom);
  }

  free(bwram);
  free(rom);
  if (fails) return 1;
  puts("sa1_test: PASS");
  return 0;
}
