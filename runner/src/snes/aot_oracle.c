/* Compiled-code oracle (docs/ORACLE.md).
 *
 * Per call (SNESRECOMP_ORACLE=1): at an interpreter-to-compiled call, keep the
 * whole machine and run the call twice from it -- interpreted alone, then
 * through the compiled body, both to their return -- restoring the machine
 * after each, and compare the exits. The real call then runs as always.
 *
 * Per frame (SNESRECOMP_ORACLE_FRAMES=1): keep the machine, run the frame with
 * every call interpreted, restore it and run the frame for real, and compare
 * memories and the serialized machine. Differing frames are classified
 * (fail, timing, hang) and, for the first few, rerun with one compiled
 * variant at a time kept interpreted to name the one responsible.
 *
 * The live run is always the last run from the kept state, so the game goes
 * on exactly as it would without the oracle.
 */
#include "aot_oracle.h"
#include "aot_funcdiff.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "common_cpu_infra.h"
#include "common_rtl.h"
#include "cpu_state.h"
#include "interp_bridge.h"
#include "ppu.h"

extern int snes_frame_counter;
extern const char *g_last_recomp_func;

#define ORACLE_VARS 16384
#define ORACLE_BUDGET_CLOCKS (4ull * 357368ull)   /* four NTSC frames */
#define ORACLE_COLLECT_MAX 4096

typedef struct { uint32_t key; uint16_t checked, passed, failed, unjudged; } OracleVar;

typedef struct OracleResult {
    CpuState cpu;
    uint8_t wram[0x20000];
    uint16_t vram[0x8000];
    uint16_t cgram[0x100];
    uint16_t oam[0x100];
    uint8_t high_oam[0x20];
} OracleResult;

static int s_started;
static int s_calls_on, s_frames_on;
static int s_calls_per_variant = 4, s_bisect = 3;
static int s_active;                      /* a check is running: no nested one */
static FILE *s_out;
static OracleVar *s_vars;
static unsigned long long s_totals[4];    /* calls checked, passed, failed, unjudged */
static unsigned long long s_frames_checked, s_frames_failed, s_frames_timing;
static uint32_t s_seen[ORACLE_COLLECT_MAX];
static unsigned s_seen_n;
static int s_hang_frame;

static void take(OracleResult *r) {
    r->cpu = g_cpu;
    memcpy(r->wram, g_ram, sizeof r->wram);
    if (g_ppu) {
        memcpy(r->vram, g_ppu->vram, sizeof r->vram);
        memcpy(r->cgram, g_ppu->cgram, sizeof r->cgram);
        memcpy(r->oam, g_ppu->oam, sizeof r->oam);
        memcpy(r->high_oam, g_ppu->highOam, sizeof r->high_oam);
    }
}

static void emx(uint32_t key, unsigned *e, unsigned *m, unsigned *x) {
    *e = (key >> 2) & 1; *m = (key >> 1) & 1; *x = key & 1;
}

/* ── per call ─────────────────────────────────────────────────────────── */

static OracleVar *variant(uint32_t key) {
    unsigned i = (unsigned)((key * 2654435761u) >> 18) & (ORACLE_VARS - 1);
    for (unsigned n = 0; n < ORACLE_VARS; n++, i = (i + 1) & (ORACLE_VARS - 1)) {
        if (s_vars[i].key == key) return &s_vars[i];
        if (!s_vars[i].key) { s_vars[i].key = key; return &s_vars[i]; }
    }
    return NULL;
}

static void report(uint32_t key, const char *result, const char *detail) {
    unsigned e, m, x;
    emx(key, &e, &m, &x);
    if (s_out)
        fprintf(s_out, "%d,%06X,E%uM%uX%u,%s,%s\n", snes_frame_counter, (unsigned)(key >> 3), e, m, x,
                result, detail);
}

/* One speculative run of the call from the kept machine; the machine and the
 * bridge are put back afterwards. */
