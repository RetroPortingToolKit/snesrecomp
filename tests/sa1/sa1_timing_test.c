/* Timed SA-1 models (SNESRECOMP_SA1_TIMING=accurate or fast; run once per
 * mode). Built against sa1.c itself to see the instruction in progress. */
#define _POSIX_C_SOURCE 200112L /* setenv */
#include "../../runner/src/snes/sa1.c"

#include <stdio.h>
#include "../posix_env_compat.h"

/* sa1.c reads the savestate version (snes.c). */
uint32_t snes_saveload_get_version(void) { return 13; }

typedef struct Snapshot {
  SaveLoadInfo io;
  unsigned char bytes[16384];
  size_t position;
  bool load;
} Snapshot;
static void snapshot_data(SaveLoadInfo *io, void *data, size_t size) {
  Snapshot *snapshot = (Snapshot *)io;
  if (size > sizeof(snapshot->bytes) - snapshot->position) exit(90);
  if (snapshot->load) memcpy(data, snapshot->bytes + snapshot->position, size);
  else memcpy(snapshot->bytes + snapshot->position, data, size);
  snapshot->position += size;
}

static int fails;
static void check(int condition, const char *what) {
  if (!condition) { fprintf(stderr, "FAIL: %s\n", what); fails++; }
}

enum { ROM_SIZE = 0x10000, BWRAM_SIZE = 0x2000 };
static uint8_t rom[ROM_SIZE];

/* Mixed program at $00:8000: I-RAM and BW-RAM loads, stores and
 * read-modify-writes, indexed loops, the arithmetic unit, a call, the stack,
 * and a jump to itself at the end. */
static const uint8_t program[] = {
  0x18, 0xfb,                   /* 8000 CLC; XCE           */
  0xc2, 0x30,                   /* 8002 REP #$30           */
  0xa9, 0x34, 0x12,             /* 8004 LDA #$1234         */
  0x8d, 0x00, 0x30,             /* 8007 STA $3000          */
  0xee, 0x00, 0x30,             /* 800A INC $3000          */
  0x8f, 0x00, 0x00, 0x40,       /* 800D STA $400000        */
  0xaf, 0x00, 0x00, 0x40,       /* 8011 LDA $400000        */
  0xe2, 0x20,                   /* 8015 SEP #$20           */
  0xa2, 0x03, 0x00,             /* 8017 LDX #$0003         */
  0xbd, 0x00, 0x30,             /* 801A LDA $3000,X        */
  0x9d, 0x10, 0x30,             /* 801D STA $3010,X        */
  0xca,                         /* 8020 DEX                */
  0x10, 0xf7,                   /* 8021 BPL $801A          */
  0x20, 0x40, 0x80,             /* 8023 JSR $8040          */
  0x48, 0x68,                   /* 8026 PHA; PLA           */
  0x0e, 0x00, 0x30,             /* 8028 ASL $3000          */
  0x4c, 0x2b, 0x80,             /* 802B JMP $802B          */
};
static const uint8_t subroutine[] = {
  0xa9, 0x05,                   /* 8040 LDA #$05           */
  0x8d, 0x51, 0x22,             /* 8042 STA $2251          */
  0x9c, 0x52, 0x22,             /* 8045 STZ $2252          */
  0x8d, 0x53, 0x22,             /* 8048 STA $2253          */
  0x9c, 0x54, 0x22,             /* 804B STZ $2254          */
  0xad, 0x06, 0x23,             /* 804E LDA $2306          */
  0x8d, 0x20, 0x30,             /* 8051 STA $3020          */
  0x60,                         /* 8054 RTS                */
};

static Sa1 *boot(uint8_t *bwram, uint32_t cpu_bus_address) {
  memset(bwram, 0, BWRAM_SIZE);
  Sa1 *chip = sa1_create(rom, ROM_SIZE, bwram, BWRAM_SIZE);
  if (!chip) exit(91);
  sa1_cpu_write(chip, 0, 0x2203, 0x00);   /* reset vector $8000 */
  sa1_cpu_write(chip, 0, 0x2204, 0x80);
  sa1_cpu_write(chip, 0, 0x2207, 0x00);   /* IRQ vector $8100 */
  sa1_cpu_write(chip, 0, 0x2208, 0x81);
  sa1_cpu_write(chip, 0, 0x2200, 0);      /* run */
  io_write_sa1(chip, 0x222a, 0xff);       /* I-RAM writable */
  io_write_sa1(chip, 0x2227, 0x80);       /* BW-RAM writable */
  sa1_set_cpu_bus_address(chip, cpu_bus_address);
  return chip;
}

