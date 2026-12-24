/*
 * Runtime half of cfg `mod_hook` (docs/MOD_HOOK.md): arming, the contract
 * checks around each callback, and the interpreter-tier registration.
 *
 * Compiled code tests `g_snes_mod_hook_armed[slot]` (one load + branch while
 * disarmed) and calls snes_mod_hook_invoke() through its program's generated
 * `snes_mod_hook_dispatch`. Interpreted code reaches the same invoke through
 * one interpreter pre-opcode registration per armed hook PC, installed on arm
 * and removed on disarm, so both tiers run the callback once per execution of
 * the hooked instruction with identical semantics.
 *
 * Two states per declaration: the owner's INTENT (snes_mod_hook_arm) and
 * whether the hook is LIVE (the generated armed flag both tiers read). A hook
 * is live only while it is intended, its program module is the active one and
 * its expected-byte guards hold in the loaded cartridge. Guards and the active
 * module are re-checked after every image edit and module change
 * (snes_mod_hook_revalidate); a hook comes back by itself when its bytes do,
 * and observers hear both transitions.
 */
#include "mod_hook.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "program_module.h"
#include "snes/cart.h"
#include "snes/interp_bridge.h"
#include "snes/snes.h"

extern Snes *g_snes;

enum { kMaxPrograms = 16, kMaxLogged = 64, kMaxRefusals = 256, kMaxObservers = 8 };

/* Expected-byte guard refusals (beads-8wg.2.291), one per declaration. */
static struct {
    const SnesModHookDecl *decl;
    char reason[128];
} s_refusals[kMaxRefusals];
static unsigned s_refusal_count, s_refusals_dropped;
static SnesModHookObserver s_observers[kMaxObservers];
static unsigned s_observer_count;

static void refusal_clear(const SnesModHookDecl *d) {
    for (unsigned i = 0; i < s_refusal_count; ++i)
        if (s_refusals[i].decl == d) {
            s_refusals[i] = s_refusals[--s_refusal_count];
            return;
        }
}

static const char *refusal_of(const SnesModHookDecl *d) {
    for (unsigned i = 0; i < s_refusal_count; ++i)
        if (s_refusals[i].decl == d) return s_refusals[i].reason;
    return NULL;
}

static void refusal_record(const SnesModHookDecl *d, const char *reason,
                           const char *verb) {
    unsigned i = 0;
    for (; i < s_refusal_count; ++i)
        if (s_refusals[i].decl == d) break;
    if (i < s_refusal_count && !strcmp(s_refusals[i].reason, reason)) return;
    if (i == s_refusal_count) {
        if (s_refusal_count == kMaxRefusals) { ++s_refusals_dropped; return; }
        ++s_refusal_count;
    }
    s_refusals[i].decl = d;
    snprintf(s_refusals[i].reason, sizeof(s_refusals[i].reason), "%s", reason);
    fprintf(stderr, "[mod_hook] %s at $%06X %s: %s\n", d->name,
            (unsigned)d->pcs[0], verb, reason);
}

/* The loaded bytes of one guard; false when any is not mapped to ROM. */
static bool read_guard(Cart *cart, const SnesModHookGuard *guard, uint8 out[4]) {
    for (unsigned b = 0; b < guard->length && b < 4; ++b) {
        const uint8 *p = cart_getRomPtr(cart, (uint8)(guard->pc24 >> 16), (uint16)(guard->pc24 + b));
        if (!p) return false;
        out[b] = *p;
    }
    return true;
}

/* 1 when every guarded byte of `d` matches the loaded cartridge. A guard that
 * does not may still hold: on the bytes recorded for reviewed holds
 * (`recorded`, 4 per guard, may be NULL) or when `accept` (may be NULL) takes
 * it, which *accepted counts. */