static int run_from(CpuState *cpu, uint32_t target, uint8_t frame_size, int interpreted,
                    OracleResult *r, const void *machine) {
    void *bridge = interp_bridge_oracle_keep();
    if (!bridge) return 0;
    RtlOracleSpeculative(true);
    const int ok = interp_bridge_oracle_run_call(cpu, target, frame_size, interpreted, ORACLE_BUDGET_CLOCKS);
    take(r);
    RtlOracleLoad(machine);
    RtlOracleSpeculative(false);
    interp_bridge_oracle_restore(bridge);
    free(bridge);
    return ok;
}

/* The first difference between two exits, or an empty string. */
static void compare_exits(const OracleResult *i, const OracleResult *n, char *out, size_t cap) {
    CpuState ic = i->cpu, nc = n->cpu;
    /* Compiled code keeps the flags in the _flag_* mirrors and folds them
     * into P only at some points, so P is rebuilt from the mirrors. */
    cpu_mirrors_to_p(&ic);
    cpu_mirrors_to_p(&nc);
    out[0] = 0;
    if (nc.m_flag != ic.m_flag || nc.x_flag != ic.x_flag || nc.emulation != ic.emulation)
        snprintf(out, cap, "exit width: compiled E%uM%uX%u, interpreted E%uM%uX%u",
                 nc.emulation ? 1 : 0, nc.m_flag ? 1 : 0, nc.x_flag ? 1 : 0,
                 ic.emulation ? 1 : 0, ic.m_flag ? 1 : 0, ic.x_flag ? 1 : 0);
    else if (nc.P != ic.P)
        snprintf(out, cap, "P: compiled %02X, interpreted %02X", nc.P, ic.P);
    else if (nc.A != ic.A || nc.X != ic.X || nc.Y != ic.Y)
        snprintf(out, cap, "A/X/Y: compiled %04X/%04X/%04X, interpreted %04X/%04X/%04X",
                 nc.A, nc.X, nc.Y, ic.A, ic.X, ic.Y);
    else if (nc.S != ic.S || nc.D != ic.D || nc.DB != ic.DB)
        snprintf(out, cap, "S/D/DB: compiled %04X/%04X/%02X, interpreted %04X/%04X/%02X",
                 nc.S, nc.D, nc.DB, ic.S, ic.D, ic.DB);
    if (out[0]) return;
    /* WRAM, except the dead stack under the exit S (bank $00 mirror). */
    unsigned diff = 0, first = 0;
    const unsigned s = nc.S;
    for (unsigned a = 0; a < 0x20000u; a++) {
        if (a < 0x2000u && a <= s && a + 0x200u > s) continue;
        if (n->wram[a] != i->wram[a]) { if (!diff) first = a; diff++; }
    }
    if (diff) {
        snprintf(out, cap, "WRAM: %u bytes differ, first $%02X:%04X compiled %02X interpreted %02X",
                 diff, 0x7E + (first >> 16), first & 0xFFFFu, n->wram[first], i->wram[first]);
        return;
    }
    const char *what = NULL;
    unsigned at = 0;
    for (unsigned a = 0; a < 0x8000u && !what; a++) if (n->vram[a] != i->vram[a]) { what = "VRAM word"; at = a; }
    for (unsigned a = 0; a < 0x100u && !what; a++) if (n->cgram[a] != i->cgram[a]) { what = "CGRAM word"; at = a; }
    for (unsigned a = 0; a < 0x100u && !what; a++) if (n->oam[a] != i->oam[a]) { what = "OAM word"; at = a; }
    for (unsigned a = 0; a < 0x20u && !what; a++) if (n->high_oam[a] != i->high_oam[a]) { what = "high OAM byte"; at = a; }
    if (what) snprintf(out, cap, "%s $%04X differs", what, at);
}

