/* ROM-free test of the per-function differential tester (docs/FUNC_DIFF.md).
 *
 * synth.py recompiles a few synthetic routines with the real v2 emitter; this
 * harness runs them through funcdiff_core exactly as snes/aot_funcdiff.c does
 * in a port (seeded inputs, both sides from identical copies of one machine,
 * fd_compare, the report), with interp816 as the reference. The machine is a
 * flat bus with LoROM mirrors, as in fuzz/insnfuzz/harness.c, plus a budget:
 * compiled code that does not return is stopped at its WatchdogCheck, the
 * interpreter at a step cap.
 *
 *   harness --target 8000 --trials N --seed S [--trial K] [--ram LO:HI] [--budget N]
 *   harness --selftest
 */
#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "common_cpu_infra.h"
#include "cpu_state.h"
#include "cpu_trace.h"
#include "funcdiff_core.h"
#include "interp816.h"

extern const unsigned char g_synth_rom[0x8000], g_synth_interp_rom[0x8000];

/* ---------------------------------------------------------------- bus --- */
#define SPACE 0x1000000u
#define WRAM_BASE 0x7E0000u
static uint8_t *BASE, *MEM[2];
static FdResult *s_log[2];

static uint32_t canon(uint8_t bank, uint16_t addr) {
    uint8_t lo = bank & 0x7F;
    if (bank == 0x7E || bank == 0x7F) return ((uint32_t)bank << 16) | addr;
    if (lo < 0x40) {
        if (addr < 0x2000) return WRAM_BASE | addr;
        if (addr < 0x8000) return addr;
        return ((uint32_t)lo << 16) | addr;
    }
    if (lo < 0x7E) return ((uint32_t)lo << 16) | addr;
    return ((uint32_t)bank << 16) | addr;
}
static int is_hw(uint8_t bank, uint16_t addr) {
    return ((bank & 0x7F) < 0x40) && addr >= 0x2000 && addr < 0x6000;
}
static void note(int side, uint8_t bank, uint16_t addr, uint8_t v, int kind) {
    FdResult *r = s_log[side];
    if (!r) return;
    if (r->nlog < r->cap) {
        r->log[r->nlog].addr = ((uint32_t)bank << 16) | addr;
        r->log[r->nlog].value = v;
        r->log[r->nlog].kind = (uint8_t)kind;
        r->nlog++;
    } else {
        r->overflow = 1;
    }
}
static uint8_t bus_read(int side, uint8_t bank, uint16_t addr) {
    const uint8_t v = MEM[side][canon(bank, addr)];
    if (is_hw(bank, addr)) note(side, bank, addr, v, FD_READ);
    return v;
}
static void bus_write(int side, uint8_t bank, uint16_t addr, uint8_t v) {
    const uint32_t c = canon(bank, addr);
    if (c < WRAM_BASE || c >= WRAM_BASE + FD_WRAM_SIZE) note(side, bank, addr, v, FD_WRITE);
    if (c >= 0x8000 && c < 0x10000) return;      /* ROM */
    MEM[side][c] = v;
}

CpuState g_cpu;
uint8 cpu_read8(CpuState *cpu, uint8 bank, uint16 addr) { return cpu->open_bus = bus_read(0, bank, addr); }
uint16 cpu_read16(CpuState *cpu, uint8 bank, uint16 addr) {
    uint8 lo = bus_read(0, bank, addr), hi = bus_read(0, bank, (uint16)(addr + 1));
    cpu->open_bus = hi;
    return (uint16)(lo | (hi << 8));
}
void cpu_write8(CpuState *cpu, uint8 bank, uint16 addr, uint8 v) { cpu->open_bus = v; bus_write(0, bank, addr, v); }
void cpu_write16(CpuState *cpu, uint8 bank, uint16 addr, uint16 v) {
    bus_write(0, bank, addr, (uint8)v);
    bus_write(0, bank, (uint16)(addr + 1), (uint8)(v >> 8));
    cpu->open_bus = (uint8)(v >> 8);
}
static uint8_t i_read(void *m, uint32_t a) { (void)m; return bus_read(1, (uint8_t)(a >> 16), (uint16_t)a); }
static void i_write(void *m, uint32_t a, uint8_t v) { (void)m; bus_write(1, (uint8_t)(a >> 16), (uint16_t)a, v); }