static int guards_hold(const SnesModHookDecl *d, const uint8 *recorded,
                       SnesModHookGuardAccept accept, void *context, unsigned *accepted,
                       char *reason, size_t cap) {
    if (!d->guard_count) return 1;
    Cart *cart = g_snes ? g_snes->cart : NULL;
    if (!cart || !cart->rom) {
        snprintf(reason, cap, "no loaded cartridge to validate the site against");
        return 0;
    }
    for (unsigned g = 0; g < d->guard_count; ++g) {
        const SnesModHookGuard *guard = &d->guards[g];
        uint8 live[4] = {0};
        const unsigned length = guard->length < 4 ? guard->length : 4;
        if (!read_guard(cart, guard, live)) recorded = NULL, accept = NULL;
        if (recorded && !memcmp(live, recorded + 4 * g, length)) continue;
        if (accept && memcmp(live, guard->bytes, length) && accept(context, guard, live)) {
            if (accepted) ++*accepted;
            continue;
        }
        for (unsigned b = 0; b < length; ++b) {
            const uint8 *p = cart_getRomPtr(cart, (uint8)(guard->pc24 >> 16),
                                            (uint16)(guard->pc24 + b));
            if (!p || *p != guard->bytes[b]) {
                snprintf(reason, cap, "%s $%06X byte %u is %s%02X, expected %02X",
                         g ? "target" : "site", (unsigned)guard->pc24, b,
                         p ? "" : "unmapped/", p ? *p : 0, guard->bytes[b]);
                return 0;
            }
        }
    }
    return 1;
}

static struct {
    const SnesModHookDecl *table;
    unsigned count;
    uint8 *armed;           /* LIVE: read by both tiers (generated storage) */
    uint8 *intent;          /* a direct owner's request (snes_mod_hook_arm) */
    uint16 *holds;          /* feature groups holding the hook (mod_group.c) */
    uint16 *reviewed;       /* ... holding it on reviewed guard bytes */
    uint8 **recorded;       /* those bytes, 4 per guard; NULL without such a hold */
    const char *prefix;     /* program module symbol prefix; "" = stock */
} s_programs[kMaxPrograms];
static unsigned s_program_count;

#if !SNESRECOMP_MOD_HOOK_STRICT
/* Production builds log each (hook, violation) pair once. */
static struct {
    const SnesModHookDecl *decl;
    unsigned kinds;
} s_logged[kMaxLogged];
static unsigned s_logged_count;
#endif

static void mod_hook_interp(CpuState *cpu, uint32_t pc24);
static void on_module_select(const SnesProgramModule *module);

bool snes_mod_hook_register_module(const char *symbol_prefix,
                                   const SnesModHookDecl *table,
                                   unsigned count, uint8 *armed) {
    if (!table || !armed) return false;
    for (unsigned i = 0; i < s_program_count; ++i)
        if (s_programs[i].table == table) return true;
    if (s_program_count >= kMaxPrograms) {
        fprintf(stderr,
                "[mod_hook] program registry full (%u); a program's %u hooks "
                "can never be armed\n", (unsigned)kMaxPrograms, count);
        return false;
    }
    uint8 *intent = calloc(count ? count : 1, 1);
    uint16 *holds = calloc(count ? count : 1, sizeof(*holds));
    uint16 *reviewed = calloc(count ? count : 1, sizeof(*reviewed));
    uint8 **recorded = calloc(count ? count : 1, sizeof(*recorded));
    if (!intent || !holds || !reviewed || !recorded) {
        free(intent); free(holds); free(reviewed); free(recorded);
        return false;
    }
    s_programs[s_program_count].table = table;
    s_programs[s_program_count].count = count;
    s_programs[s_program_count].armed = armed;
    s_programs[s_program_count].intent = intent;
    s_programs[s_program_count].holds = holds;
    s_programs[s_program_count].reviewed = reviewed;
    s_programs[s_program_count].recorded = recorded;
    s_programs[s_program_count].prefix = symbol_prefix ? symbol_prefix : "";
    ++s_program_count;
    (void)snes_program_module_add_select_listener(on_module_select);
    return true;
}

bool snes_mod_hook_register_program(const SnesModHookDecl *table,
                                    unsigned count, uint8 *armed) {
    return snes_mod_hook_register_module("", table, count, armed);
}

/* Is program p the module the CPU dispatches into? Only its declarations can
 * fire: another module's table describes another image. */
static bool program_active(unsigned p) {
    return !strcmp(s_programs[p].prefix, snes_program_module_active_prefix());
}