static void check_call(CpuState *cpu, uint32_t target, uint8_t frame_size) {
    if (s_active || cpu != &g_cpu) return;
    const uint32_t key = interp_bridge_oracle_key(cpu, target);
    OracleVar *v = variant(key ? key : 1);
    if (!v || v->failed || v->checked >= s_calls_per_variant) return;
    OracleResult *interp = malloc(sizeof *interp), *native = malloc(sizeof *native);
    void *machine = (interp && native) ? RtlOracleSave() : NULL;
    if (!machine) { free(interp); free(native); return; }
    s_active = 1;
    const int interp_ok = run_from(cpu, target, frame_size, 1, interp, machine);
    const int native_ok = run_from(cpu, target, frame_size, 0, native, machine);
    s_active = 0;
    RtlOracleFree(machine);
    v->checked++;
    s_totals[0]++;
    char detail[256];
    if (!native_ok || !interp_ok) {
        v->unjudged++;
        s_totals[3]++;
        report(key, "unjudged", !native_ok ? "compiled run did not return (yield, or no return within four frames)"
                                           : "interpreter bailed");
    } else {
        compare_exits(interp, native, detail, sizeof detail);
        if (detail[0]) {
            unsigned e, m, x;
            emx(key, &e, &m, &x);
            v->failed++;
            s_totals[2]++;
            report(key, "fail", detail);
            fprintf(stderr, "[oracle] FAIL frame %d $%06X E%uM%uX%u: %s\n", snes_frame_counter,
                    (unsigned)(key >> 3), e, m, x, detail);
        } else {
            v->passed++;
            s_totals[1]++;
            report(key, "pass", "");
        }
    }
    free(interp);
    free(native);
}

static void calls_summary(void) {
    unsigned variants = 0, failing = 0;
    for (unsigned i = 0; i < ORACLE_VARS; i++)
        if (s_vars[i].key) { variants++; if (s_vars[i].failed) failing++; }
    const unsigned entries = cpu_dispatch_entry_count();
    unsigned uncovered = 0;
    for (unsigned i = 0; i < entries; i++) {
        const uint32_t pc = cpu_dispatch_entry_pc(i) & 0xFFFFFFu;
        int seen = 0;
        for (unsigned j = 0; j < ORACLE_VARS && !seen; j++)
            seen = s_vars[j].key && ((s_vars[j].key >> 3) & 0x7FFFFFu) == (pc & 0x7FFFFFu);
        if (!seen) {
            uncovered++;
            if (s_out) fprintf(s_out, "-,%06X,-,uncovered,never called in this run\n", (unsigned)pc);
        }
    }
    if (s_out) fflush(s_out);
    fprintf(stderr, "[oracle] calls checked=%llu passed=%llu failed=%llu unjudged=%llu; "
            "variants=%u failing=%u; compiled entries=%u uncovered=%u\n",
            s_totals[0], s_totals[1], s_totals[2], s_totals[3], variants, failing, entries, uncovered);
}

/* ── per frame ────────────────────────────────────────────────────────── */

typedef struct { OracleResult r; uint8_t driver[256]; void *machine; int paused; } OracleFrame;
static size_t s_driver_compared;

static void collect(uint32_t key) {
    for (unsigned i = 0; i < s_seen_n; i++) if (s_seen[i] == key) return;
    if (s_seen_n < ORACLE_COLLECT_MAX) s_seen[s_seen_n++] = key;
}

static void frame_take(OracleFrame *f, const AotOracleFrameOps *ops) {
    take(&f->r);
    RtlOracleFree(f->machine);
    f->machine = RtlOracleSave();
    f->paused = interp_bridge_oracle_paused();
    memset(f->driver, 0, sizeof f->driver);
    ops->save(f->driver);
}

