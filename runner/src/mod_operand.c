/*
 * Runtime half of cfg `mod_operand` (docs/MOD_OPERAND.md). Sites are keyed by
 * the ROM offset of their opcode byte, so every bank alias of a site (LoROM
 * $00/$80, HiROM $00/$40/$80/$C0) shares one value without a mapping table.
 *
 * Every program module registers its own sites with the bytes ITS image held
 * there; two modules may declare the same offset with different bytes. Only
 * the active module's site can be live. A site keeps the owner's request
 * (value + intent) while its guard fails, comes back by itself when the bytes
 * hold again (snes_mod_operand_revalidate), and observers hear both
 * transitions.
 */
#include "mod_operand.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <limits.h>

#include "cpu_state.h"
#include "program_module.h"
#include "snes/cart.h"
#include "snes/interp816.h"
#include "snes/snes.h"

extern Snes *g_snes;

typedef struct {
    uint32 offset;
    unsigned order;         /* registration order: stable sort tie-break */
    const char *module;     /* program module symbol prefix; "" = stock */
    uint16 value;           /* a direct owner's requested value */
    bool intended;          /* a direct owner asked for `value` */
    unsigned holds;         /* feature groups holding `hold_value` (mod_group.c) */
    unsigned reviewed;      /* ... holding it on reviewed guard bytes */
    bool has_recorded;      /* `recorded`: those bytes, as last reviewed */
    uint8 recorded[4];
    uint16 hold_value;
    bool live;              /* compiled code and the interpreter see `value` */
    uint8 guard_length;     /* 0: registered without expected bytes */
    uint8 guard[4];
    char refusal[96];       /* why the last set/revalidation refused, or "" */
} OperandSite;
/* Sized from declarations before main(), never allocated during execution. */
static OperandSite *s_sites;
static unsigned s_site_count;
enum { kMaxObservers = 8 };
static SnesModOperandObserver s_observers[kMaxObservers];
static unsigned s_observer_count;

/* Read by snes_mod_operand() in compiled code: zero means "all stock". */
unsigned g_snes_mod_operand_active;

static bool rom_offset_of(uint32 pc24, uint32 *offset) {
    if (pc24 > 0xFFFFFFu || !g_snes || !g_snes->cart || !g_snes->cart->rom) return false;
    const uint8 *p = cart_getRomPtr(g_snes->cart, (uint8)(pc24 >> 16), (uint16)pc24);
    if (!p) return false;
    *offset = (uint32)(p - g_snes->cart->rom);
    return true;
}

/* First site at `offset` (all modules' declarations of it are adjacent). */
static unsigned lower_bound(uint32 offset) {
    unsigned lo = 0, hi = s_site_count;
    while (lo < hi) {
        unsigned mid = lo + (hi - lo) / 2;
        if (s_sites[mid].offset < offset) lo = mid + 1;
        else hi = mid;
    }
    return lo;
}

static bool site_module_active(const OperandSite *site) {
    return !strcmp(site->module, snes_program_module_active_prefix());
}

/* Requested by a direct owner or held by a feature group; a hold wins. */
static bool held(const OperandSite *site) { return site->holds || site->reviewed; }
static bool wanted(const OperandSite *site) { return site->intended || held(site); }
static uint16 effective_value(const OperandSite *site) {
    return held(site) ? site->hold_value : site->value;
}

/* The site at `offset` that belongs to the active module, or NULL. */
static OperandSite *active_site(uint32 offset) {
    for (unsigned i = lower_bound(offset); i < s_site_count && s_sites[i].offset == offset; ++i)
        if (site_module_active(&s_sites[i])) return &s_sites[i];
    return NULL;
}

static bool interp_override(uint32 pc24, uint16 *value);
static void on_module_select(const SnesProgramModule *module);

static int compare_sites(const void *a, const void *b) {
    const OperandSite *x = a, *y = b;
    if (x->offset != y->offset) return (x->offset > y->offset) - (x->offset < y->offset);
    return (x->order > y->order) - (x->order < y->order);
}

static unsigned s_next_order;