/* Requested by a direct owner or held by at least one feature group. */
static bool intended(unsigned p, const SnesModHookDecl *d) {
    return s_programs[p].intent[d->slot] || s_programs[p].holds[d->slot] || s_programs[p].reviewed[d->slot];
}

static void on_module_select(const SnesProgramModule *module) {
    (void)module;
    (void)snes_mod_hook_revalidate();
}

static bool decl_has_pc(const SnesModHookDecl *d, uint32 pc24) {
    pc24 &= 0xFFFFFFu;
    for (unsigned i = 0; i < d->pc_count && i < SNES_MOD_HOOK_MAX_ALIASES; ++i)
        if (d->pcs[i] == pc24) return true;
    return false;
}

/* Is any armed hook, in any program, executed at an interpreter key equal to
 * `pc24`'s? The bridge folds bank bit 7, so the $00 and $80 aliases share one
 * registration. */
static bool interp_key_still_armed(uint32 pc24) {
    const uint32 key = pc24 & 0x7FFFFFu;
    for (unsigned p = 0; p < s_program_count; ++p) {
        for (unsigned i = 0; i < s_programs[p].count; ++i) {
            const SnesModHookDecl *d = &s_programs[p].table[i];
            if (!s_programs[p].armed[d->slot]) continue;
            for (unsigned a = 0; a < d->pc_count; ++a)
                if ((d->pcs[a] & 0x7FFFFFu) == key) return true;
        }
    }
    return false;
}

static void set_armed(unsigned p, const SnesModHookDecl *d, bool armed) {
    uint8 *flag = &s_programs[p].armed[d->slot];
    if (!!*flag == armed) return;
    *flag = armed ? 1 : 0;
    for (unsigned a = 0; a < d->pc_count && a < SNES_MOD_HOOK_MAX_ALIASES; ++a) {
        if (armed) {
            if (!interp_bridge_add_pre_opcode_hook(d->pcs[a], mod_hook_interp))
                fprintf(stderr,
                        "[mod_hook] %s: interpreter hook table full; $%06X "
                        "will not fire in interpreted code\n",
                        d->name, (unsigned)d->pcs[a]);
        } else if (!interp_key_still_armed(d->pcs[a])) {
            interp_bridge_remove_pre_opcode_hook(d->pcs[a], mod_hook_interp);
        }
    }
}

/* Bring the live flag in line with intent, module and guards. Returns +1 when
 * an intended hook came back, -1 when it went away, 0 otherwise. Observers
 * hear only transitions the image or module caused (`notify`, revalidation);
 * an owner's own arm call reads the outcome from snes_mod_hook_state. */
static int update(unsigned p, const SnesModHookDecl *d, bool notify) {
    const bool wanted = intended(p, d);
    const bool was = s_programs[p].armed[d->slot] != 0;
    char reason[128] = "";
    bool live = wanted;
    if (live && d->guard_count && !(g_snes && g_snes->cart && g_snes->cart->rom)) {
        /* No cartridge to check against (between machines): nothing runs, so
         * hold the intent and decide at the next arm/revalidate. Not a
         * refusal, and not a transition observers need to hear about. */
        set_armed(p, d, false);
        return 0;
    }
    if (live && !program_active(p)) {
        live = false;   /* another module's declaration: inactive, not refused */
        snprintf(reason, sizeof(reason), "declared by program module '%s', not the active one",
                 s_programs[p].prefix[0] ? s_programs[p].prefix : "stock");
    } else if (live && !guards_hold(d, s_programs[p].recorded[d->slot], NULL, NULL, NULL,
                                    reason, sizeof(reason))) {
        live = false;
        refusal_record(d, reason, was ? "disarmed after an image edit" : "refused");
    } else if (live || !wanted) {
        refusal_clear(d);
    }
    set_armed(p, d, live);
    if (was == live || !wanted) return 0;
    for (unsigned i = 0; notify && i < s_observer_count; ++i)
        s_observers[i](d, live, live ? "" : reason);
    return live ? 1 : -1;
}