/* ------------------------------------------------------ runtime seams --- */
uint8 g_memsel;
const char *g_last_recomp_func = "";
int g_recomp_stack_top;
uint16_t g_cpu_entry_s[256];
int snes_frame_counter;
int interp816_opcode_hook(uint32_t pc) { (void)pc; return 0; }

static jmp_buf s_hang;
static long s_watchdog, s_budget = 200000;
void WatchdogCheck(void) { if (++s_watchdog > s_budget) longjmp(s_hang, 1); }
void RecompStackPush(const char *n) { (void)n; if (g_recomp_stack_top < 255) g_recomp_stack_top++; }
void RecompStackPushInterpreter(const char *n) { RecompStackPush(n); }
void RecompStackPop(void) { if (g_recomp_stack_top > 0) g_recomp_stack_top--; }
void RecompStackPopYield(void) { RecompStackPop(); }
void cpu_dbg_funcname(const char *n) { (void)n; }
static int g_tc_valid; static uint16 g_tc_s; static uint8 g_tc_hrv;
void cpu_tailcall_inherit_return_context(uint16_t s, uint8_t hrv) { g_tc_s = s; g_tc_hrv = hrv; g_tc_valid = 1; }
int cpu_take_tailcall_return_context(uint16_t *s, uint8_t *hrv) {
    if (!g_tc_valid) return 0;
    if (s) *s = g_tc_s;
    if (hrv) *hrv = g_tc_hrv;
    g_tc_valid = 0;
    return 1;
}
int cpu_resolve_ancestor_skip(uint16_t ret_s) { (void)ret_s; return -1; }
int interp_bridge_lle_master_deadline_reached(const CpuState *c) { (void)c; return 0; }
int interp_bridge_lle_unwind_pending(void) { return 0; }
int interp_bridge_in_lle_scheduler(void) { return 0; }
void interp_bridge_irq_poll_sampled(CpuState *c, uint8 i) { (void)c; (void)i; }
int interp_bridge_return_targets_owner(uint16 a, uint16 b) { (void)a; (void)b; return 0; }
int interp_bridge_has_direct_paired_bounce(void) { return 0; }
int cpu_dispatch_has_entry(CpuState *c, uint32 pc) { (void)c; (void)pc; return 0; }
int cpu_dispatch_pc_matches(uint32 a, uint32 b) { return (a & 0xFFFFFFu) == (b & 0xFFFFFFu); }

static int s_returned, s_handed_off;
static RecompReturn exit_to(uint32 pc24) { s_returned = 1; g_cpu.PB = (uint8)(pc24 >> 16); return RECOMP_RETURN_NORMAL; }
static RecompReturn hand_off(void) { s_handed_off = 1; return RECOMP_RETURN_NORMAL; }
RecompReturn cpu_dispatch_pc_from(CpuState *c, uint32 pc, uint16 r, uint32 s) { (void)c; (void)r; (void)s; return exit_to(pc); }
RecompReturn cpu_dispatch_pc(CpuState *c, uint32 pc, uint16 r) { (void)c; (void)r; return exit_to(pc); }
RecompReturn interp_tier_dispatch_rewritten_return(CpuState *c, uint32 pc, uint32 s) { (void)c; (void)s; return exit_to(pc); }
RecompReturn interp_tier_dispatch_popped_return(CpuState *c, uint32 pc, uint32 s, uint16 r) { (void)c; (void)s; (void)r; return exit_to(pc); }
RecompReturn interp_tier_dispatch_tail(CpuState *c, uint32 pc, uint32 s, uint16 e, uint8 h) { (void)c; (void)s; (void)e; (void)h; return exit_to(pc); }
RecompReturn interp_bridge_aot_rti(CpuState *c, uint32 pc) { (void)c; return exit_to(pc); }
RecompReturn interp_bridge_lle_yield_unwind(CpuState *c, uint32 pc) { (void)c; (void)pc; return hand_off(); }
RecompReturn interp_tier_dispatch_balanced(CpuState *c, uint32 t, uint32 s, uint16 e, uint8 h, bool i) {
    (void)c; (void)t; (void)s; (void)e; (void)h; (void)i; return hand_off();
}
RecompReturn cpu_unresolved_abandon_balanced(CpuState *c, uint32 s, uint16 e, uint8 h) { (void)c; (void)s; (void)e; (void)h; return hand_off(); }
RecompReturn interp_tier_run_call_frame(CpuState *c, uint32 t, uint32 s, uint8 f, uint32 *r) { (void)c; (void)t; (void)s; (void)f; (void)r; return hand_off(); }
RecompReturn cpu_dispatch_call_pc(CpuState *c, uint32 pc, uint32 s) { (void)c; (void)pc; (void)s; return hand_off(); }