static bool register_sites(const char *module, const uint32 *rom_offsets,
                           const SnesModOperandSite *guarded, unsigned count) {
    if (!count) return true;
    if ((!rom_offsets && !guarded) || count > UINT_MAX - s_site_count) return false;
#if SIZE_MAX <= UINT_MAX
    if (count + s_site_count > SIZE_MAX / sizeof(OperandSite)) return false;
#endif
    OperandSite *sites = calloc(count + s_site_count, sizeof(*sites));
    if (!sites) return false;
    if (s_site_count) memcpy(sites, s_sites, s_site_count * sizeof(*sites));
    for (unsigned i = 0; i < count; ++i) {
        OperandSite *site = &sites[s_site_count + i];
        site->module = module ? module : "";
        site->order = s_next_order + i;
        if (guarded) {
            if (guarded[i].length > 4) { free(sites); return false; }
            site->offset = guarded[i].offset;
            site->guard_length = guarded[i].length;
            memcpy(site->guard, guarded[i].bytes, sizeof(site->guard));
        } else {
            site->offset = rom_offsets[i];
        }
    }
    unsigned total = count + s_site_count, unique = 0;
    qsort(sites, total, sizeof(*sites), compare_sites);
    /* One site per (offset, module); a module declaring an offset twice keeps
     * its first registration. Different modules keep their own rows. */
    for (unsigned i = 0; i < total; ++i) {
        bool dup = false;
        for (unsigned j = unique; j-- > 0 && sites[j].offset == sites[i].offset;)
            if (!strcmp(sites[j].module, sites[i].module)) { dup = true; break; }
        if (!dup) sites[unique++] = sites[i];
    }
    free(s_sites);
    s_sites = sites;
    s_site_count = unique;
    s_next_order += count;
    interp816_set_operand_override(interp_override);
    (void)snes_program_module_add_select_listener(on_module_select);
    return true;
}

bool snes_mod_operand_register_sites(const uint32 *rom_offsets, unsigned count) {
    return register_sites("", rom_offsets, NULL, count);
}

bool snes_mod_operand_register_guarded_sites(const SnesModOperandSite *sites,
                                             unsigned count) {
    return register_sites("", NULL, sites, count);
}

bool snes_mod_operand_register_guarded_module(const char *symbol_prefix,
                                              const SnesModOperandSite *sites,
                                              unsigned count) {
    return register_sites(symbol_prefix, NULL, sites, count);
}

/* The site's guard bytes in the loaded cartridge; NULL when they lie outside
 * it or there is none. */
static const uint8 *live_bytes(const OperandSite *site) {
    const Cart *cart = g_snes ? g_snes->cart : NULL;
    return cart && cart->rom && site->guard_length &&
        (uint64_t)site->offset + site->guard_length <= (uint64_t)cart->romSize ? cart->rom + site->offset : NULL;
}

/* 1 when the loaded cartridge holds the generator's bytes at the site, or the
 * ones recorded for its reviewed holds, or bytes `accept` (may be NULL) takes
 * at the same opcode, which *accepted counts;
 * -1 when there is no cartridge to check (between machines). */
static int guard_holds(const OperandSite *site, uint32 pc24, SnesModOperandGuardAccept accept, void *context,
                       unsigned *accepted, char *reason, size_t cap) {
    if (!site->guard_length) return 1;
    const Cart *cart = g_snes ? g_snes->cart : NULL;
    if (!cart || !cart->rom) return -1;
    const uint8 *now = live_bytes(site);
    if (now && site->reviewed && site->has_recorded && !memcmp(now, site->recorded, site->guard_length))
        return 1;
    if (now && accept && memcmp(now, site->guard, site->guard_length) && now[0] == site->guard[0] &&
        accept(context, pc24, site->guard, now, site->guard_length)) {
        if (accepted) ++*accepted;
        return 1;
    }
    for (unsigned b = 0; b < site->guard_length; ++b) {
        uint32 at = site->offset + b;
        if (at >= (uint32)cart->romSize || cart->rom[at] != site->guard[b]) {
            snprintf(reason, cap, "ROM offset $%06X byte %u is %02X, expected %02X",
                     (unsigned)site->offset, b,
                     at < (uint32)cart->romSize ? cart->rom[at] : 0, site->guard[b]);
            return 0;
        }
    }
    return 1;
}

static void set_live(OperandSite *site, bool live) {
    if (site->live == live) return;
    site->live = live;
    if (live) ++g_snes_mod_operand_active;
    else --g_snes_mod_operand_active;
}

/* Bring `live` in line with intent, module and guard. +1 came back, -1 went
 * away (intended sites only), 0 otherwise. Observers hear only transitions
 * the image or module caused (`notify`, revalidation). */
