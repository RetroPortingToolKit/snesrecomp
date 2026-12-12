/* Per-function differential tester (SNESRECOMP_FUNCDIFF, docs/FUNC_DIFF.md).
 *
 * At one frame boundary of a run (after --load-state, or N frames into a
 * scripted run) the machine is kept. Then, for every target function and
 * every trial, the inputs are randomised from (seed, target, trial) and the
 * function is called twice from identical copies of that machine: once with
 * every instruction interpreted (interp816, hle_func PCs running their ROM
 * bytes), once through its compiled body. Each run happens inside a budgeted
 * guest scope, so a run that does not return is stopped and reported. The
 * exits are compared: A X Y S D DB PB P and E, all of WRAM, VRAM, CGRAM and
 * OAM, the ordered list of bus writes outside WRAM, and the serialized
 * machine. The process then exits; nothing of the trials reaches the game.
 *
 * The comparison, the inputs and the report are funcdiff_core.c. */
#include "aot_funcdiff.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "common_cpu_infra.h"
#include "common_rtl.h"
#include "cpu_state.h"
#include "funcdiff_core.h"
#include "interp_bridge.h"
#include "ppu.h"

#define FD_LOG_CAP 65536u
#define FD_AUX_LEN (0x10000u + 0x200u + 0x200u + 0x20u)

static const FdSection k_sections[] = {
    {"VRAM", 0, 0x10000},
    {"CGRAM", 0x10000, 0x200},
    {"OAM", 0x10200, 0x200},
    {"high OAM", 0x10400, 0x20},
};

static FdResult *s_log_into;              /* the run being recorded */

static void observe(uint8 bank, uint16 addr, uint8 value, int write) {
    FdResult *r = s_log_into;
    if (!r) return;
    if (r->nlog < r->cap) {
        FdAccess *a = &r->log[r->nlog++];
        a->addr = ((uint32_t)bank << 16) | addr;
        a->value = value;
        a->kind = write == 1 ? FD_WRITE : write == 2 ? FD_READ_OPEN : FD_READ;
    } else {
        r->overflow = 1;
    }
}

static int result_alloc(FdResult *r) {
    memset(r, 0, sizeof *r);
    r->wram = malloc(FD_WRAM_SIZE);
    r->aux = malloc(FD_AUX_LEN);
    r->log = malloc(FD_LOG_CAP * sizeof *r->log);
    r->aux_len = FD_AUX_LEN;
    r->cap = FD_LOG_CAP;
    return r->wram && r->aux && r->log;
}

static void result_reset(FdResult *r) {
    r->status = FD_NO_RETURN;
    r->nlog = 0;
    r->overflow = 0;
}

/* The machine as it is now into r (registers, memories). */
static void capture(FdResult *r, uint64_t clock0) {
    CpuState c = g_cpu;
    cpu_mirrors_to_p(&c);
    r->a = c.A; r->x = c.X; r->y = c.Y; r->s = c.S; r->d = c.D;
    r->db = c.DB; r->pb = c.PB; r->p = c.P; r->e = c.emulation ? 1 : 0;
    r->clocks = c.master_cycles - clock0;
    memcpy(r->wram, g_ram, FD_WRAM_SIZE);
    if (g_ppu) {
        memcpy(r->aux, g_ppu->vram, 0x10000);
        memcpy(r->aux + 0x10000, g_ppu->cgram, 0x200);
        memcpy(r->aux + 0x10200, g_ppu->oam, 0x200);
        memcpy(r->aux + 0x10400, g_ppu->highOam, 0x20);
    } else {
        memset(r->aux, 0, FD_AUX_LEN);
    }
}

typedef struct RunCtx {
    uint32_t target;
    uint8_t frame;
    uint8_t ret_bank;
    uint16_t s_call;                      /* S before the return frame was pushed */
    int interpreted;
    uint64_t clocks;
    FdResult *r;
    void **machine_out;
    volatile int entered, finished;
} RunCtx;

static bool run_cb(void *p) {
    RunCtx *ctx = p;
    ctx->entered = 1;
    const uint64_t clock0 = g_cpu.master_cycles;
    s_log_into = ctx->r;
    const int ok = interp_bridge_oracle_run_call(&g_cpu, ctx->target, ctx->frame, ctx->interpreted, ctx->clocks);
    s_log_into = NULL;
    /* A compiled RTL that host-returns leaves PB to its caller, which sets
     * it to the return bank (the JSL envelope, the bridge after a bounce):
     * do as they do. */
    if (!ctx->interpreted && ctx->frame == 3 && g_cpu.S == ctx->s_call) g_cpu.PB = ctx->ret_bank;
    ctx->r->status = ok ? FD_RETURNED : FD_NO_RETURN;
    capture(ctx->r, clock0);
    if (ctx->machine_out) *ctx->machine_out = RtlOracleSave();
    ctx->finished = 1;
    return true;
}

