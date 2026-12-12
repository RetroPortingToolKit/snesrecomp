/* Per-function differential tester: configuration, seeded inputs, comparison
 * and report (docs/FUNC_DIFF.md). No machine here: snes/aot_funcdiff.c runs
 * the trials in a built port, tests/funcdiff/ drives this file alone. */
#include "funcdiff_core.h"

#include <ctype.h>
#include <stdlib.h>
#include <string.h>

/* ── configuration ────────────────────────────────────────────────────── */

static int parse_hex(const char *s, const char **end, uint32_t *out) {
    while (*s == ' ') s++;
    if (*s == '$') s++;
    else if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) s += 2;
    char *e;
    unsigned long v = strtoul(s, &e, 16);
    if (e == s) return 0;
    *out = (uint32_t)v;
    if (end) *end = e;
    return 1;
}

/* A 24-bit WRAM address ($7E/$7F:xxxx, or $00-$3F/$80-$BF:0000-1FFF) to its
 * offset in WRAM, or -1. */
static long wram_offset(uint32_t a) {
    const uint8_t bank = (uint8_t)(a >> 16);
    const uint16_t addr = (uint16_t)a;
    if (bank == 0x7E) return addr;
    if (bank == 0x7F) return 0x10000L + addr;
    if ((bank < 0x40 || (bank >= 0x80 && bank < 0xC0)) && addr < 0x2000) return addr;
    return -1;
}

#define ERR(...) do { if (err) snprintf(err, errcap, __VA_ARGS__); return 0; } while (0)