static int update(OperandSite *site, const char *verb, bool notify) {
    const bool was = site->live;
    char reason[96] = "";
    bool live = wanted(site);
    if (live && !site_module_active(site)) {
        live = false;
        snprintf(reason, sizeof(reason), "declared by program module '%s', not the active one",
                 site->module[0] ? site->module : "stock");
    } else if (live) {
        int g = guard_holds(site, 0, NULL, NULL, NULL, reason, sizeof(reason));
        if (g < 0) { set_live(site, false); return 0; }   /* decide later */
        if (!g) {
            live = false;
            if (strcmp(site->refusal, reason)) {   /* logged once per reason */
                snprintf(site->refusal, sizeof(site->refusal), "%s", reason);
                fprintf(stderr, "[mod_operand] ROM offset $%06X %s: %s\n",
                        (unsigned)site->offset, was ? verb : "refused", reason);
            }
        } else {
            site->refusal[0] = 0;
        }
    } else {
        site->refusal[0] = 0;
    }
    set_live(site, live);
    if (was == live || !wanted(site)) return 0;
    for (unsigned i = 0; notify && i < s_observer_count; ++i)
        s_observers[i](site->offset, live, live ? "" : reason);
    return live ? 1 : -1;
}

bool snes_mod_operand_set(uint32 pc24, uint16 value) {
    uint32 offset;
    bool found = false;
    if (rom_offset_of(pc24, &offset))
        for (unsigned i = lower_bound(offset); i < s_site_count && s_sites[i].offset == offset; ++i) {
            OperandSite *site = &s_sites[i];
            found = true;
            site->intended = true;
            site->value = value;
            (void)update(site, "cleared", false);
        }
    if (!found)
        fprintf(stderr, "[mod_operand] $%06X is not a declared mod_operand "
                "site; the operand stays stock\n", (unsigned)pc24);
    return found;
}

SnesModOperandState snes_mod_operand_state(uint32 pc24, const char **reason) {
    uint32 offset;
    if (reason) *reason = NULL;
    if (!rom_offset_of(pc24, &offset)) return SNES_MOD_OPERAND_UNDECLARED;
    unsigned i = lower_bound(offset);
    if (i >= s_site_count || s_sites[i].offset != offset) return SNES_MOD_OPERAND_UNDECLARED;
    const OperandSite *site = active_site(offset);
    if (!site) {
        if (reason) *reason = "declared only by an inactive program module";
        return SNES_MOD_OPERAND_INACTIVE_PROGRAM;
    }
    if (site->live) return SNES_MOD_OPERAND_LIVE;
    if (!wanted(site)) return SNES_MOD_OPERAND_OFF;
    if (reason) *reason = site->refusal[0] ? site->refusal
                        : "no loaded cartridge to validate the site against yet";
    return SNES_MOD_OPERAND_REFUSED;
}

const char *snes_mod_operand_refusal(uint32 pc24) {
    const char *reason = NULL;
    return snes_mod_operand_state(pc24, &reason) == SNES_MOD_OPERAND_REFUSED ? reason : NULL;
}

bool snes_mod_operand_hold(uint32 pc24, uint16 value, bool hold) {
    uint32 offset;
    bool found = false;
    if (rom_offset_of(pc24, &offset))
        for (unsigned i = lower_bound(offset); i < s_site_count && s_sites[i].offset == offset; ++i) {
            OperandSite *site = &s_sites[i];
            found = true;
            if (hold) { if (site->holds != UINT_MAX) ++site->holds; site->hold_value = value; }
            else if (site->holds) --site->holds;
            (void)update(site, "cleared", false);
        }
    return found;
}

bool snes_mod_operand_hold_reviewed(uint32 pc24, uint16 value, bool hold) {
    uint32 offset;
    bool found = false;
    if (rom_offset_of(pc24, &offset))
        for (unsigned i = lower_bound(offset); i < s_site_count && s_sites[i].offset == offset; ++i) {
            OperandSite *site = &s_sites[i];
            const uint8 *now = live_bytes(site);
            found = true;
            if (hold) { if (site->reviewed != UINT_MAX) ++site->reviewed; site->hold_value = value; }
            else if (site->reviewed) --site->reviewed;
            if (!site->reviewed) site->has_recorded = false;
            else if (hold && now) {
                memcpy(site->recorded, now, site->guard_length);
                site->has_recorded = true;
            }
            (void)update(site, "cleared", false);
        }
    return found;
}

SnesModOperandState snes_mod_operand_probe(uint32 pc24, char *reason, size_t cap,
                                           int32_t *requested) {
    return snes_mod_operand_probe_reviewed(pc24, NULL, NULL, NULL, reason, cap, requested);
}