/* The synthetic routines, by entry and variant (synth.py). */
#define V(pc) RecompReturn bank_00_##pc##_M0X0(CpuState *), bank_00_##pc##_M0X1(CpuState *), \
                           bank_00_##pc##_M1X0(CpuState *), bank_00_##pc##_M1X1(CpuState *);
V(8000) V(8040) V(8060) V(8080)
#undef V
typedef RecompReturn (*Fn)(CpuState *);
static const struct { uint32_t pc; Fn v[4]; } k_fns[] = {
#define R(pc) {0x##pc, {bank_00_##pc##_M0X0, bank_00_##pc##_M0X1, bank_00_##pc##_M1X0, bank_00_##pc##_M1X1}},
    R(8000) R(8040) R(8060) R(8080)
#undef R
};

/* ------------------------------------------------------------- trials --- */
#define BASE_S 0x1FF0
#define RET 0x00C000u

static void prepare(int side, const FdConfig *c, uint32_t target, int trial, const FdInput *in) {
    memcpy(MEM[side], BASE, SPACE);
    memcpy(MEM[side] + 0x8000, side ? g_synth_interp_rom : g_synth_rom, 0x8000);
    fd_fill_ram(c, target, trial, MEM[side] + WRAM_BASE);
    const uint16_t ret = (uint16_t)(RET - 1);
    MEM[side][WRAM_BASE + BASE_S] = (uint8_t)(ret >> 8);
    MEM[side][WRAM_BASE + BASE_S - 1] = (uint8_t)ret;
    (void)in;
}

static void finish(int side, FdResult *r, uint16 a, uint16 x, uint16 y, uint16 s, uint16 d, uint8 db, uint8 pb,
                   uint8 p, uint8 e, uint64_t clocks) {
    r->a = a; r->x = x; r->y = y; r->s = s; r->d = d; r->db = db; r->pb = pb; r->p = p; r->e = e;
    r->clocks = clocks;
    memcpy(r->wram, MEM[side] + WRAM_BASE, FD_WRAM_SIZE);
}

static void run_compiled(Fn fn, const FdInput *in, FdResult *r) {
    memset(&g_cpu, 0, sizeof g_cpu);
    g_cpu.ram = MEM[0] + WRAM_BASE;
    g_cpu.A = in->a; g_cpu.X = in->xr; g_cpu.Y = in->yr; g_cpu.D = in->d; g_cpu.DB = in->db;
    g_cpu.S = BASE_S - 2; g_cpu.PB = 0; g_cpu.P = in->p;
    cpu_p_to_mirrors(&g_cpu);
    g_cpu.host_return_valid = 0;          /* reached by dispatch: the RTS dispatches its pop */
    g_recomp_stack_top = 0; g_tc_valid = 0; s_returned = s_handed_off = 0; s_watchdog = 0;
    r->status = FD_NO_RETURN; r->nlog = 0; r->overflow = 0;
    s_log[0] = r;
    if (!setjmp(s_hang)) {
        fn(&g_cpu);
        r->status = s_returned && !s_handed_off ? FD_RETURNED : FD_NO_RETURN;
    } else {
        r->status = FD_HUNG;
    }
    s_log[0] = NULL;
    cpu_mirrors_to_p(&g_cpu);
    finish(0, r, g_cpu.A, g_cpu.X, g_cpu.Y, g_cpu.S, g_cpu.D, g_cpu.DB, g_cpu.PB, g_cpu.P, g_cpu.emulation,
           g_cpu.cycles);
}