/* Where each run stopped the frame, if they differ, and the registers. */
static const char *frame_stop_diff(const OracleFrame *a, const OracleFrame *b, char *out, size_t cap) {
    if (memcmp(a->driver, b->driver, s_driver_compared)) {
        uint32_t ra = 0, rb = 0;
        memcpy(&ra, a->driver, sizeof ra);
        memcpy(&rb, b->driver, sizeof rb);
        snprintf(out, cap, "the frame stopped at a different instruction: compiled $%06X at clock %llu, "
                 "interpreted $%06X at clock %llu", (unsigned)rb, (unsigned long long)b->r.cpu.master_cycles,
                 (unsigned)ra, (unsigned long long)a->r.cpu.master_cycles);
        return out;
    }
    CpuState ac = a->r.cpu, bc = b->r.cpu;
    cpu_mirrors_to_p(&ac);
    cpu_mirrors_to_p(&bc);
    if (ac.A == bc.A && ac.X == bc.X && ac.Y == bc.Y && ac.S == bc.S && ac.D == bc.D &&
        ac.DB == bc.DB && ac.P == bc.P && ac.emulation == bc.emulation) return NULL;
    snprintf(out, cap, "registers: compiled A%04X X%04X Y%04X S%04X P%02X, interpreted A%04X X%04X Y%04X S%04X P%02X",
             bc.A, bc.X, bc.Y, bc.S, bc.P, ac.A, ac.X, ac.Y, ac.S, ac.P);
    return out;
}

/* Memories and machine: NULL when they agree. */
static const char *frame_state_diff(const OracleFrame *a, const OracleFrame *b, char *out, size_t cap) {
    /* The stack window between (and just under) the two stack pointers is
     * transient when the runs stop the frame at different instructions. */
    const unsigned sa = a->r.cpu.S, sb = b->r.cpu.S;
    const unsigned lo_s = sa < sb ? sa : sb;
    const unsigned stack_lo = lo_s > 0x200u ? lo_s - 0x200u : 0u, stack_hi = sa > sb ? sa : sb;
    unsigned diff = 0, first = 0;
    for (unsigned i = 0; i < 0x20000u; i++) {
        if (i < 0x2000u && i >= stack_lo && i <= stack_hi) continue;
        if (a->r.wram[i] != b->r.wram[i]) { if (!diff) first = i; diff++; }
    }
    if (diff) {
        snprintf(out, cap, "WRAM: %u bytes differ, first $%02X:%04X compiled %02X interpreted %02X",
                 diff, 0x7E + (first >> 16), first & 0xFFFFu, b->r.wram[first], a->r.wram[first]);
        return out;
    }
    if (memcmp(a->r.vram, b->r.vram, sizeof a->r.vram)) return "VRAM differs";
    if (memcmp(a->r.cgram, b->r.cgram, sizeof a->r.cgram)) return "CGRAM differs";
    if (memcmp(a->r.oam, b->r.oam, sizeof a->r.oam) || memcmp(a->r.high_oam, b->r.high_oam, sizeof a->r.high_oam))
        return "OAM differs";
    const size_t at = RtlOracleDiff(a->machine, b->machine);
    if (at) {
        snprintf(out, cap, "machine state (registers, APU, DMA or cartridge) differs at serialized offset %zu", at - 1);
        return out;
    }
    return NULL;
}

/* The real frame hung in compiled code (the watchdog fires) where the
 * interpreted frame finished: reported before the watchdog's longjmp. */
static void hang_hook(void) {
    s_frames_failed++;
    char variants[512] = "";
    size_t at = 0;
    for (unsigned i = 0; i < s_seen_n && i < 24 && at + 24 < sizeof variants; i++) {
        unsigned e, m, x;
        emx(s_seen[i], &e, &m, &x);
        at += (size_t)snprintf(variants + at, sizeof variants - at, "%s%06X:E%uM%uX%u", i ? " " : "",
                               (unsigned)(s_seen[i] >> 3), e, m, x);
    }
    const char *fn = g_last_recomp_func ? g_last_recomp_func : "?";
    fprintf(stderr, "[oracle] frame %d: compiled code hung (watchdog) in %s; the interpreted frame finished. "
            "Compiled variants entered this frame: %s\n", s_hang_frame, fn, variants);
    if (s_out) {
        fprintf(s_out, "%d,-,-,hang,compiled code hung in %s where the interpreter finished; entered: %s\n",
                s_hang_frame, fn, variants);
        fflush(s_out);
    }
    g_watchdog_pre_jump_hook = NULL;
    g_interp_bridge_oracle_collect = NULL;
    s_active = 0;
}