SnesModOperandState snes_mod_operand_probe_reviewed(uint32 pc24, SnesModOperandGuardAccept accept, void *context,
                                                    unsigned *accepted, char *reason, size_t cap,
                                                    int32_t *requested) {
    uint32 offset;
    char why[96] = "";
    SnesModOperandState state = SNES_MOD_OPERAND_UNDECLARED;
    if (requested) *requested = -1;
    if (!rom_offset_of(pc24, &offset)) {
        snprintf(why, sizeof(why), "%s", g_snes && g_snes->cart && g_snes->cart->rom
                 ? "not a cartridge ROM address" : "no loaded cartridge to validate the site against yet");
        if (!(g_snes && g_snes->cart && g_snes->cart->rom)) state = SNES_MOD_OPERAND_REFUSED;
    } else if (lower_bound(offset) >= s_site_count || s_sites[lower_bound(offset)].offset != offset) {
        snprintf(why, sizeof(why), "not a declared mod_operand site");
    } else {
        const OperandSite *site = active_site(offset);
        if (!site) {
            state = SNES_MOD_OPERAND_INACTIVE_PROGRAM;
            snprintf(why, sizeof(why), "declared only by an inactive program module");
        } else {
            if (requested && wanted(site)) *requested = effective_value(site);
            /* What a caller asks is whether ITS hold could be live: bytes
             * recorded for another holder say nothing about that. */
            OperandSite fresh = *site;
            fresh.has_recorded = false;
            int g = guard_holds(&fresh, pc24, accept, context, accepted, why, sizeof(why));
            if (g > 0) { state = SNES_MOD_OPERAND_LIVE; why[0] = 0; }
            else {
                state = SNES_MOD_OPERAND_REFUSED;
                if (g < 0) snprintf(why, sizeof(why), "no loaded cartridge to validate the site against yet");
            }
        }
    }
    if (reason && cap) snprintf(reason, cap, "%s", why);
    return state;
}

bool snes_mod_operand_add_observer(SnesModOperandObserver observer) {
    if (!observer) return false;
    for (unsigned i = 0; i < s_observer_count; ++i)
        if (s_observers[i] == observer) return true;
    if (s_observer_count == kMaxObservers) return false;
    s_observers[s_observer_count++] = observer;
    return true;
}

unsigned snes_mod_operand_revalidate_counts(unsigned *restored) {
    unsigned revoked = 0, back = 0;
    for (unsigned i = 0; i < s_site_count; ++i) {
        if (!wanted(&s_sites[i])) continue;
        int t = update(&s_sites[i], "cleared after an image edit", true);
        if (t < 0) ++revoked;
        else if (t > 0) ++back;
    }
    if (restored) *restored = back;
    return revoked;
}

unsigned snes_mod_operand_revalidate(void) { return snes_mod_operand_revalidate_counts(NULL); }

static void on_module_select(const SnesProgramModule *module) {
    (void)module;
    (void)snes_mod_operand_revalidate();
}

unsigned snes_mod_operand_refusal_count(void) {
    unsigned n = 0;
    for (unsigned i = 0; i < s_site_count; ++i) n += s_sites[i].refusal[0] != 0;
    return n;
}

void snes_mod_operand_report(FILE *out) {
    unsigned n = snes_mod_operand_refusal_count();
    if (!n) return;
    fprintf(out, "[mod_operand] guard refusals=%u\n", n);
    for (unsigned i = 0; i < s_site_count; ++i)
        if (s_sites[i].refusal[0])
            fprintf(out, "[mod_operand] refused ROM offset $%06X: %s\n",
                    (unsigned)s_sites[i].offset, s_sites[i].refusal);
}

void snes_mod_operand_clear(uint32 pc24) {
    uint32 offset;
    if (!rom_offset_of(pc24, &offset)) return;
    /* Drops the direct request; a group's hold (if any) stays in effect. */
    for (unsigned i = lower_bound(offset); i < s_site_count && s_sites[i].offset == offset; ++i) {
        s_sites[i].intended = false;
        s_sites[i].refusal[0] = 0;
        if (held(&s_sites[i])) (void)update(&s_sites[i], "cleared", false);
        else set_live(&s_sites[i], false);
    }
}

void snes_mod_operand_clear_all(void) {
    for (unsigned i = 0; i < s_site_count; ++i) {
        s_sites[i].intended = false;
        s_sites[i].holds = s_sites[i].reviewed = 0;
        s_sites[i].has_recorded = false;
        s_sites[i].live = false;
        s_sites[i].refusal[0] = 0;
    }
    g_snes_mod_operand_active = 0;
}

bool snes_mod_operand_get(uint32 pc24, uint16 *value) {
    uint32 offset;
    if (!value || !g_snes_mod_operand_active || !rom_offset_of(pc24, &offset)) return false;
    const OperandSite *site = active_site(offset);
    if (!site || !site->live) return false;
    *value = effective_value(site);
    return true;
}

unsigned snes_mod_operand_active_count(void) { return g_snes_mod_operand_active; }

uint16 snes_mod_operand_lookup(uint32 pc24, uint16 stock) {
    uint16 value;
    return snes_mod_operand_get(pc24, &value) ? value : stock;
}

static bool interp_override(uint32 pc24, uint16 *value) {
    return snes_mod_operand_get(pc24, value);
}