static void run_interp(Interp816 *ip, uint32_t target, const FdInput *in, FdResult *r) {
    memset(ip, 0, sizeof *ip);
    ip->read = i_read; ip->write = i_write;
    ip->a = in->a; ip->x = in->xr; ip->y = in->yr; ip->dp = in->d; ip->db = in->db;
    ip->sp = BASE_S - 2; ip->k = (uint8_t)(target >> 16); ip->pc = (uint16_t)target;
    ip->n = (in->p >> 7) & 1; ip->v = (in->p >> 6) & 1; ip->mf = (in->p >> 5) & 1; ip->xf = (in->p >> 4) & 1;
    ip->d = (in->p >> 3) & 1; ip->i = (in->p >> 2) & 1; ip->z = (in->p >> 1) & 1; ip->c = in->p & 1;
    r->status = FD_HUNG; r->nlog = 0; r->overflow = 0;
    s_log[1] = r;
    uint64_t cyc = 0;
    for (long steps = 0; steps < s_budget * 8; steps++) {
        cyc += (uint64_t)interp816_runOpcode(ip);
        if (ip->sp > BASE_S - 2) { r->status = FD_RETURNED; break; }
    }
    s_log[1] = NULL;
    const uint8_t p = (uint8_t)((ip->n << 7) | (ip->v << 6) | (ip->mf << 5) | (ip->xf << 4) | (ip->d << 3) |
                                (ip->i << 2) | (ip->z << 1) | ip->c);
    finish(1, r, ip->a, ip->x, ip->y, ip->sp, ip->dp, ip->db, ip->k, p, ip->e, cyc);
}

static int alloc_result(FdResult *r) {
    memset(r, 0, sizeof *r);
    r->wram = malloc(FD_WRAM_SIZE);
    r->cap = 4096;
    r->log = malloc(r->cap * sizeof *r->log);
    return r->wram && r->log;
}

/* ----------------------------------------------------------- selftest --- */
static int s_bad;
#define CHECK(cond) do { if (!(cond)) { printf("SELFTEST FAIL line %d: %s\n", __LINE__, #cond); s_bad = 1; } } while (0)