bool snes_mod_hook_arm(uint32 pc24, bool armed) {
    bool found = false;
    for (unsigned p = 0; p < s_program_count; ++p) {
        for (unsigned i = 0; i < s_programs[p].count; ++i) {
            const SnesModHookDecl *d = &s_programs[p].table[i];
            if (!decl_has_pc(d, pc24)) continue;
            found = true;
            s_programs[p].intent[d->slot] = armed ? 1 : 0;
            (void)update(p, d, false);
        }
    }
    return found;
}

SnesModHookState snes_mod_hook_state(uint32 pc24, const char **reason) {
    SnesModHookState state = SNES_MOD_HOOK_UNDECLARED;
    const char *why = NULL;
    for (unsigned p = 0; p < s_program_count; ++p)
        for (unsigned i = 0; i < s_programs[p].count; ++i) {
            const SnesModHookDecl *d = &s_programs[p].table[i];
            if (!decl_has_pc(d, pc24)) continue;
            SnesModHookState here;
            if (!program_active(p)) here = SNES_MOD_HOOK_INACTIVE_PROGRAM;
            else if (s_programs[p].armed[d->slot]) here = SNES_MOD_HOOK_LIVE;
            else if (!intended(p, d)) here = SNES_MOD_HOOK_OFF;
            else {
                here = SNES_MOD_HOOK_REFUSED;
                why = refusal_of(d);
                if (!why) why = "no loaded cartridge to validate the site against yet";
            }
            /* The active module's answer wins over another module's. */
            if (state == SNES_MOD_HOOK_UNDECLARED || state == SNES_MOD_HOOK_INACTIVE_PROGRAM)
                state = here;
        }
    if (reason) *reason = state == SNES_MOD_HOOK_REFUSED ? why :
        state == SNES_MOD_HOOK_INACTIVE_PROGRAM ? "declared only by an inactive program module" : NULL;
    return state;
}

bool snes_mod_hook_hold(uint32 pc24, bool hold) {
    bool found = false;
    for (unsigned p = 0; p < s_program_count; ++p)
        for (unsigned i = 0; i < s_programs[p].count; ++i) {
            const SnesModHookDecl *d = &s_programs[p].table[i];
            if (!decl_has_pc(d, pc24)) continue;
            found = true;
            uint16 *h = &s_programs[p].holds[d->slot];
            if (hold && *h != UINT16_MAX) ++*h;
            else if (!hold && *h) --*h;
            (void)update(p, d, false);
        }
    return found;
}

bool snes_mod_hook_hold_reviewed(uint32 pc24, bool hold) {
    bool found = false;
    Cart *cart = g_snes ? g_snes->cart : NULL;
    for (unsigned p = 0; p < s_program_count; ++p)
        for (unsigned i = 0; i < s_programs[p].count; ++i) {
            const SnesModHookDecl *d = &s_programs[p].table[i];
            if (!decl_has_pc(d, pc24)) continue;
            found = true;
            uint16 *h = &s_programs[p].reviewed[d->slot];
            uint8 **bytes = &s_programs[p].recorded[d->slot];
            if (hold && *h != UINT16_MAX) ++*h;
            else if (!hold && *h) --*h;
            if (!*h) { free(*bytes); *bytes = NULL; }
            else if (hold && d->guard_count && cart && cart->rom) {
                /* Without the record the hook keeps to its generated bytes. */
                uint8 *now = calloc(d->guard_count, 4);
                bool whole = now != NULL;
                for (unsigned g = 0; g < d->guard_count && whole; ++g)
                    whole = read_guard(cart, &d->guards[g], now + 4 * g);
                if (whole) { free(*bytes); *bytes = now; }
                else free(now);
            }
            (void)update(p, d, false);
        }
    return found;
}

SnesModHookState snes_mod_hook_probe(uint32 pc24, char *reason, size_t cap) {
    return snes_mod_hook_probe_reviewed(pc24, NULL, NULL, NULL, reason, cap);
}