static bool same(const Sa1 *a, const Sa1 *b) {
  size_t regs = offsetof(Interp816, cyclesUsed) - offsetof(Interp816, a);
  return a->master_clock == b->master_clock && a->instructions == b->instructions &&
         a->step.partial == b->step.partial &&
         !memcmp(&a->cpu->a, &b->cpu->a, regs) &&
         !memcmp(a->iram, b->iram, sizeof(a->iram)) &&
         !memcmp(a->bwram, b->bwram, BWRAM_SIZE) &&
         a->h_counter == b->h_counter;
}

/* Running to a clock in one sync, one clock at a time (the instruction in
 * progress stopped, rewound and replayed at every clock) and across a
 * savestate taken part-way through an instruction all give the same machine;
 * and every instruction's bus and internal cycles add up to its 65816 count. */
static void stepping(uint32_t cpu_bus_address, const char *label) {
  static uint8_t bw_a[BWRAM_SIZE], bw_b[BWRAM_SIZE], bw_c[BWRAM_SIZE];
  const uint64_t end = 1200;
  Sa1 *a = boot(bw_a, cpu_bus_address), *b = boot(bw_b, cpu_bus_address);
  Sa1 *c = boot(bw_c, cpu_bus_address);
  sa1_sync(a, end);
  int partials = 0;
  uint64_t checks = s_cycle_checks, mismatches = s_cycle_mismatches;
  for (uint64_t t = 1; t <= end; t++) {
    sa1_sync(b, t);
    partials += b->step.partial;
    if (t == 777) {   /* a savestate wherever this clock falls */
      Snapshot s = {.io = {.func = snapshot_data}};
      sa1_saveload(b, &s.io);
      s.position = 0;
      s.load = true;
      sa1_saveload(c, &s.io);
      memcpy(c->bwram, b->bwram, BWRAM_SIZE);
      check(same(b, c), "state after load");
    }
  }
  sa1_sync(c, end);
  char what[96];
  snprintf(what, sizeof what, "%s: one sync = clock-by-clock", label);
  check(same(a, b), what);
  snprintf(what, sizeof what, "%s: loaded part-way = straight run", label);
  check(same(a, c), what);
  snprintf(what, sizeof what, "%s: cycles add up (%llu instructions)", label,
           (unsigned long long)(s_cycle_checks - checks));
  check(s_cycle_checks - checks > 40 && s_cycle_mismatches == mismatches, what);
  snprintf(what, sizeof what, "%s: syncs stopped inside instructions", label);
  check(partials > 0, what);
  check(a->cpu->pc == 0x802b, "program ran to its end");
  check(a->iram[0x20] == 25, "arithmetic unit result stored");
  check(a->iram[0] == (uint8_t)(0x35 << 1), "read-modify-writes made once");
  sa1_destroy(a); sa1_destroy(b); sa1_destroy(c);
}

/* Clocks one instruction takes from a fresh boot with the given first bytes. */
static uint64_t clocks_of(const uint8_t *code, size_t size, uint32_t cpu_bus_address) {
  static uint8_t bwram[BWRAM_SIZE];
  uint8_t saved[16];
  memcpy(saved, rom, size);
  memcpy(rom, code, size);
  Sa1 *chip = boot(bwram, cpu_bus_address);
  uint64_t t = 0;
  while (chip->instructions == 0) sa1_sync(chip, ++t);
  uint64_t clocks = chip->master_clock;
  sa1_destroy(chip);
  memcpy(rom, saved, size);
  return clocks;
}