static int selftest(void) {
    FdConfig c;
    char err[128];
    CHECK(fd_config_parse(&c, "80:8000,$018000", "50", "7", NULL, "7E0010:7E0020,7F0000:0003", "M1X1,M0X0", "pb",
                          NULL, "nvzcd", "jsl", NULL, NULL, err, sizeof err));
    CHECK(c.ntargets == 2 && c.targets[0] == 0x808000 && c.targets[1] == 0x018000);
    CHECK(c.nram == 2 && c.ram[0].lo == 0x10 && c.ram[0].hi == 0x20 && c.ram[1].lo == 0x10000 && c.ram[1].hi == 0x10003);
    CHECK(c.mx_allowed == ((1 << 3) | 1) && c.db_mode == FD_TARGET_BANK && c.call == 3 && c.flag_mask == 0xCB);
    CHECK(!fd_config_parse(&c, "8000", NULL, NULL, NULL, "7E0020:7E0010", NULL, NULL, NULL, NULL, NULL, NULL, NULL,
                           err, sizeof err));
    CHECK(!fd_config_parse(&c, "8000", NULL, NULL, NULL, "700000:700010", NULL, NULL, NULL, NULL, NULL, NULL, NULL,
                           err, sizeof err));
    CHECK(!fd_config_parse(&c, "", NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, err, sizeof err));
    fd_config_parse(&c, "8000", "1000", "3", NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, err, sizeof err);
    int seen[4] = {0};
    for (int t = 0; t < 1000; t++) {
        FdInput a, b;
        CHECK(fd_make_input(&c, 0x8000, t, 0xF, 0x00, 0x1234, 0x7E, &a));
        fd_make_input(&c, 0x8000, t, 0xF, 0x00, 0x1234, 0x7E, &b);
        CHECK(!memcmp(&a, &b, sizeof a));                       /* a pure function of the trial */
        if (a.x) CHECK(a.xr < 0x100 && a.yr < 0x100);           /* X=1 clears the high bytes */
        CHECK(((a.p >> 5) & 1) == a.m && ((a.p >> 4) & 1) == a.x);
        CHECK((a.p & 0x0C) == 0 && a.d == 0x1234 && a.db == 0x7E);  /* D and I kept, as are D and DB */
        seen[(a.m << 1) | a.x]++;
    }
    for (int v = 0; v < 4; v++) CHECK(seen[v] > 150);
    FdInput only;
    CHECK(fd_make_input(&c, 0x8000, 0, 0x8, 0, 0, 0, &only) && only.m == 1 && only.x == 1);
    CHECK(!fd_make_input(&c, 0x8000, 0, 0x0, 0, 0, 0, &only));
    /* The comparison classes. */
    FdResult i, n;
    alloc_result(&i); alloc_result(&n);
    memset(i.wram, 0, FD_WRAM_SIZE); memset(n.wram, 0, FD_WRAM_SIZE);
    i.status = n.status = FD_RETURNED; i.s = n.s = 0x1F00; i.p = n.p = 0x30;
    char d[512];
    CHECK(fd_compare(&i, &n, NULL, 0, 0, d, sizeof d) == FD_PASS);
    CHECK(fd_compare(&i, &n, NULL, 0, 5, d, sizeof d) == FD_MACHINE_ONLY);
    n.wram[0x1E80] = 1;                                         /* under S: dead stack */
    CHECK(fd_compare(&i, &n, NULL, 0, 0, d, sizeof d) == FD_PASS_DEAD_STACK);
    n.wram[0x1F80] = 1;                                         /* above S: live */
    CHECK(fd_compare(&i, &n, NULL, 0, 0, d, sizeof d) == FD_FAIL && strstr(d, "$7E:1F80"));
    i.log[i.nlog++] = (FdAccess){0x004212, 0x80, FD_READ};
    CHECK(fd_compare(&i, &n, NULL, 0, 0, d, sizeof d) == FD_HW_TIMING);
    n.wram[0x1F80] = 0; n.wram[0x1E80] = 0;
    n.log[n.nlog++] = (FdAccess){0x002118, 0x55, FD_WRITE};
    CHECK(fd_compare(&i, &n, NULL, 0, 0, d, sizeof d) == FD_HW_TIMING && strstr(d, "bus write #0"));
    i.nlog = 0;
    CHECK(fd_compare(&i, &n, NULL, 0, 0, d, sizeof d) == FD_FAIL && strstr(d, "compiled $002118=55"));
    n.log[0] = (FdAccess){0x002002, 0x01, FD_WRITE};             /* MSU-1 */
    CHECK(fd_compare(&i, &n, NULL, 0, 0, d, sizeof d) == FD_UNISOLATED);
    n.nlog = 0; n.a = 1;
    i.log[0] = (FdAccess){0x0120B5, 0x1F, FD_READ};              /* open bus: the last fetch vs. the last data */
    n.log[0] = (FdAccess){0x0120B5, 0x8D, FD_READ};
    i.nlog = n.nlog = 1;
    CHECK(fd_compare(&i, &n, NULL, 0, 0, d, sizeof d) == FD_OPEN_BUS && !fd_class_fails(FD_OPEN_BUS));
    i.log[0].addr = n.log[0].addr = 0x004218;                    /* a register: the machines parted earlier */
    CHECK(fd_compare(&i, &n, NULL, 0, 0, d, sizeof d) == FD_FAIL);
    i.nlog = n.nlog = 0;
    CHECK(fd_compare(&i, &n, NULL, 0, 0, d, sizeof d) == FD_FAIL && strstr(d, "A/X/Y"));
    n.status = FD_HUNG;
    CHECK(fd_compare(&i, &n, NULL, 0, 0, d, sizeof d) == FD_HUNG_COMPILED && fd_class_fails(FD_HUNG_COMPILED));
    i.status = FD_HUNG;
    CHECK(fd_compare(&i, &n, NULL, 0, 0, d, sizeof d) == FD_HUNG_BOTH && !fd_class_fails(FD_HUNG_BOTH));
    printf("selftest %s\n", s_bad ? "FAILED" : "ok");
    return s_bad;
}