int fd_config_parse(FdConfig *c, const char *targets, const char *trials, const char *seed,
                    const char *trial, const char *ram, const char *mx, const char *db,
                    const char *dp, const char *flags, const char *call, const char *ret,
                    const char *max_print, char *err, size_t errcap) {
    memset(c, 0, sizeof *c);
    c->trials = 100;
    c->seed = 1;
    c->only_trial = -1;
    c->flag_mask = 0xC3;            /* N V Z C */
    c->max_print = 10;
    const char *p = targets ? targets : "";
    while (*p) {
        while (*p == ',' || *p == ' ' || *p == ';') p++;
        if (!*p) break;
        uint32_t v;
        if (!parse_hex(p, &p, &v) || v > 0xFFFFFF) ERR("bad target address near '%s'", p);
        if (*p == ':') {                    /* BB:AAAA */
            uint32_t lo;
            if (v > 0xFF || !parse_hex(p + 1, &p, &lo) || lo > 0xFFFF) ERR("bad target address near '%s'", p);
            v = (v << 16) | lo;
        }
        if (c->ntargets == FD_MAX_TARGETS) ERR("more than %d targets", FD_MAX_TARGETS);
        c->targets[c->ntargets++] = v;
    }
    if (!c->ntargets) ERR("no target address");
    if (trials && *trials && (c->trials = atoi(trials)) <= 0) ERR("bad trial count '%s'", trials);
    if (seed && *seed) c->seed = strtoull(seed, NULL, 0);
    if (trial && *trial) {
        c->only_trial = atoi(trial);
        if (c->only_trial < 0) ERR("bad trial '%s'", trial);
        if (c->only_trial >= c->trials) c->trials = c->only_trial + 1;
    }
    for (p = ram ? ram : ""; *p;) {
        while (*p == ',' || *p == ' ' || *p == ';') p++;
        if (!*p) break;
        uint32_t lo, hi;
        if (!parse_hex(p, &p, &lo)) ERR("bad RAM range near '%s'", p);
        if (*p == ':' || *p == '-') { if (!parse_hex(p + 1, &p, &hi)) ERR("bad RAM range end"); }
        else hi = lo;
        if (hi < 0x10000 && lo >= 0x10000) hi |= lo & 0xFF0000u;   /* 7E0010:0020 */
        const long ol = wram_offset(lo), oh = wram_offset(hi);
        if (ol < 0 || oh < 0 || oh < ol) ERR("RAM range %06X:%06X is not a WRAM range", lo, hi);
        if (c->nram == FD_MAX_RANGES) ERR("more than %d RAM ranges", FD_MAX_RANGES);
        c->ram[c->nram].lo = (uint32_t)ol;
        c->ram[c->nram].hi = (uint32_t)oh;
        c->nram++;
    }
    for (p = mx ? mx : ""; *p;) {
        while (*p == ',' || *p == ' ') p++;
        if (!*p) break;
        if (!strncmp(p, "any", 3)) { c->mx_allowed = 0; p += 3; continue; }
        unsigned m, x;
        if (sscanf(p, "M%uX%u", &m, &x) != 2 && sscanf(p, "m%ux%u", &m, &x) != 2) ERR("bad M/X '%s' (e.g. M1X1)", p);
        if (m > 1 || x > 1) ERR("bad M/X '%s'", p);
        c->mx_allowed |= (uint8_t)(1u << ((m << 1) | x));
        p += 4;
    }
    if (db && *db) {
        uint32_t v;
        if (!strcmp(db, "keep")) c->db_mode = FD_KEEP;
        else if (!strcmp(db, "random")) c->db_mode = FD_RANDOM;
        else if (!strcmp(db, "pb") || !strcmp(db, "target")) c->db_mode = FD_TARGET_BANK;
        else if (parse_hex(db, NULL, &v) && v <= 0xFF) { c->db_mode = FD_FIXED; c->db = (uint8_t)v; }
        else ERR("bad DB '%s' (keep, pb, random or a hex bank)", db);
    }
    if (dp && *dp) {
        uint32_t v;
        if (!strcmp(dp, "keep")) c->dp_mode = FD_KEEP;
        else if (!strcmp(dp, "random")) c->dp_mode = FD_RANDOM;
        else if (parse_hex(dp, NULL, &v) && v <= 0xFFFF) { c->dp_mode = FD_FIXED; c->dp = (uint16_t)v; }
        else ERR("bad D '%s' (keep, random or a hex value)", dp);
    }
    if (flags) {
        static const char names[] = "CZIDXMVN";
        c->flag_mask = 0;
        for (const char *f = flags; *f; f++) {
            const char u = (char)toupper((unsigned char)*f);
            const char *k = strchr(names, u);
            if (!k || u == 'M' || u == 'X') ERR("bad flag '%c' (N V D I Z C)", *f);
            c->flag_mask |= (uint8_t)(1u << (k - names));
        }
    }
    if (call && *call) {
        if (!strcmp(call, "auto")) c->call = 0;
        else if (!strcmp(call, "jsr")) c->call = 2;
        else if (!strcmp(call, "jsl")) c->call = 3;
        else ERR("bad call '%s' (auto, jsr or jsl)", call);
    }
    if (ret && *ret) {
        if (!parse_hex(ret, NULL, &c->ret) || c->ret > 0xFFFFFF) ERR("bad return address '%s'", ret);
        c->ret_set = 1;
    }
    if (max_print && *max_print) c->max_print = atoi(max_print);
    return 1;
}

/* ── seeded inputs ────────────────────────────────────────────────────── */

static uint64_t splitmix(uint64_t *s) {
    uint64_t z = (*s += 0x9E3779B97F4A7C15ull);
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
    return z ^ (z >> 31);
}

static uint64_t trial_state(const FdConfig *c, uint32_t target, int trial, uint64_t stream) {
    uint64_t s = c->seed * 0xD1B54A32D192ED03ull ^ ((uint64_t)target << 20) ^ (uint64_t)(uint32_t)trial ^
                 (stream << 56);
    splitmix(&s);
    return s;
}

/* 16-bit value, a quarter of the time an ALU edge case. */
static uint16_t r16(uint64_t *s) {
    static const uint16_t edge[] = {0x0000, 0x0001, 0x007F, 0x0080, 0x00FF, 0x0100, 0x7FFF,
                                    0x8000, 0x8001, 0xFF7F, 0xFF80, 0xFFFF, 0x0099, 0x9999};
    const uint64_t v = splitmix(s);
    if ((v & 3) == 0) return edge[(v >> 8) % (sizeof edge / sizeof edge[0])];
    return (uint16_t)(v >> 32);
}