static uint32_t s_budget = 5000000u;      /* about 80 frames of guest instructions */
static uint16_t s_stack;                  /* 0: the machine's S */
static uint64_t s_clocks = 60ull * 357368ull;
static int s_scope_refused_noted;
static int s_localise = 1;                /* failing trials localised per target */

/* Restore the kept machine, apply the trial's inputs and push the return
 * frame, then run one side. */
static void run_side(const void *machine, const void *bridge, const FdConfig *c, uint32_t target, int trial,
                     const FdInput *in, uint8_t frame, int interpreted, FdResult *r, void **machine_out) {
    RtlOracleLoad(machine);
    interp_bridge_oracle_restore(bridge);
    g_cpu.A = in->a; g_cpu.X = in->xr; g_cpu.Y = in->yr; g_cpu.D = in->d; g_cpu.DB = in->db;
    g_cpu.PB = (uint8_t)(target >> 16);   /* the caller's bank, as for a JSR (and the RTL's default) */
    if (s_stack) g_cpu.S = s_stack;
    g_cpu.P = in->p;
    cpu_p_to_mirrors(&g_cpu);
    g_cpu.emulation = 0;
    fd_fill_ram(c, target, trial, g_ram);
    const uint16_t s_call = g_cpu.S;
    const uint32_t ret = (c->ret_set ? c->ret : ((target & 0xFF0000u) | 0x8000u)) - 1u;
    if (frame == 3) { cpu_write8(&g_cpu, 0, g_cpu.S, (uint8_t)(ret >> 16)); g_cpu.S--; }
    cpu_write8(&g_cpu, 0, g_cpu.S, (uint8_t)(ret >> 8)); g_cpu.S--;
    cpu_write8(&g_cpu, 0, g_cpu.S, (uint8_t)ret); g_cpu.S--;
    result_reset(r);
    if (machine_out) *machine_out = NULL;
    RunCtx ctx = {target, frame, (uint8_t)(ret >> 16), s_call, interpreted, s_clocks, r, machine_out, 0, 0};
    g_cpu_bus_observer = observe;
    const bool ran = RtlGuestScopeRun(run_cb, &ctx, s_budget);
    (void)ran;
    if (!ctx.entered) {
        /* The scope refuses inside a guest call or interrupt; run without
         * the checkpoint budget (the clock deadline and the interpreter's
         * step cap still bound it). */
        if (!s_scope_refused_noted++)
            fprintf(stderr, "[funcdiff] note: the guest scope is unavailable here; runs are bounded only by "
                            "the clock deadline and the interpreter step cap\n");
        RtlOracleSpeculative(true);
        run_cb(&ctx);
        RtlOracleSpeculative(false);
    } else if (!ctx.finished) {
        r->status = FD_HUNG;
        s_log_into = NULL;
    }
    g_cpu_bus_observer = NULL;
    RtlOracleLoad(machine);
    interp_bridge_oracle_restore(bridge);
}

/* Which compiled body makes the difference. The trial is rerun with the
 * target interpreted and exactly one compiled body allowed (with whatever it
 * calls from compiled code); each body is one the all-interpreted run called.
 * The bodies that reproduce the difference on their own are reported, in the
 * order they were first called; if none does, the difference is in the
 * target's own compiled body (or needs two bodies together). */
#define FD_LOCALISE_MAX 64
static uint32_t s_cand[FD_LOCALISE_MAX];
static unsigned s_cand_n;
static int s_cand_overflow;
static void note_candidate(uint32_t key) {
    for (unsigned i = 0; i < s_cand_n; i++)
        if (s_cand[i] == key) return;
    if (s_cand_n < FD_LOCALISE_MAX) s_cand[s_cand_n++] = key;
    else s_cand_overflow = 1;
}