int main(int argc, char **argv) {
    const char *target = "8000", *trials = "100", *seed = "1", *trial = NULL, *ram = NULL;
    for (int k = 1; k < argc; k++) {
        if (!strcmp(argv[k], "--selftest")) return selftest();
        if (k + 1 >= argc) break;
        if (!strcmp(argv[k], "--target")) target = argv[++k];
        else if (!strcmp(argv[k], "--trials")) trials = argv[++k];
        else if (!strcmp(argv[k], "--seed")) seed = argv[++k];
        else if (!strcmp(argv[k], "--trial")) trial = argv[++k];
        else if (!strcmp(argv[k], "--ram")) ram = argv[++k];
        else if (!strcmp(argv[k], "--budget")) s_budget = atol(argv[++k]);
    }
    FdConfig c;
    char err[256];
    if (!fd_config_parse(&c, target, trials, seed, trial, ram, NULL, NULL, NULL, NULL, NULL, NULL, "1000", err,
                         sizeof err)) {
        fprintf(stderr, "%s\n", err);
        return 2;
    }
    Fn *fns = NULL;
    for (unsigned k = 0; k < sizeof k_fns / sizeof k_fns[0]; k++)
        if (k_fns[k].pc == c.targets[0]) fns = (Fn *)k_fns[k].v;
    if (!fns) { fprintf(stderr, "no routine at %06X\n", c.targets[0]); return 2; }
    BASE = malloc(SPACE); MEM[0] = malloc(SPACE); MEM[1] = malloc(SPACE);
    FdResult ip, cp;
    if (!BASE || !MEM[0] || !MEM[1] || !alloc_result(&ip) || !alloc_result(&cp)) return 2;
    uint64_t s = 0x9E3779B97F4A7C15ull;
    for (uint32_t k = 0; k < SPACE; k += 8) { s ^= s << 13; s ^= s >> 7; s ^= s << 17; memcpy(BASE + k, &s, 8); }
    Interp816 *interp = interp816_init(NULL, i_read, i_write);
    FdTally tally;
    memset(&tally, 0, sizeof tally);
    int failing = 0;
    for (int t = 0; t < c.trials; t++) {
        if (c.only_trial >= 0 && t != c.only_trial) continue;
        FdInput in;
        fd_make_input(&c, c.targets[0], t, 0xF, 0x00, 0x0000, 0x00, &in);
        prepare(0, &c, c.targets[0], t, &in);
        prepare(1, &c, c.targets[0], t, &in);
        run_compiled(fns[(in.m << 1) | in.x], &in, &cp);
        run_interp(interp, c.targets[0], &in, &ip);
        char detail[512];
        const int cls = fd_compare(&ip, &cp, NULL, 0, 0, detail, sizeof detail);
        fd_report_trial(stdout, NULL, &c, c.targets[0], t, &in, cls, detail, &tally);
        failing |= fd_class_fails(cls);
    }
    fd_report_target(stdout, c.targets[0], &tally);
    return failing;
}