int fd_make_input(const FdConfig *c, uint32_t target, int trial, uint8_t available,
                  uint8_t base_p, uint16_t base_d, uint8_t base_db, FdInput *in) {
    uint64_t s = trial_state(c, target, trial, 1);
    const uint8_t allowed = (c->mx_allowed ? c->mx_allowed : 0x0F) & available;
    if (!allowed) return 0;
    unsigned n = 0, pick;
    for (unsigned v = 0; v < 4; v++) n += (allowed >> v) & 1;
    pick = (unsigned)(splitmix(&s) % n);
    unsigned v = 0;
    for (;; v++) if (((allowed >> v) & 1) && pick-- == 0) break;
    in->m = (uint8_t)(v >> 1);
    in->x = (uint8_t)(v & 1);
    in->a = r16(&s);
    in->xr = r16(&s);
    in->yr = r16(&s);
    if (in->x) { in->xr &= 0xFF; in->yr &= 0xFF; }   /* hardware clears them with X=1 */
    const uint8_t rnd = (uint8_t)splitmix(&s);
    uint8_t p = (uint8_t)((base_p & ~c->flag_mask) | (rnd & c->flag_mask));
    p = (uint8_t)((p & ~0x30) | (in->m << 5) | (in->x << 4));
    in->p = p;
    const uint64_t r = splitmix(&s);
    switch (c->dp_mode) {
    case FD_FIXED: in->d = c->dp; break;
    case FD_RANDOM: in->d = (r & 1) ? (uint16_t)(r >> 16) : (uint16_t)((r >> 16) & 0xFF00); break;
    default: in->d = base_d;
    }
    switch (c->db_mode) {
    case FD_FIXED: in->db = c->db; break;
    case FD_RANDOM: in->db = (uint8_t)(r >> 40); break;
    case FD_TARGET_BANK: in->db = (uint8_t)(target >> 16); break;
    default: in->db = base_db;
    }
    return 1;
}

void fd_fill_ram(const FdConfig *c, uint32_t target, int trial, uint8_t *wram) {
    uint64_t s = trial_state(c, target, trial, 2);
    for (int i = 0; i < c->nram; i++)
        for (uint32_t a = c->ram[i].lo; a <= c->ram[i].hi && a < FD_WRAM_SIZE; a++)
            wram[a] = (uint8_t)(splitmix(&s) >> 24);
}

/* ── comparison ───────────────────────────────────────────────────────── */

static const char *const k_class_names[FD_NCLASSES] = {
    "pass", "pass_dead_stack", "machine_only", "FAIL", "hw_timing", "unisolated",
    "hung_interp", "hung_compiled", "hung_both", "no_return", "open_bus"};
const char *fd_class_name(int cls) {
    return cls >= 0 && cls < FD_NCLASSES ? k_class_names[cls] : "?";
}
int fd_class_fails(int cls) {
    return cls == FD_FAIL || cls == FD_HUNG_INTERP || cls == FD_HUNG_COMPILED;
}

static int system_bank(uint8_t bank) { return bank < 0x40 || (bank >= 0x80 && bank < 0xC0); }

int fd_timing_read(uint32_t addr) {
    const uint8_t bank = (uint8_t)(addr >> 16);
    const uint16_t a = (uint16_t)addr;
    if (!system_bank(bank)) return 0;
    return a == 0x2137 || (a >= 0x213C && a <= 0x213F) ||      /* beam latch, counters, PPU status */
           (a >= 0x2140 && a <= 0x217F) ||                      /* APU ports */
           (a >= 0x4210 && a <= 0x4212) ||                      /* NMI/IRQ flags, HVBJOY */
           (a >= 0x3000 && a < 0x4000) ||                       /* coprocessor windows (SuperFX, SA-1) */
           (a >= 0x6000 && a < 0x8000 && bank < 0x40);          /* DSP/Cx4 windows on LoROM carts */
}