int main(void) {
  memcpy(rom, program, sizeof program);
  memcpy(rom + 0x40, subroutine, sizeof subroutine);
  memset(rom + 0x100, 0xea, 0x10);        /* IRQ handler: NOPs */
  setenv("SNESRECOMP_SA1_CYCLE_CHECK", "1", 1);
  bool accurate = sa1_timing() == SA1_TIMING_ACCURATE;
  if (sa1_timing() == SA1_TIMING_HYBRID) {
    puts("sa1_timing_test: SKIP (hybrid model)");
    return 0;
  }

  stepping(0x7e0000, "S-CPU in WRAM");
  stepping(0x008000, "S-CPU on ROM");
  stepping(0x003000, "S-CPU on I-RAM");

  /* Bus cycles: ROM one SA-1 cycle (2 clocks), BW-RAM two; in the accurate
   * model ROM waits one more while the S-CPU is on ROM. */
  static const uint8_t nop[] = {0xea};
  check(clocks_of(nop, 1, 0x7e0000) == 4, "NOP: 2 cycles");
  check(clocks_of(nop, 1, 0x008000) == (accurate ? 6 : 4), "NOP with the S-CPU on ROM");
  static const uint8_t lda_bwram[] = {0xaf, 0x00, 0x00, 0x40};
  check(clocks_of(lda_bwram, 4, 0x7e0000) == 2 * (4 + 2), "LDA long from BW-RAM");
  check(clocks_of(lda_bwram, 4, 0x006000) == 2 * (4 + (accurate ? 4 : 2)),
        "LDA long from BW-RAM with the S-CPU on BW-RAM");
  /* A jump into ROM ends with one more cycle; into I-RAM it does not. */
  static const uint8_t jmp_rom[] = {0x4c, 0x10, 0x80};
  static const uint8_t jmp_iram[] = {0x4c, 0x00, 0x30};
  check(clocks_of(jmp_rom, 3, 0x7e0000) == 2 * 4, "JMP into ROM");
  check(clocks_of(jmp_iram, 3, 0x7e0000) == 2 * 3, "JMP into I-RAM");

  /* The interrupt is polled at the start of an instruction's last cycle:
   * one raised after that is taken an instruction later. */
  {
    static uint8_t bwram[BWRAM_SIZE];
    static const uint8_t nops[] = {0xea, 0xea, 0xea, 0xea};
    uint8_t saved[4];
    memcpy(saved, rom, 4);
    memcpy(rom, nops, 4);
    Sa1 *chip = boot(bwram, 0x7e0000);
    chip->cpu->i = false;
    io_write_sa1(chip, 0x220a, 0x80);       /* SA-1 IRQ from the S-CPU */
    sa1_sync(chip, 3);                      /* NOP 1: its poll at clock 2 */
    sa1_cpu_write(chip, 0, 0x2200, 0x80);   /* S-CPU raises the IRQ at clock 3 */
    sa1_sync(chip, 8);                      /* NOP 2 runs */
    check(chip->cpu->pc == 0x8002, "IRQ raised after the poll waits one instruction");
    sa1_sync(chip, 40);
    check(chip->cpu->pc >= 0x8100 && chip->cpu->pc < 0x8110, "IRQ then taken");
    sa1_destroy(chip);
    memcpy(rom, saved, 4);
  }

  /* An instruction stopped between the two bytes of a 16-bit store and
   * finished later does not store its first byte again: the S-CPU's write
   * in between stays. */
  {
    static uint8_t bwram[BWRAM_SIZE];
    static const uint8_t code[] = {
      0x18, 0xfb, 0xc2, 0x20,     /* CLC; XCE; REP #$20 */
      0xa9, 0x34, 0x12,           /* LDA #$1234 */
      0x8d, 0x00, 0x30,           /* STA $3000 */
      0xea, 0xea,
    };
    uint8_t saved[sizeof code];
    memcpy(saved, rom, sizeof code);
    memcpy(rom, code, sizeof code);
    Sa1 *chip = boot(bwram, 0x7e0000);
    sa1_cpu_write(chip, 0, 0x2229, 0xff);   /* I-RAM writable by the S-CPU */
    uint64_t t = 0;
    while (!(chip->step.partial && chip->step.snapshot.pc == 0x8007 && chip->step.count == 4) && t < 200)
      sa1_sync(chip, ++t);
    check(chip->iram[0] == 0x34 && chip->iram[1] == 0x00, "stopped between the two bytes");
    sa1_cpu_write(chip, 0, 0x3000, 0x77);
    sa1_sync(chip, t + 20);
    check(chip->iram[0] == 0x77 && chip->iram[1] == 0x12, "first byte not stored again");
    sa1_destroy(chip);
    memcpy(rom, saved, sizeof code);
  }

  if (fails) return 1;
  printf("sa1_timing_test: PASS (%s)\n", accurate ? "accurate" : "fast");
  return 0;
}