static void frames_summary(void) {
    fprintf(stderr, "[oracle] frames checked=%llu differing=%llu timing=%llu\n",
            s_frames_checked, s_frames_failed, s_frames_timing);
}

static uint32_t search_variant(const AotOracleFrameOps *ops, const OracleFrame *interp, const void *pre,
                               const void *driver0, const void *bridge0) {
    void *post = RtlOracleSave();
    void *bridge_post = interp_bridge_oracle_keep();
    uint8_t *driver_post = calloc(1, 256);
    OracleFrame *probe = calloc(1, sizeof *probe);
    uint32_t *seen = malloc((s_seen_n + 1) * sizeof *seen);
    const unsigned n = s_seen_n;
    uint32_t culprit = 0;
    char detail[256];
    if (post && bridge_post && driver_post && probe && seen) {
        ops->save(driver_post);
        memcpy(seen, s_seen, n * sizeof *seen);
        for (unsigned i = 0; i < n && !culprit; i++) {
            RtlOracleLoad(pre);
            ops->restore(driver0);
            interp_bridge_oracle_restore(bridge0);
            RtlOracleSpeculative(true);
            interp_bridge_oracle_exclude(seen[i]);
            ops->run();
            interp_bridge_oracle_exclude(0);
            frame_take(probe, ops);
            RtlOracleSpeculative(false);
            if (!frame_state_diff(interp, probe, detail, sizeof detail) &&
                !memcmp(interp->driver, probe->driver, s_driver_compared))
                culprit = seen[i];
        }
        RtlOracleLoad(post);
        ops->restore(driver_post);
        interp_bridge_oracle_restore(bridge_post);
    }
    RtlOracleFree(post);
    free(bridge_post);
    free(driver_post);
    if (probe) RtlOracleFree(probe->machine);
    free(probe);
    free(seen);
    return culprit;
}