int fd_open_bus_read(uint32_t addr) {
    const uint16_t a = (uint16_t)addr;
    if (!system_bank((uint8_t)(addr >> 16))) return 0;
    return (a >= 0x2000 && a <= 0x20FF) || (a >= 0x2184 && a <= 0x21FF) || (a >= 0x2200 && a <= 0x2FFF) ||
           (a >= 0x4000 && a <= 0x4015) || (a >= 0x4018 && a <= 0x41FF) || (a >= 0x4220 && a <= 0x42FF) ||
           (a >= 0x4380 && a <= 0x5FFF);
}

/* The first read, in order, that differs between the sides. */
static const FdAccess *next_read(const FdResult *r, unsigned *i) {
    while (*i < r->nlog && r->log[*i].kind == FD_WRITE) (*i)++;
    return *i < r->nlog ? &r->log[(*i)++] : NULL;
}

int fd_unisolated_write(uint32_t addr) {
    const uint16_t a = (uint16_t)addr;
    return system_bank((uint8_t)(addr >> 16)) && a >= 0x2000 && a <= 0x2007;   /* MSU-1 */
}

static int any_read(const FdResult *r, int (*pred)(uint32_t), uint32_t *at) {
    for (unsigned i = 0; i < r->nlog; i++)
        if (r->log[i].kind == FD_READ && pred(r->log[i].addr)) { *at = r->log[i].addr; return 1; }
    return 0;
}
static int any_write(const FdResult *r, int (*pred)(uint32_t), uint32_t *at) {
    for (unsigned i = 0; i < r->nlog; i++)
        if (r->log[i].kind == FD_WRITE && pred(r->log[i].addr)) { *at = r->log[i].addr; return 1; }
    return 0;
}

/* The next write of a log after *pos, or NULL. */
static const FdAccess *next_write(const FdResult *r, unsigned *pos) {
    for (unsigned i = *pos; i < r->nlog; i++)
        if (r->log[i].kind == FD_WRITE) { *pos = i + 1; return &r->log[i]; }
    *pos = r->nlog;
    return NULL;
}

#define APPEND(...) snprintf(detail + strlen(detail), cap - strlen(detail), __VA_ARGS__)