SnesModHookState snes_mod_hook_probe_reviewed(uint32 pc24, SnesModHookGuardAccept accept, void *context,
                                              unsigned *accepted, char *reason, size_t cap) {
    SnesModHookState state = SNES_MOD_HOOK_UNDECLARED;
    char why[128] = "";
    for (unsigned p = 0; p < s_program_count; ++p)
        for (unsigned i = 0; i < s_programs[p].count; ++i) {
            const SnesModHookDecl *d = &s_programs[p].table[i];
            if (!decl_has_pc(d, pc24)) continue;
            if (!program_active(p)) {
                if (state == SNES_MOD_HOOK_UNDECLARED) {
                    state = SNES_MOD_HOOK_INACTIVE_PROGRAM;
                    snprintf(why, sizeof(why), "declared only by program module '%s', not the active one",
                             s_programs[p].prefix[0] ? s_programs[p].prefix : "stock");
                }
                continue;
            }
            if (d->guard_count && !(g_snes && g_snes->cart && g_snes->cart->rom)) {
                state = SNES_MOD_HOOK_REFUSED;
                snprintf(why, sizeof(why), "no loaded cartridge to validate the site against yet");
            } else if (!guards_hold(d, NULL, accept, context, accepted, why, sizeof(why))) {
                state = SNES_MOD_HOOK_REFUSED;
            } else {
                state = SNES_MOD_HOOK_LIVE;
                why[0] = 0;
            }
        }
    if (reason && cap) snprintf(reason, cap, "%s", why);
    return state;
}

const char *snes_mod_hook_refusal(uint32 pc24) {
    const char *reason = NULL;
    return snes_mod_hook_state(pc24, &reason) == SNES_MOD_HOOK_REFUSED ? reason : NULL;
}

bool snes_mod_hook_add_observer(SnesModHookObserver observer) {
    if (!observer) return false;
    for (unsigned i = 0; i < s_observer_count; ++i)
        if (s_observers[i] == observer) return true;
    if (s_observer_count == kMaxObservers) return false;
    s_observers[s_observer_count++] = observer;
    return true;
}

unsigned snes_mod_hook_revalidate_counts(unsigned *restored) {
    unsigned revoked = 0, back = 0;
    for (unsigned p = 0; p < s_program_count; ++p)
        for (unsigned i = 0; i < s_programs[p].count; ++i) {
            const SnesModHookDecl *d = &s_programs[p].table[i];
            if (!intended(p, d)) continue;
            int t = update(p, d, true);
            if (t < 0) ++revoked;
            else if (t > 0) ++back;
        }
    if (restored) *restored = back;
    return revoked;
}

unsigned snes_mod_hook_revalidate(void) { return snes_mod_hook_revalidate_counts(NULL); }

unsigned snes_mod_hook_refusal_count(void) { return s_refusal_count + s_refusals_dropped; }

void snes_mod_hook_report(FILE *out) {
    if (!s_refusal_count && !s_refusals_dropped) return;
    fprintf(out, "[mod_hook] guard refusals=%u%s\n", s_refusal_count + s_refusals_dropped,
            s_refusals_dropped ? " (some not itemized)" : "");
    for (unsigned i = 0; i < s_refusal_count; ++i)
        fprintf(out, "[mod_hook] refused %s at $%06X: %s\n", s_refusals[i].decl->name,
                (unsigned)s_refusals[i].decl->pcs[0], s_refusals[i].reason);
}

void snes_mod_hook_disarm_all(void) {
    for (unsigned p = 0; p < s_program_count; ++p)
        for (unsigned i = 0; i < s_programs[p].count; ++i) {
            const SnesModHookDecl *d = &s_programs[p].table[i];
            s_programs[p].intent[d->slot] = 0;
            s_programs[p].holds[d->slot] = s_programs[p].reviewed[d->slot] = 0;
            free(s_programs[p].recorded[d->slot]);
            s_programs[p].recorded[d->slot] = NULL;
            refusal_clear(d);
            set_armed(p, d, false);
        }
}

bool snes_mod_hook_is_armed(uint32 pc24) {
    for (unsigned p = 0; p < s_program_count; ++p)
        for (unsigned i = 0; i < s_programs[p].count; ++i) {
            const SnesModHookDecl *d = &s_programs[p].table[i];
            if (decl_has_pc(d, pc24) && s_programs[p].armed[d->slot])
                return true;
        }
    return false;
}

unsigned snes_mod_hook_count(void) {
    unsigned n = 0;
    for (unsigned p = 0; p < s_program_count; ++p) n += s_programs[p].count;
    return n;
}