static void check_frame(const AotOracleFrameOps *ops) {
    OracleFrame *interp = calloc(1, sizeof *interp), *real = calloc(1, sizeof *real);
    uint8_t *driver0 = calloc(1, 256);
    void *bridge0 = interp_bridge_oracle_keep();
    void *pre = (interp && real && driver0 && bridge0 && ops->size <= 256) ? RtlOracleSave() : NULL;
    if (!pre) {                           /* cannot keep the machine: just run */
        free(interp); free(real); free(driver0); free(bridge0);
        ops->run();
        return;
    }
    ops->save(driver0);
    s_driver_compared = ops->compared <= 256 ? ops->compared : 256;
    const int frame = snes_frame_counter;
    s_active = 1;
    /* 1: every call interpreted */
    RtlOracleSpeculative(true);
    interp_bridge_oracle_interp_only(1);
    ops->run();
    interp_bridge_oracle_interp_only(0);
    frame_take(interp, ops);
    RtlOracleLoad(pre);
    ops->restore(driver0);
    interp_bridge_oracle_restore(bridge0);
    RtlOracleSpeculative(false);
    /* 2: the real frame, recording the compiled variants it enters */
    s_seen_n = 0;
    s_hang_frame = frame;
    g_interp_bridge_oracle_collect = collect;
    g_watchdog_pre_jump_hook = hang_hook;
    ops->run();
    g_watchdog_pre_jump_hook = NULL;
    g_interp_bridge_oracle_collect = NULL;
    frame_take(real, ops);
    s_frames_checked++;
    char stop[256], detail[256];
    const int stopped_apart = memcmp(interp->driver, real->driver, s_driver_compared) != 0;
    const char *where = frame_stop_diff(interp, real, stop, sizeof stop);
    const char *diff = frame_state_diff(interp, real, detail, sizeof detail);
    if (stopped_apart) {
        /* The compiled run ended the frame at another instruction (a body
         * that does not poll the frame deadline after each instruction);
         * everything else in the frame follows from it. */
        s_frames_timing++;
        fprintf(stderr, "[oracle] frame %d timing: %s\n", frame, where);
        if (s_out) fprintf(s_out, "%d,-,-,timing,%s; %u compiled variants entered\n", frame, where, s_seen_n);
    } else if (diff) {
        s_frames_failed++;
        fprintf(stderr, "[oracle] frame %d differs: %s (%u compiled variants entered)\n", frame, diff, s_seen_n);
        if (s_out) fprintf(s_out, "%d,-,-,frame_diff,%s; %u compiled variants entered\n", frame, diff, s_seen_n);
    } else if (where && s_out) {
        fprintf(s_out, "%d,-,-,note,%s (memory and machine agree)\n", frame, where);
    }
    if ((diff || stopped_apart) && s_bisect > 0) {
        s_bisect--;
        const uint32_t culprit = search_variant(ops, interp, pre, driver0, bridge0);
        if (culprit) {
            unsigned e, m, x;
            emx(culprit, &e, &m, &x);
            fprintf(stderr, "[oracle] frame %d: kept interpreted, $%06X E%uM%uX%u makes it match\n", frame,
                    (unsigned)(culprit >> 3), e, m, x);
            if (s_out)
                fprintf(s_out, "%d,%06X,E%uM%uX%u,%s,frame %d matches the interpreter with this variant interpreted\n",
                        frame, (unsigned)(culprit >> 3), e, m, x, stopped_apart ? "timing_cause" : "fail", frame);
        } else {
            fprintf(stderr, "[oracle] frame %d: no single variant explains it\n", frame);
            if (s_out) fprintf(s_out, "%d,-,-,unexplained,no single variant explains the difference\n", frame);
        }
    }
    if (s_out) fflush(s_out);
    s_active = 0;
    RtlOracleFree(pre);
    free(bridge0);
    RtlOracleFree(interp->machine);
    RtlOracleFree(real->machine);
    free(interp); free(real); free(driver0);
}

/* ── start ────────────────────────────────────────────────────────────── */

static void start(void) {
    s_started = 1;
    const char *calls = getenv("SNESRECOMP_ORACLE"), *frames = getenv("SNESRECOMP_ORACLE_FRAMES");
    s_frames_on = frames && frames[0] && frames[0] != '0';
    s_calls_on = !s_frames_on && calls && calls[0] && calls[0] != '0';   /* the frame decides */
    if (!s_calls_on && !s_frames_on) return;
    const char *n = getenv("SNESRECOMP_ORACLE_CALLS");
    if (n && atoi(n) > 0) s_calls_per_variant = atoi(n);
    const char *b = getenv("SNESRECOMP_ORACLE_FRAMES_BISECT");
    if (b) s_bisect = atoi(b);
    const char *path = getenv("SNESRECOMP_ORACLE_OUT");
    s_out = fopen(path && *path ? path : "oracle.csv", "w");
    if (s_out) fprintf(s_out, "frame,target_pc24,entry_emx,result,detail\n");
    if (s_calls_on) {
        s_vars = calloc(ORACLE_VARS, sizeof *s_vars);
        if (!s_out || !s_vars) {
            fprintf(stderr, "[oracle] cannot start (output or memory)\n");
            s_calls_on = 0;
            return;
        }
        g_interp_bridge_oracle_call = check_call;
        atexit(calls_summary);
    }
    if (s_frames_on) atexit(frames_summary);
}

bool aot_oracle_frame(const AotOracleFrameOps *ops) {
    aot_funcdiff_frame();                 /* SNESRECOMP_FUNCDIFF: runs its trials and exits */
    if (!s_started) start();
    if (!s_frames_on) return false;
    check_frame(ops);
    return true;
}