int fd_compare(const FdResult *ip, const FdResult *cp, const FdSection *sections, int nsections,
               size_t machine_diff, char *detail, size_t cap) {
    detail[0] = 0;
    uint32_t at;
    if (any_write(ip, fd_unisolated_write, &at) || any_write(cp, fd_unisolated_write, &at)) {
        APPEND("wrote $%06X, which reaches outside the kept machine", (unsigned)at);
        return FD_UNISOLATED;
    }
    if (ip->status == FD_HUNG || cp->status == FD_HUNG) {
        if (ip->status == FD_HUNG && cp->status == FD_HUNG) {
            APPEND("neither side returned within the budget");
            return FD_HUNG_BOTH;
        }
        if (ip->status == FD_HUNG) {
            APPEND("the interpreter did not return within the budget; compiled %s",
                   cp->status == FD_RETURNED ? "returned" : "did not return normally");
            return cp->status == FD_RETURNED ? FD_HUNG_INTERP : FD_HUNG_BOTH;
        }
        APPEND("compiled code did not return within the budget; the interpreter %s",
               ip->status == FD_RETURNED ? "returned" : "did not return normally");
        return ip->status == FD_RETURNED ? FD_HUNG_COMPILED : FD_HUNG_BOTH;
    }
    if (ip->status != FD_RETURNED || cp->status != FD_RETURNED) {
        APPEND("%s did not return normally (a yield, a deadline or a bail)",
               ip->status != FD_RETURNED ? (cp->status != FD_RETURNED ? "neither side" : "the interpreter")
                                         : "compiled code");
        return FD_NO_RETURN_CLASS;
    }
    int differs = 1;
    if ((ip->p & 0x30) != (cp->p & 0x30) || ip->e != cp->e)
        APPEND("exit width: compiled E%uM%uX%u, interpreted E%uM%uX%u", cp->e, (cp->p >> 5) & 1,
               (cp->p >> 4) & 1, ip->e, (ip->p >> 5) & 1, (ip->p >> 4) & 1);
    else if (ip->p != cp->p)
        APPEND("P: compiled %02X, interpreted %02X", cp->p, ip->p);
    else if (ip->a != cp->a || ip->x != cp->x || ip->y != cp->y)
        APPEND("A/X/Y: compiled %04X/%04X/%04X, interpreted %04X/%04X/%04X", cp->a, cp->x, cp->y, ip->a, ip->x,
               ip->y);
    else if (ip->s != cp->s || ip->d != cp->d || ip->db != cp->db || ip->pb != cp->pb)
        APPEND("S/D/DB/PB: compiled %04X/%04X/%02X/%02X, interpreted %04X/%04X/%02X/%02X", cp->s, cp->d, cp->db,
               cp->pb, ip->s, ip->d, ip->db, ip->pb);
    else
        differs = 0;
    int dead_only = 0;
    if (!differs) {
        /* All of WRAM. The stack under the exit S is dead: bytes there are
         * only reported when nothing else differs. */
        unsigned n = 0, live = 0, first = 0, first_live = 0;
        const unsigned s = cp->s;
        for (unsigned a = 0; a < FD_WRAM_SIZE; a++) {
            if (ip->wram[a] == cp->wram[a]) continue;
            if (!n++) first = a;
            const int dead = a < 0x2000u && a <= s && a + 0x200u > s;
            if (!dead && !live++) first_live = a;
        }
        if (live) {
            APPEND("WRAM: %u bytes differ, first $%02X:%04X compiled %02X interpreted %02X", live,
                   0x7E + (first_live >> 16), first_live & 0xFFFFu, cp->wram[first_live], ip->wram[first_live]);
            differs = 1;
        } else if (n) {
            dead_only = 1;
            APPEND("dead stack only: %u bytes under S=%04X, first $7E:%04X compiled %02X interpreted %02X", n, s,
                   first, cp->wram[first], ip->wram[first]);
        }
    }
    if (!differs) {
        for (int k = 0; k < nsections && !differs; k++) {
            const FdSection *sec = &sections[k];
            for (size_t i = 0; i < sec->len; i++)
                if (ip->aux[sec->off + i] != cp->aux[sec->off + i]) {
                    if (dead_only) detail[0] = 0;
                    APPEND("%s byte $%04X: compiled %02X interpreted %02X", sec->name, (unsigned)i,
                           cp->aux[sec->off + i], ip->aux[sec->off + i]);
                    differs = 1;
                    break;
                }
        }
    }
    if (!differs) {
        /* Writes outside WRAM, in order. */
        unsigned pi = 0, pc = 0, k = 0;
        for (;; k++) {
            const FdAccess *wi = next_write(ip, &pi), *wc = next_write(cp, &pc);
            if (!wi && !wc) break;
            if (!wi || !wc || wi->addr != wc->addr || wi->value != wc->value) {
                if (dead_only) detail[0] = 0;
                char a[40] = "(none)", b[40] = "(none)";
                if (wc) snprintf(a, sizeof a, "$%06X=%02X", (unsigned)wc->addr, wc->value);
                if (wi) snprintf(b, sizeof b, "$%06X=%02X", (unsigned)wi->addr, wi->value);
                APPEND("bus write #%u outside WRAM: compiled %s, interpreted %s", k, a, b);
                differs = 1;
                break;
            }
        }
        if (!differs && (ip->overflow || cp->overflow)) {
            if (dead_only) detail[0] = 0;
            APPEND("note: the bus log overflowed (%u entries); later writes not compared", ip->cap);
        }
    }
    if (differs) {
        /* Both sides start from one machine, so the reads agree until the
         * paths part; a read that returns different values at the same
         * address explains what follows. Open bus is the usual one: the
         * interpreter's bus carries instruction fetches, compiled code's
         * does not. */
        unsigned ri = 0, rc = 0;
        for (;;) {
            const FdAccess *a = next_read(ip, &ri), *b = next_read(cp, &rc);
            if (!a || !b || a->addr != b->addr) break;
            if (a->value != b->value) {
                if (a->kind == FD_READ_OPEN || fd_open_bus_read(a->addr)) {
                    APPEND(" [read open bus $%06X: compiled %02X, interpreted %02X]", (unsigned)a->addr, b->value,
                           a->value);
                    return FD_OPEN_BUS;
                }
                break;
            }
        }
        if (any_read(ip, fd_timing_read, &at) || any_read(cp, fd_timing_read, &at)) {
            APPEND(" [read timing-dependent hardware $%06X]", (unsigned)at);
            return FD_HW_TIMING;
        }
        return FD_FAIL;
    }
    if (dead_only) return FD_PASS_DEAD_STACK;
    if (machine_diff) {
        APPEND("serialized machine differs at offset %zu (APU, DMA, PPU or CPU registers)", machine_diff - 1);
        return FD_MACHINE_ONLY;
    }
    return FD_PASS;
}