const SnesModHookDecl *snes_mod_hook_at(unsigned index) {
    for (unsigned p = 0; p < s_program_count; ++p) {
        if (index < s_programs[p].count) return &s_programs[p].table[index];
        index -= s_programs[p].count;
    }
    return NULL;
}

enum {
    kViolationWidths = 1u << 0,
    kViolationStack = 1u << 1,
    kViolationBank = 1u << 2,
    kViolationTarget = 1u << 3,
};

static void violation(const SnesModHookDecl *d, uint32 pc24, unsigned kind,
                      const char *what) {
#if SNESRECOMP_MOD_HOOK_STRICT
    (void)kind;
    fprintf(stderr, "[mod_hook] %s at $%06X broke its contract: %s\n",
            d->name, (unsigned)pc24, what);
    fflush(stderr);
    abort();
#else
    unsigned i = 0;
    for (; i < s_logged_count; ++i)
        if (s_logged[i].decl == d) break;
    if (i == s_logged_count) {
        if (s_logged_count >= kMaxLogged) return;
        s_logged[s_logged_count].decl = d;
        s_logged[s_logged_count].kinds = 0;
        ++s_logged_count;
    }
    if (s_logged[i].kinds & kind) return;
    s_logged[i].kinds |= kind;
    fprintf(stderr, "[mod_hook] %s at $%06X broke its contract: %s "
            "(corrected; reported once)\n", d->name, (unsigned)pc24, what);
#endif
}

uint32 snes_mod_hook_invoke(CpuState *cpu, const SnesModHookDecl *d,
                            uint32 pc24) {
    const uint8 m = cpu->m_flag, x = cpu->x_flag, e = cpu->emulation;
    const uint16 s = cpu->S;
    const uint8 pb = cpu->PB;
    uint32 r = d->fn(cpu, pc24) & 0xFFFFFFu;

    if (cpu->m_flag != m || cpu->x_flag != x || cpu->emulation != e) {
        violation(d, pc24, kViolationWidths, "changed M, X or E");
        cpu->m_flag = m; cpu->x_flag = x; cpu->emulation = e;
    }
    if (cpu->S != s) {
        violation(d, pc24, kViolationStack, "changed S");
        cpu->S = s;
    }
    if (cpu->PB != pb) {
        violation(d, pc24, kViolationBank, "changed PB");
        cpu->PB = pb;
    }
    /* Narrow index registers have a zero high byte on hardware. */
    if (cpu->x_flag) {
        cpu->X &= 0x00FFu;
        cpu->Y &= 0x00FFu;
    }
    cpu_mirrors_to_p(cpu);

    if (r == 0) return 0;
    const uint32 bank = (pc24 >> 16) & 0xFFu;
    bool bank_ok = false;
    for (unsigned a = 0; a < d->pc_count && a < SNES_MOD_HOOK_MAX_ALIASES; ++a)
        if (((d->pcs[a] >> 16) & 0xFFu) == ((r >> 16) & 0xFFu)) bank_ok = true;
    bool declared = false;
    for (unsigned t = 0; bank_ok && t < d->target_count; ++t)
        if (d->targets[t] == (uint16)(r & 0xFFFFu)) declared = true;
    if (!declared) {
        violation(d, pc24, kViolationTarget,
                  "returned a PC that is not a declared mod_hook_target");
        return 0;
    }
    return (bank << 16) | (r & 0xFFFFu);
}

/* Interpreter tier: one registration per armed hook PC. The armed flag is
 * checked again here, so a hook disarmed by another callback at this same
 * instruction does not run. */
static void mod_hook_interp(CpuState *cpu, uint32_t pc24) {
    for (unsigned p = 0; p < s_program_count; ++p) {
        for (unsigned i = 0; i < s_programs[p].count; ++i) {
            const SnesModHookDecl *d = &s_programs[p].table[i];
            if (!s_programs[p].armed[d->slot] || !decl_has_pc(d, pc24))
                continue;
            const uint32 r = snes_mod_hook_invoke(cpu, d, pc24);
            if (r) interp_bridge_pre_opcode_redirect(r);
            return;
        }
    }
}