static void localise(const void *machine, const void *bridge, const FdConfig *c, uint32_t target, int trial,
                     const FdInput *in, uint8_t frame, const FdResult *ip, FdResult *scratch) {
    s_cand_n = 0;
    s_cand_overflow = 0;
    const uint32_t none = 0;
    interp_bridge_oracle_allow(&none, 0, 1);
    g_interp_bridge_oracle_candidate = note_candidate;
    run_side(machine, bridge, c, target, trial, in, frame, 2, scratch, NULL);
    g_interp_bridge_oracle_candidate = NULL;
    char line[600];
    int at = snprintf(line, sizeof line, "[funcdiff]     localise: ");
    unsigned found = 0, tested = 0;
    for (unsigned i = 0; i < s_cand_n; i++) {
        if ((s_cand[i] >> 3) == (target & 0xFFFFFFu)) continue;   /* a recursive call */
        interp_bridge_oracle_allow(&s_cand[i], 1, 1);
        run_side(machine, bridge, c, target, trial, in, frame, 2, scratch, NULL);
        tested++;
        char d[512];
        const int cls = fd_compare(ip, scratch, k_sections, 4, 0, d, sizeof d);
        if (cls != FD_PASS && cls != FD_PASS_DEAD_STACK && at < (int)sizeof line - 40) {
            const uint32_t k = s_cand[i];
            at += snprintf(line + at, sizeof line - at, "%s$%06X M%uX%u", found ? ", " : "compiled alone, ",
                           (unsigned)(k >> 3), (unsigned)((k >> 1) & 1), (unsigned)(k & 1));
            found++;
        }
    }
    interp_bridge_oracle_allow(NULL, 0, 0);
    if (found)
        snprintf(line + at, sizeof line - at, " reproduce%s it (of %u compiled callee%s%s)", found == 1 ? "s" : "",
                 tested, tested == 1 ? "" : "s", s_cand_overflow ? ", list truncated" : "");
    else
        snprintf(line + at, sizeof line - at,
                 "none of its %u compiled callee%s reproduces it alone; the difference is in $%06X's own compiled "
                 "body (or needs several bodies together)",
                 tested, tested == 1 ? "" : "s", (unsigned)target);
    fprintf(stdout, "%s\n", line);
}

static uint8_t compiled_variants(uint32_t target) {
    const CpuState keep = g_cpu;
    uint8_t v = 0;
    for (unsigned mx = 0; mx < 4; mx++) {
        g_cpu.m_flag = (uint8)(mx >> 1);
        g_cpu.x_flag = (uint8)(mx & 1);
        g_cpu.emulation = 0;
        if (cpu_dispatch_has_entry(&g_cpu, target)) v |= (uint8_t)(1u << mx);
    }
    g_cpu = keep;
    return v;
}

static const char *env(const char *name) {
    const char *v = getenv(name);
    return v && *v ? v : NULL;
}