/* ── report ───────────────────────────────────────────────────────────── */

void fd_report_trial(FILE *out, FILE *csv, const FdConfig *c, uint32_t target, int trial,
                     const FdInput *in, int cls, const char *detail, FdTally *t) {
    t->n[cls]++;
    if (csv)
        fprintf(csv, "%06X,%llu,%d,M%uX%u,%04X,%04X,%04X,%02X,%04X,%02X,%s,\"%s\"\n", (unsigned)target,
                (unsigned long long)c->seed, trial, in->m, in->x, in->a, in->xr, in->yr, in->p, in->d, in->db,
                fd_class_name(cls), detail);
    if (cls == FD_PASS || (cls == FD_PASS_DEAD_STACK && c->only_trial < 0) ||
        (cls == FD_MACHINE_ONLY && c->only_trial < 0))
        return;
    if (c->only_trial < 0 && t->printed >= (unsigned)c->max_print) return;
    t->printed++;
    fprintf(out, "[funcdiff] $%06X trial %d %s: M%uX%u A=%04X X=%04X Y=%04X P=%02X D=%04X DB=%02X: %s\n",
            (unsigned)target, trial, fd_class_name(cls), in->m, in->x, in->a, in->xr, in->yr, in->p, in->d, in->db,
            detail);
    if (c->only_trial < 0)
        fprintf(out, "[funcdiff]     rerun: SNESRECOMP_FUNCDIFF=%06X SNESRECOMP_FUNCDIFF_SEED=%llu "
                     "SNESRECOMP_FUNCDIFF_TRIAL=%d\n",
                (unsigned)target, (unsigned long long)c->seed, trial);
}

void fd_report_target(FILE *out, uint32_t target, const FdTally *t) {
    unsigned total = 0;
    for (int k = 0; k < FD_NCLASSES; k++) total += t->n[k];
    fprintf(out, "[funcdiff] $%06X trials=%u pass=%u (dead-stack-only %u, machine-only %u) FAIL=%u hw_timing=%u "
                 "unisolated=%u open_bus=%u hung interp/compiled/both=%u/%u/%u no_return=%u",
            (unsigned)target, total, t->n[FD_PASS] + t->n[FD_PASS_DEAD_STACK] + t->n[FD_MACHINE_ONLY],
            t->n[FD_PASS_DEAD_STACK], t->n[FD_MACHINE_ONLY], t->n[FD_FAIL], t->n[FD_HW_TIMING],
            t->n[FD_UNISOLATED], t->n[FD_OPEN_BUS], t->n[FD_HUNG_INTERP], t->n[FD_HUNG_COMPILED], t->n[FD_HUNG_BOTH],
            t->n[FD_NO_RETURN_CLASS]);
    if (t->clock_delta_n)
        fprintf(out, "; master clocks differ in %u of %u returned trials (mean compiled-interpreted %+.0f)",
                t->clock_delta_nonzero, t->clock_delta_n, (double)t->clock_delta_sum / t->clock_delta_n);
    fprintf(out, "\n");
}
