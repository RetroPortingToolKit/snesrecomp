/* Per-function differential tester, the part that needs no machine
 * (docs/FUNC_DIFF.md): configuration, seeded trial inputs, the comparison of
 * two exits and the report. snes/aot_funcdiff.c runs the trials in a built
 * port; tests/funcdiff/ drives this part without a ROM. */
#ifndef SNESRECOMP_FUNCDIFF_CORE_H
#define SNESRECOMP_FUNCDIFF_CORE_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

#define FD_WRAM_SIZE 0x20000u
#define FD_MAX_RANGES 16
#define FD_MAX_TARGETS 64

/* Bus accesses outside WRAM, in order. kind is FD_READ or FD_WRITE; addr is
 * the 24-bit address the CPU used. */
enum { FD_READ = 0, FD_WRITE = 1, FD_READ_OPEN = 2 /* unmapped: open bus */ };
typedef struct FdAccess { uint32_t addr; uint8_t value, kind; } FdAccess;

/* A WRAM range to randomise, as offsets into the 128 KiB of WRAM. */
typedef struct FdRange { uint32_t lo, hi; } FdRange;   /* inclusive */

enum { FD_KEEP = 0, FD_FIXED = 1, FD_RANDOM = 2, FD_TARGET_BANK = 3 };

typedef struct FdConfig {
    uint32_t targets[FD_MAX_TARGETS];
    int ntargets;
    uint64_t seed;
    int trials;
    int only_trial;            /* -1: all trials */
    FdRange ram[FD_MAX_RANGES];
    int nram;
    uint8_t mx_allowed;        /* bit (m << 1 | x); 0 = every compiled variant */
    int db_mode;  uint8_t db;  /* FD_KEEP / FD_FIXED / FD_RANDOM / FD_TARGET_BANK */
    int dp_mode;  uint16_t dp; /* FD_KEEP / FD_FIXED / FD_RANDOM */
    uint8_t flag_mask;         /* P bits randomised (M and X come from the variant) */
    int call;                  /* 0 auto, 2 JSR frame, 3 JSL frame */
    int ret_set; uint32_t ret; /* return address pushed (default: target bank, $8000) */
    int max_print;             /* differing trials printed per target */
} FdConfig;

/* Parse the SNESRECOMP_FUNCDIFF* values (any may be NULL). Returns 0 and
 * writes a message on a bad value. */
int fd_config_parse(FdConfig *c, const char *targets, const char *trials, const char *seed,
                    const char *trial, const char *ram, const char *mx, const char *db,
                    const char *dp, const char *flags, const char *call, const char *ret,
                    const char *max_print, char *err, size_t errcap);

/* One trial's inputs: a pure function of (seed, target, trial). */
typedef struct FdInput {
    uint8_t m, x;
    uint16_t a, xr, yr, d;
    uint8_t db, p;             /* p includes M and X */
} FdInput;

/* `available` is the bit set of compiled variants (bit m << 1 | x); base_* are
 * the machine's values, used where the configuration keeps them. Returns 0
 * when no allowed variant is compiled. */
int fd_make_input(const FdConfig *c, uint32_t target, int trial, uint8_t available,
                  uint8_t base_p, uint16_t base_d, uint8_t base_db, FdInput *in);
/* Fill the configured WRAM ranges with the trial's random bytes. */
void fd_fill_ram(const FdConfig *c, uint32_t target, int trial, uint8_t *wram);

/* How one side's run ended. */
enum { FD_RETURNED = 0, FD_HUNG = 1, FD_NO_RETURN = 2 };

/* One side's exit. Other memories (VRAM, CGRAM, OAM...) are one byte blob
 * described by FdSection rows. */
typedef struct FdSection { const char *name; size_t off, len; } FdSection;
typedef struct FdResult {
    int status;
    uint16_t a, x, y, s, d;
    uint8_t db, pb, p, e;
    uint64_t clocks;           /* master clocks the run took */
    uint8_t *wram;             /* FD_WRAM_SIZE */
    uint8_t *aux;              /* sections, aux_len bytes */
    size_t aux_len;
    FdAccess *log;
    unsigned nlog, cap;
    int overflow;
} FdResult;

enum {
    FD_PASS = 0,
    FD_PASS_DEAD_STACK,   /* only the dead stack under the exit S differs */
    FD_MACHINE_ONLY,      /* registers, memories and writes agree; serialized machine does not */
    FD_FAIL,
    FD_HW_TIMING,         /* differs, and a side read timing-dependent hardware */
    FD_UNISOLATED,        /* touched hardware whose effect the kept machine cannot undo */
    FD_HUNG_INTERP,
    FD_HUNG_COMPILED,
    FD_HUNG_BOTH,
    FD_NO_RETURN_CLASS,   /* a side did not return normally within the budget (yield, bail) */
    FD_OPEN_BUS,          /* differs, and the first differing read was of open bus */
    FD_NCLASSES
};
const char *fd_class_name(int cls);
int fd_class_fails(int cls);

/* Hardware addresses whose reads depend on timing that compiled code does not
 * reproduce clock for clock (beam counters, APU ports, NMI/IRQ status). */
int fd_timing_read(uint32_t addr);
/* An address that no device answers: the read returns the last bus value. */
int fd_open_bus_read(uint32_t addr);
/* Hardware a write to which has effects outside the kept machine (MSU-1). */
int fd_unisolated_write(uint32_t addr);

/* Compare interpreted (`ip`) and compiled (`cp`) exits. machine_diff is
 * nonzero when the serialized machines differ (1 + offset). Writes the first
 * difference to detail. */
int fd_compare(const FdResult *ip, const FdResult *cp, const FdSection *sections, int nsections,
               size_t machine_diff, char *detail, size_t cap);

/* Per-target tally and report. */
typedef struct FdTally {
    unsigned n[FD_NCLASSES];
    unsigned printed;
    long long clock_delta_sum;
    unsigned clock_delta_n, clock_delta_nonzero;
} FdTally;
void fd_report_trial(FILE *out, FILE *csv, const FdConfig *c, uint32_t target, int trial,
                     const FdInput *in, int cls, const char *detail, FdTally *t);
void fd_report_target(FILE *out, uint32_t target, const FdTally *t);

#ifdef __cplusplus
}
#endif

#endif