static int run_all(void) {
    FdConfig cfg;
    char err[256] = "";
    /* SNESRECOMP_FUNCDIFF_SEED: seed for the random trial inputs (default 1).
     * SNESRECOMP_FUNCDIFF_TRIAL: run only this trial number, to reproduce one report line.
     * SNESRECOMP_FUNCDIFF_DP: direct page D for each trial: keep (default), random, or a hex value. */
    if (!fd_config_parse(&cfg, env("SNESRECOMP_FUNCDIFF"), env("SNESRECOMP_FUNCDIFF_TRIALS"),
                         env("SNESRECOMP_FUNCDIFF_SEED"), env("SNESRECOMP_FUNCDIFF_TRIAL"),
                         env("SNESRECOMP_FUNCDIFF_RAM"), env("SNESRECOMP_FUNCDIFF_MX"), env("SNESRECOMP_FUNCDIFF_DB"),
                         env("SNESRECOMP_FUNCDIFF_DP"), getenv("SNESRECOMP_FUNCDIFF_FLAGS"),
                         env("SNESRECOMP_FUNCDIFF_CALL"), env("SNESRECOMP_FUNCDIFF_RET"),
                         env("SNESRECOMP_FUNCDIFF_MAX_PRINT"), err, sizeof err)) {
        fprintf(stderr, "[funcdiff] %s\n", err);
        return 2;
    }
    if (env("SNESRECOMP_FUNCDIFF_LOCALISE")) s_localise = atoi(env("SNESRECOMP_FUNCDIFF_LOCALISE"));
    if (env("SNESRECOMP_FUNCDIFF_BUDGET")) s_budget = (uint32_t)strtoul(env("SNESRECOMP_FUNCDIFF_BUDGET"), NULL, 0);
    if (env("SNESRECOMP_FUNCDIFF_FRAMES"))
        s_clocks = (uint64_t)strtoull(env("SNESRECOMP_FUNCDIFF_FRAMES"), NULL, 0) * 357368ull;
    const char *dump = env("SNESRECOMP_FUNCDIFF_WRAM");
    if (dump) {
        FILE *f = fopen(dump, "rb");
        size_t n = f ? fread(g_ram, 1, FD_WRAM_SIZE, f) : 0;
        if (f) fclose(f);
        if (n != FD_WRAM_SIZE) {
            fprintf(stderr, "[funcdiff] cannot read 128 KiB of WRAM from %s\n", dump);
            return 2;
        }
    }
    FILE *csv = NULL;
    /* SNESRECOMP_FUNCDIFF_OUT: write one CSV row per trial to this file. */
    const char *out = env("SNESRECOMP_FUNCDIFF_OUT");
    if (out && (csv = fopen(out, "w")))
        fprintf(csv, "target,seed,trial,variant,a,x,y,p,d,db,result,detail\n");

    FdResult *ip = calloc(1, sizeof *ip), *cp = calloc(1, sizeof *cp), *ip2 = calloc(1, sizeof *ip2);
    if (!ip || !cp || !ip2 || !result_alloc(ip) || !result_alloc(cp) || !result_alloc(ip2)) {
        fprintf(stderr, "[funcdiff] out of memory\n");
        return 2;
    }
    void *machine = RtlOracleSave();
    void *bridge = interp_bridge_oracle_keep();
    if (!machine || !bridge) {
        fprintf(stderr, "[funcdiff] cannot keep the machine\n");
        return 2;
    }
    const char *sv = env("SNESRECOMP_FUNCDIFF_S");
    if (sv) s_stack = (uint16_t)strtoul(sv, NULL, 16);
    else if (g_cpu.S < 0x0100 || g_cpu.S > 0x1FFF) {
        /* The stack is in low WRAM on every SNES title; anything else means
         * the machine is not at a sane point. */
        fprintf(stdout, "[funcdiff] note: the machine's S=%04X is outside $0100-$1FFF; using S=$1FFF "
                        "(set SNESRECOMP_FUNCDIFF_S to choose)\n", g_cpu.S);
        s_stack = 0x1FFF;
    }
    CpuState base = g_cpu;
    if (s_stack) base.S = s_stack;
    cpu_mirrors_to_p(&base);
    fprintf(stdout, "[funcdiff] frame %d: S=%04X D=%04X DB=%02X P=%02X; seed %llu, %d trial(s) per target\n",
            snes_frame_counter, base.S, base.D, base.DB, base.P, (unsigned long long)cfg.seed,
            cfg.only_trial >= 0 ? 1 : cfg.trials);

    int failing = 0;
    for (int ti = 0; ti < cfg.ntargets; ti++) {
        const uint32_t target = cfg.targets[ti];
        FdTally tally;
        memset(&tally, 0, sizeof tally);
        const uint8_t avail = compiled_variants(target);
        if (!avail) {
            const unsigned n = cpu_dispatch_entry_count();
            uint32_t below = 0, above = 0xFFFFFFFFu;
            for (unsigned i = 0; i < n; i++) {
                const uint32_t pc = cpu_dispatch_entry_pc(i) & 0xFFFFFFu;
                if (pc < target && pc >= below) below = pc;
                if (pc > target && pc < above) above = pc;
            }
            fprintf(stdout, "[funcdiff] $%06X: not a compiled entry in this port (%u entries; nearest $%06X and "
                            "$%06X)\n", (unsigned)target, n, (unsigned)below, (unsigned)(above & 0xFFFFFFu));
            failing = 1;
            continue;
        }
        FdInput probe_in;
        if (!fd_make_input(&cfg, target, 0, avail, base.P, base.D, base.DB, &probe_in)) {
            fprintf(stdout, "[funcdiff] $%06X: none of the requested M/X variants is compiled (compiled: %s%s%s%s)\n",
                    (unsigned)target, avail & 1 ? "M0X0 " : "", avail & 2 ? "M0X1 " : "", avail & 4 ? "M1X0 " : "",
                    avail & 8 ? "M1X1" : "");
            failing = 1;
            continue;
        }
        /* The return frame: 3 bytes pushed; a JSR routine's RTS pops 2. */
        uint8_t frame = (uint8_t)cfg.call;
        if (!frame) {
            for (int k = 0; k < 8 && !frame; k++) {
                FdInput in;
                fd_make_input(&cfg, target, k, avail, base.P, base.D, base.DB, &in);
                const uint16_t s_before = base.S;
                run_side(machine, bridge, &cfg, target, k, &in, 3, 1, ip, NULL);
                if (ip->status == FD_RETURNED)
                    frame = ip->s == s_before ? 3 : ip->s == (uint16_t)(s_before - 1) ? 2 : 0;
            }
            if (!frame) {
                fprintf(stdout, "[funcdiff] $%06X: cannot tell RTS from RTL (no probe returned a plain frame); "
                                "set SNESRECOMP_FUNCDIFF_CALL=jsr or jsl\n", (unsigned)target);
                failing = 1;
                continue;
            }
        }
        int localised = 0;
        fprintf(stdout, "[funcdiff] $%06X: %s frame; compiled variants %s%s%s%s\n", (unsigned)target,
                frame == 3 ? "JSL" : "JSR", avail & 1 ? "M0X0 " : "", avail & 2 ? "M0X1 " : "",
                avail & 4 ? "M1X0 " : "", avail & 8 ? "M1X1" : "");
        for (int trial = 0; trial < cfg.trials; trial++) {
            if (cfg.only_trial >= 0 && trial != cfg.only_trial) continue;
            FdInput in;
            fd_make_input(&cfg, target, trial, avail, base.P, base.D, base.DB, &in);
            void *mi = NULL, *mc = NULL;
            run_side(machine, bridge, &cfg, target, trial, &in, frame, 1, ip, &mi);
            run_side(machine, bridge, &cfg, target, trial, &in, frame, 0, cp, &mc);
            const size_t mdiff = (mi && mc) ? RtlOracleDiff(mi, mc) : 0;
            RtlOracleFree(mi);
            RtlOracleFree(mc);
            char detail[512];
            int cls = fd_compare(ip, cp, k_sections, 4, mdiff, detail, sizeof detail);
            if (trial == 0 || cfg.only_trial >= 0) {
                /* The reference must repeat itself from the kept machine, or
                 * nothing below means anything. */
                run_side(machine, bridge, &cfg, target, trial, &in, frame, 1, ip2, NULL);
                char d2[512];
                const int same = fd_compare(ip, ip2, k_sections, 4, 0, d2, sizeof d2);
                if (same != FD_PASS && same != FD_HUNG_BOTH && same != FD_NO_RETURN_CLASS &&
                    same != FD_UNISOLATED) {
                    fprintf(stdout, "[funcdiff] $%06X trial %d: the interpreted run does not repeat from the "
                                    "kept machine (%s); results for this target are not trustworthy\n",
                            (unsigned)target, trial, d2);
                    failing = 1;
                }
            }
            if (ip->status == FD_RETURNED && cp->status == FD_RETURNED) {
                const long long dlt = (long long)cp->clocks - (long long)ip->clocks;
                tally.clock_delta_sum += dlt;
                tally.clock_delta_n++;
                if (dlt) tally.clock_delta_nonzero++;
            }
            fd_report_trial(stdout, csv, &cfg, target, trial, &in, cls, detail, &tally);
            if (fd_class_fails(cls)) failing = 1;
            if (cls == FD_FAIL && s_localise && (cfg.only_trial >= 0 || localised++ < s_localise))
                localise(machine, bridge, &cfg, target, trial, &in, frame, ip, ip2);
        }
        fd_report_target(stdout, target, &tally);
        fflush(stdout);
    }
    if (csv) fclose(csv);
    RtlOracleLoad(machine);
    interp_bridge_oracle_restore(bridge);
    return failing;
}

/* SNESRECOMP_FUNCDIFF_FRAME: which frame boundary of this process (1 = the
 * first, right after --load-state). */
bool aot_funcdiff_frame(void) {
    static int s_state = -1;            /* -1 unread, 0 off, else frames to go */
    if (s_state < 0) {
        const char *t = env("SNESRECOMP_FUNCDIFF");
        const char *f = env("SNESRECOMP_FUNCDIFF_FRAME");
        s_state = t ? (f && atoi(f) > 0 ? atoi(f) : 1) : 0;
        /* The frames before the test run with every call interpreted, so the
         * starting machine is the reference's whatever the compiled code
         * does; SNESRECOMP_FUNCDIFF_LEAD=native runs them as built. */
        const char *lead = env("SNESRECOMP_FUNCDIFF_LEAD");
        if (s_state && !(lead && !strcmp(lead, "native"))) interp_bridge_oracle_interp_only(1);
    }
    if (!s_state || --s_state) return false;
    interp_bridge_oracle_interp_only(0);
    const int rc = run_all();
    fflush(stdout);
    fflush(stderr);
    /* No host teardown: it would save SRAM and settings from a machine the
     * trials have been restored over, which is pointless and not wanted. */
    _Exit(rc);
}
