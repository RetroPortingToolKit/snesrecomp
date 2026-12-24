/*
 * Feature groups (mod_group.h): one objective, atomic on/off decision per mod
 * feature from its hook and operand sites, the original code it assumes or
 * mirrors, the ROM data it reads at fixed addresses and the RAM it writes.
 */
#include "mod_group.h"

#include <stdlib.h>
#include <string.h>

#include "mod_hook.h"
#include "mod_operand.h"
#include "program_module.h"
#include "program_sources.h"
#include "sha256.h"
#include "snes/cart.h"
#include "snes/snes.h"

extern Snes *g_snes;

enum { kMaxGroups = 160, kReasonCap = 512, kDetailCap = 320 };

typedef struct Group {
    char name[64];
    uint32_t *hooks; unsigned hook_count;
    uint32_t *operands; uint16_t *values; unsigned operand_count;
    uint32_t *routines; unsigned routine_count;
    SnesModDataRange *data; unsigned data_count;
    SnesModRamRange *scratch; unsigned scratch_count;
    SnesModRamRange *state; unsigned state_count;
    bool *hook_reviewed, *operand_reviewed;   /* per site: held on reviewed guard bytes */
    SnesModDataRange *code; unsigned code_count;
    char *summary;
    char (*needs)[64]; unsigned need_count;
    SnesModGroupChange on_change;
    SnesModGroupUnwind unwind_restored;
    void *context;
    bool used, requested, decided, live, holding, was_off;
    unsigned reviewed;   /* reviewed differences the last decision relied on */
    bool was_live;   /* on at some point this plan, under this name: kept by a
                      * withdrawal and by a redefinition (session snapshots
                      * taken while it was on outlive both) */
    char reason[kReasonCap];
} Group;

static Group s_groups[kMaxGroups];
static unsigned s_group_count;
static bool s_listening;
static unsigned s_defer;   /* snes_mod_group_defer nesting */
static bool s_reported;    /* the start report is out */
static bool s_restored, s_restored_from_file;   /* a restore during a batch, handled at its end */

static uint8_t *s_reference;
static size_t s_reference_size;
static void (*s_reference_loader)(void);   /* cleared when it has run */
static uint8_t s_reference_sha256[32];
static bool s_reference_named;             /* s_reference_sha256 is the original's */

/* Reviewed differences of one image (snes_mod_group_set_reviewed). `holds` is
 * the byte check, cached per image generation; `used` is per decision. */
typedef struct Reviewed {
    SnesModReviewed entry;
    uint64_t generation;
    const uint8_t *rom;
    bool checked, holds, used;
} Reviewed;
static Reviewed *s_reviewed;
static unsigned s_reviewed_count;
static uint8_t s_reviewed_image[32];
static bool s_reviewed_stale_said;

static char s_content_label[96];
static bool s_content_active, s_content_claims_unused;
static SnesModRamRange *s_content_free, *s_content_claimed;
static unsigned s_content_free_count, s_content_claimed_count;

/* ---- small helpers ------------------------------------------------------ */

static void *dup_array(const void *src, size_t count, size_t size) {
    if (!count || !src) return NULL;
    void *p = malloc(count * size);
    if (p) memcpy(p, src, count * size);
    return p;
}

static void group_free(Group *g) {
    free(g->hooks); free(g->operands); free(g->values); free(g->routines);
    free(g->data); free(g->scratch); free(g->state); free(g->code); free(g->summary);
    free(g->needs); free(g->hook_reviewed); free(g->operand_reviewed);
    memset(g, 0, sizeof(*g));
}

static const Cart *loaded_cart(void) {
    return g_snes && g_snes->cart && g_snes->cart->rom ? g_snes->cart : NULL;
}

static size_t image_size(const Cart *cart) {
    return cart->romImageSize ? cart->romImageSize : cart->romSize;
}

static bool rom_offset(uint32_t pc24, uint32_t *offset) {
    const Cart *cart = loaded_cart();
    if (!cart || pc24 > 0xFFFFFFu) return false;
    const uint8_t *p = cart_getRomPtr((Cart *)cart, (uint8_t)(pc24 >> 16), (uint16_t)pc24);
    if (!p) return false;
    *offset = (uint32_t)(p - cart->rom);
    return true;
}

/* $00-$3F/$80-$BF:0000-1FFF are the low-RAM mirror of $7E:0000-1FFF. */
static uint32_t ram_bus(uint32_t a) {
    uint32_t bank = (a >> 16) & 0xFFu;
    if (bank == 0x7Eu || bank == 0x7Fu) return a & 0xFFFFFFu;
    if ((bank < 0x40u || (bank >= 0x80u && bank < 0xC0u)) && (a & 0xFFFFu) < 0x2000u)
        return 0x7E0000u | (a & 0x1FFFu);
    return a & 0xFFFFFFu;   /* not WRAM: compared as given */
}

static SnesModRamRange norm(SnesModRamRange r) {
    SnesModRamRange n = { ram_bus(r.first), ram_bus(r.last) };
    if (n.last < n.first) n.last = n.first;
    return n;
}

static bool overlaps(SnesModRamRange a, SnesModRamRange b) {
    return a.first <= b.last && b.first <= a.last;
}

/* Is every byte of r inside the union of `ranges`? */
static bool covered(SnesModRamRange r, const SnesModRamRange *ranges, unsigned count) {
    uint32_t at = r.first;
    for (bool progress = true; progress && at <= r.last;) {
        progress = false;
        for (unsigned i = 0; i < count; ++i)
            if (ranges[i].first <= at && at <= ranges[i].last) {
                if (ranges[i].last >= r.last) return true;
                at = ranges[i].last + 1;
                progress = true;
            }
    }
    return at > r.last;
}

static void describe_ram(char *out, size_t cap, SnesModRamRange r) {
    snprintf(out, cap, "WRAM $%02X:%04X-$%02X:%04X", (unsigned)(r.first >> 16), (unsigned)(r.first & 0xFFFF),
             (unsigned)(r.last >> 16), (unsigned)(r.last & 0xFFFF));
}

/* The verified original's bytes, loaded when a comparison first needs them. */
static const uint8_t *reference_image(void) {
    if (!s_reference && s_reference_loader) {
        void (*load)(void) = s_reference_loader;
        s_reference_loader = NULL;
        load();
    }
    return s_reference;
}

/* Is the loaded image the verified original by digest? No bytes compared or
 * loaded; -1 when no digest is known for either side. */
static int image_has_reference_digest(void) {
    const Cart *cart = loaded_cart();
    return cart && s_reference_named
        ? snes_program_sources_image_is(cart->rom, image_size(cart), s_reference_sha256) : -1;
}

/* Is the loaded image byte-identical to the verified original? Cached per
 * image generation. */
static bool image_is_reference(void) {
    static uint64_t cached_generation = UINT64_MAX;
    static const uint8_t *cached_rom;
    static size_t cached_size;
    static bool cached;
    const Cart *cart = loaded_cart();
    const int by_digest = image_has_reference_digest();
    if (by_digest >= 0) return by_digest != 0;
    if (!cart || !reference_image()) return false;
    uint64_t generation = snes_loaded_image_generation();
    size_t size = image_size(cart);
    if (generation == cached_generation && cached_rom == cart->rom && cached_size == size) return cached;
    cached_generation = generation; cached_rom = cart->rom; cached_size = size;
    cached = size == s_reference_size && !memcmp(cart->rom, s_reference, size);
    return cached;
}

/* ---- reviewed differences ----------------------------------------------- */

/* The bus address of an image offset, for messages: whichever plain mapping
 * the cartridge resolves back to it, else the offset itself. */
static void describe_offset(char *out, size_t cap, uint32_t offset) {
    const uint32_t guesses[] = { ((offset / 0x8000u) | 0x80u) << 16 | 0x8000u | (offset & 0x7FFFu),
                                 0xC00000u + offset };
    for (unsigned i = 0; i < 2; ++i) {
        uint32_t at;
        if (guesses[i] <= 0xFFFFFFu && rom_offset(guesses[i], &at) && at == offset) {
            snprintf(out, cap, "$%06X", (unsigned)guesses[i]);
            return;
        }
    }
    snprintf(out, cap, "image offset 0x%X", (unsigned)offset);
}

/* Does the table speak about the image this machine was loaded with? */
static bool reviewed_applies(void) {
    if (!s_reviewed_count) return false;
    const int same = snes_program_sources_loaded_image_is(s_reviewed_image);
    if (same == 0 && !s_reviewed_stale_said) {
        s_reviewed_stale_said = true;
        fprintf(stderr, "[mods] the reviewed differences are for another image than the one loaded; none is accepted\n");
    }
    return same == 1;
}

/* Where entry `r` lies in the loaded image, when it holds its reviewed bytes. */
static bool reviewed_holds(Reviewed *r, uint32_t *offset) {
    const Cart *cart = loaded_cart();
    if (!cart || !rom_offset(r->entry.pc24, offset) ||
        *offset + (uint64_t)r->entry.length > (uint64_t)image_size(cart)) return false;
    const uint64_t generation = snes_loaded_image_generation();
    if (!r->checked || r->generation != generation || r->rom != cart->rom) {
        uint8_t digest[32];
        sha256_compute(cart->rom + *offset, r->entry.length, digest);
        r->holds = !memcmp(digest, r->entry.sha256, 32);
        r->generation = generation; r->rom = cart->rom; r->checked = true;
    }
    return r->holds;
}

/* What a check of one group asks with. `missed` names the first difference
 * nothing covers (or whose reviewed bytes are gone), for the reason. */
typedef struct Review {
    const char *group;
    SnesModReviewedKind kind;
    char missed[96];
} Review;

/* Is every byte of the image range that differs from the original covered by
 * the group's reviewed differences of this kind? */
static bool review_range(Review *q, uint32_t offset, uint32_t length) {
    const Cart *cart = loaded_cart();
    const uint8_t *original = cart && reviewed_applies() ? reference_image() : NULL;
    if (!original || offset + (uint64_t)length > image_size(cart)) return false;
    char where[40];
    for (uint32_t at = offset, end = offset + length; at < end;) {
        /* Past the original's end every byte is a difference. */
        if (at < s_reference_size && cart->rom[at] == original[at]) { ++at; continue; }
        uint32_t next = at;
        bool changed_since = false;
        for (unsigned i = 0; i < s_reviewed_count && next == at; ++i) {
            Reviewed *r = &s_reviewed[i];
            uint32_t first;
            if (r->entry.kind != q->kind || strcmp(r->entry.group, q->group) ||
                !rom_offset(r->entry.pc24, &first) || at < first || at - first >= r->entry.length) continue;
            if (!reviewed_holds(r, &first)) { changed_since = true; continue; }
            r->used = true;
            next = first + r->entry.length;
        }
        if (next == at) {
            describe_offset(where, sizeof(where), at);
            snprintf(q->missed, sizeof(q->missed), changed_since
                ? "; the reviewed bytes at %s changed" : "; %s is not a reviewed difference", where);
            return false;
        }
        at = next;
    }
    return true;
}

static bool review_span(void *context, uint32_t offset, uint32_t length) {
    return review_range(context, offset, length);
}

static bool review_guard(void *context, const SnesModHookGuard *guard, const uint8 *live) {
    Review *q = context;
    (void)live;   /* the entry's digest is taken from the same loaded bytes */
    if (!reviewed_applies()) return false;
    for (unsigned i = 0; i < s_reviewed_count; ++i) {
        Reviewed *r = &s_reviewed[i];
        uint32_t offset;
        if (r->entry.kind != SNES_MOD_REVIEWED_GUARD || strcmp(r->entry.group, q->group) ||
            ((r->entry.pc24 ^ guard->pc24) & 0x7FFFFFu) || r->entry.length != guard->length ||
            !reviewed_holds(r, &offset)) continue;
        r->used = true;
        return true;
    }
    return false;
}

static bool review_operand(void *context, uint32 pc24, const uint8 *expected, const uint8 *live, unsigned length) {
    SnesModHookGuard guard = { .pc24 = pc24, .length = (uint8)length };
    memcpy(guard.bytes, expected, length < sizeof(guard.bytes) ? length : sizeof(guard.bytes));
    return review_guard(context, &guard, live);
}

static void review_begin(const Group *g) {
    for (unsigned i = 0; i < s_reviewed_count; ++i)
        if (!strcmp(s_reviewed[i].entry.group, g->name)) s_reviewed[i].used = false;
}

static unsigned review_used(const char *group) {
    unsigned n = 0;
    for (unsigned i = 0; i < s_reviewed_count; ++i)
        n += s_reviewed[i].used && !strcmp(s_reviewed[i].entry.group, group);
    return n;
}

/* ---- the decision ------------------------------------------------------- */

enum { kOff = 0, kOn = 1, kPending = 2 };

/* Is the image byte at `offset` inside one of the group's declared original
 * code ranges? */
static bool in_code_range(const Group *g, uint32_t offset) {
    for (unsigned i = 0; i < g->code_count; ++i) {
        uint32_t at;
        if (rom_offset(g->code[i].pc24, &at) && offset >= at && offset - at < g->code[i].length) return true;
    }
    return false;
}

/* Original code at pc (declared routine entry) / covering `offset` (a site):
 * every certified routine covering it must have its own bytes unchanged
 * (program_sources.h snes_program_sources_code_state). A site no certified
 * routine covers relies on code nothing certifies, so the group must declare
 * that code as an original-code range (checked byte for byte against the
 * verified original); otherwise the group is off as a declaration defect. */
static int check_code(const Group *g, uint32_t pc, uint32_t offset, bool site, char *why, size_t cap) {
    char detail[kDetailCap];
    Review review = { g->name, SNES_MOD_REVIEWED_CODE, "" };
    int r = snes_program_sources_code_state_accepting(pc, offset, s_reviewed_count ? review_span : NULL,
                                                      &review, detail, sizeof(detail));
    if (r == 1) return kOn;
    if (r == -2) return kPending;
    if (r == -3 && site && offset != UINT32_MAX && in_code_range(g, offset)) return kOn;
    if (r == -1 && image_is_reference()) return kOn;   /* uncertified, but the original's bytes */
    if (r == 0)
        snprintf(why, cap, "%s $%06X changed in the loaded image (%s%s)",
                 site ? "the routine containing" : "routine", (unsigned)pc, detail, review.missed);
    else if (r == -3 && site)
        snprintf(why, cap, "no certified routine covers $%06X and the feature declares no original-code "
                 "range for it (build defect)", (unsigned)pc);
    else if (r == -3)
        snprintf(why, cap, "declared routine $%06X is not code of this program (build defect)", (unsigned)pc);
    else
        snprintf(why, cap, "cannot verify routine $%06X: %s", (unsigned)pc, detail);
    return kOff;
}

static bool holds_operand(const Group *self, uint32_t pc, uint16_t *value) {
    for (unsigned i = 0; i < s_group_count; ++i) {
        const Group *o = &s_groups[i];
        if (o == self || !o->used || !o->holding) continue;
        for (unsigned j = 0; j < o->operand_count; ++j)
            if ((o->operands[j] & 0x7FFFFFu) == (pc & 0x7FFFFFu)) { *value = o->values[j]; return true; }
    }
    return false;
}

/* A hook as this group may hold it; *reviewed: only on reviewed guard bytes. */
static SnesModHookState probe_hook(const Group *g, uint32_t pc, bool *reviewed, char *detail, size_t cap) {
    Review review = { g->name, SNES_MOD_REVIEWED_GUARD, "" };
    unsigned accepted = 0;
    SnesModHookState st = snes_mod_hook_probe_reviewed(pc, s_reviewed_count ? review_guard : NULL,
                                                       &review, &accepted, detail, cap);
    if (reviewed) *reviewed = st == SNES_MOD_HOOK_LIVE && accepted;
    return st;
}

/* An operand site, the same way. */
static SnesModOperandState probe_operand(const Group *g, uint32_t pc, bool *reviewed, char *detail, size_t cap,
                                         int32_t *requested) {
    Review review = { g->name, SNES_MOD_REVIEWED_GUARD, "" };
    unsigned accepted = 0;
    SnesModOperandState st = snes_mod_operand_probe_reviewed(pc, s_reviewed_count ? review_operand : NULL,
                                                             &review, &accepted, detail, cap, requested);
    if (reviewed) *reviewed = st == SNES_MOD_OPERAND_LIVE && accepted;
    return st;
}

/* The group's own checks: sites, code, data, RAM (not its requirements). */
static int decide_own(const Group *g, char *why, size_t cap) {
    why[0] = 0;
    const Cart *cart = loaded_cart();
    if (!cart) return kPending;
    if (s_reviewed_count) review_begin(g);
    char detail[kDetailCap];
    for (unsigned i = 0; i < g->hook_count; ++i) {
        SnesModHookState st = probe_hook(g, g->hooks[i], NULL, detail, sizeof(detail));
        if (st == SNES_MOD_HOOK_LIVE) continue;
        if (st == SNES_MOD_HOOK_UNDECLARED)
            snprintf(why, cap, "no mod_hook is declared at $%06X (build defect)", (unsigned)g->hooks[i]);
        else
            snprintf(why, cap, "hook $%06X cannot go live: %s", (unsigned)g->hooks[i], detail);
        return kOff;
    }
    for (unsigned i = 0; i < g->operand_count; ++i) {
        int32_t requested = -1;
        SnesModOperandState st = probe_operand(g, g->operands[i], NULL, detail, sizeof(detail), &requested);
        if (st == SNES_MOD_OPERAND_UNDECLARED) {
            snprintf(why, cap, "no mod_operand is declared at $%06X (build defect)", (unsigned)g->operands[i]);
            return kOff;
        }
        if (st != SNES_MOD_OPERAND_LIVE) {
            snprintf(why, cap, "operand $%06X cannot go live: %s", (unsigned)g->operands[i], detail);
            return kOff;
        }
        uint16_t other;
        if (holds_operand(g, g->operands[i], &other) && other != g->values[i]) {
            snprintf(why, cap, "operand $%06X is already set to %u by another feature (this one needs %u)",
                     (unsigned)g->operands[i], (unsigned)other, (unsigned)g->values[i]);
            return kOff;
        }
        if (!g->holding && requested >= 0 && !holds_operand(g, g->operands[i], &other) &&
            (uint16_t)requested != g->values[i]) {
            snprintf(why, cap, "operand $%06X is already set to %u by another owner (this one needs %u)",
                     (unsigned)g->operands[i], (unsigned)requested, (unsigned)g->values[i]);
            return kOff;
        }
    }
    int pending = 0;
    for (unsigned i = 0; i < g->hook_count + g->operand_count; ++i) {
        uint32_t pc = i < g->hook_count ? g->hooks[i] : g->operands[i - g->hook_count];
        uint32_t offset;
        if (!rom_offset(pc, &offset)) offset = UINT32_MAX;
        int r = check_code(g, pc, offset, true, why, cap);
        if (r == kOff) return kOff;
        if (r == kPending) pending = 1;
    }
    for (unsigned i = 0; i < g->routine_count; ++i) {
        int r = check_code(g, g->routines[i], UINT32_MAX, false, why, cap);
        if (r == kOff) return kOff;
        if (r == kPending) pending = 1;
    }
    for (unsigned k = 0; k < 2; ++k) {
        const SnesModDataRange *list = k ? g->code : g->data;
        unsigned n = k ? g->code_count : g->data_count;
        const char *what = k ? "original code" : "ROM data";
        for (unsigned i = 0; i < n; ++i) {
            const SnesModDataRange *d = &list[i];
            uint32_t offset;
            if (!rom_offset(d->pc24, &offset) || offset + (uint64_t)d->length > (uint64_t)image_size(cart)) {
                snprintf(why, cap, "%s $%06X+%u is not in the loaded image", what, (unsigned)d->pc24, (unsigned)d->length);
                return kOff;
            }
            if (image_has_reference_digest() == 1) continue;   /* it is the original */
            if (!reference_image()) {
                snprintf(why, cap, "no verified original image to compare %s $%06X with", what, (unsigned)d->pc24);
                return kOff;
            }
            if (offset + (uint64_t)d->length > s_reference_size ||
                memcmp(cart->rom + offset, s_reference + offset, d->length)) {
                Review review = { g->name, k ? SNES_MOD_REVIEWED_CODE : SNES_MOD_REVIEWED_DATA, "" };
                if (s_reviewed_count && review_range(&review, offset, d->length)) continue;
                snprintf(why, cap, "%s $%06X+%u %s by this feature differs from the original%s", what,
                         (unsigned)d->pc24, (unsigned)d->length, k ? "relied on" : "read", review.missed);
                return kOff;
            }
        }
    }
    /* Code of the content's own that a reviewed difference runs: no check above
     * reaches it, so the entry itself is the check. */
    for (unsigned i = 0; i < s_reviewed_count && reviewed_applies(); ++i) {
        Reviewed *r = &s_reviewed[i];
        uint32_t offset;
        if (r->entry.kind != SNES_MOD_REVIEWED_ADDED || strcmp(r->entry.group, g->name)) continue;
        if (!reviewed_holds(r, &offset)) {
            snprintf(why, cap, "the content's code $%06X+%u, reviewed for this feature, changed",
                     (unsigned)r->entry.pc24, (unsigned)r->entry.length);
            return kOff;
        }
        r->used = true;
    }
    if (s_content_active) {
        char where[64];
        for (unsigned i = 0; i < g->scratch_count; ++i) {
            if (!s_content_claims_unused || covered(g->scratch[i], s_content_free, s_content_free_count))
                continue;
            describe_ram(where, sizeof(where), g->scratch[i]);
            snprintf(why, cap, "%s is unused by the original game and %s may use it (%s)", where,
                     s_content_label, s_content_free_count ? "its manifest does not free it"
                                                           : "no free-RAM list in its manifest");
            return kOff;
        }
        for (unsigned k = 0; k < 2; ++k) {
            const SnesModRamRange *list = k ? g->state : g->scratch;
            unsigned n = k ? g->state_count : g->scratch_count;
            for (unsigned i = 0; i < n; ++i)
                for (unsigned c = 0; c < s_content_claimed_count; ++c)
                    if (overlaps(list[i], s_content_claimed[c])) {
                        describe_ram(where, sizeof(where), list[i]);
                        snprintf(why, cap, "%s overlaps RAM %s's manifest claims", where, s_content_label);
                        return kOff;
                    }
        }
    }
    return pending ? kPending : kOn;
}

/* Own checks plus every required group's own checks, transitively (a cycle
 * is fine: the groups in it go on and off together). */
static int decide(const Group *g, char *why, size_t cap) {
    int verdict = decide_own(g, why, cap);
    if (verdict == kOff || !g->need_count) return verdict;
    bool pending = verdict == kPending;
    bool seen[kMaxGroups] = {false};
    const Group *queue[kMaxGroups];
    unsigned count = 0;
    seen[g - s_groups] = true;
    queue[count++] = g;
    char sub[kReasonCap];
    for (unsigned q = 0; q < count; ++q) {
        const Group *c = queue[q];
        for (unsigned r = 0; r < c->need_count; ++r) {
            int id = snes_mod_group_find(c->needs[r]);
            if (id < 0 || !s_groups[id].requested) {
                snprintf(why, cap, "needs %s, which is not requested", c->needs[r]);
                return kOff;
            }
            if (seen[id]) continue;
            seen[id] = true;
            int v = decide_own(&s_groups[id], sub, sizeof(sub));
            if (v == kOff) {
                snprintf(why, cap, "needs %s, which is off -- %.400s", c->needs[r], sub);
                return kOff;
            }
            pending |= v == kPending;
            queue[count++] = &s_groups[id];
        }
    }
    why[0] = 0;
    return pending ? kPending : kOn;
}

/* Does any requested group (other than `self`) require `name`? */
static bool required_by_other(const char *name, const Group *self) {
    for (unsigned i = 0; i < s_group_count; ++i) {
        const Group *g = &s_groups[i];
        if (g == self || !g->used || !g->requested) continue;
        for (unsigned r = 0; r < g->need_count; ++r)
            if (!strcmp(g->needs[r], name)) return true;
    }
    return false;
}

static void hold_hook(uint32_t pc, bool reviewed, bool hold) {
    if (reviewed) (void)snes_mod_hook_hold_reviewed(pc, hold);
    else (void)snes_mod_hook_hold(pc, hold);
}

static void hold_operand(uint32_t pc, uint16_t value, bool reviewed, bool hold) {
    if (reviewed) (void)snes_mod_operand_hold_reviewed(pc, value, hold);
    else (void)snes_mod_operand_hold(pc, value, hold);
}

static void take(Group *g, bool hold) {
    if (g->holding && hold) {
        /* Still on, but an image edit may have moved a site between the
         * original's guard bytes and reviewed ones. */
        for (unsigned i = 0; i < g->hook_count && s_reviewed_count; ++i) {
            bool reviewed = false;
            char detail[kDetailCap];
            (void)probe_hook(g, g->hooks[i], &reviewed, detail, sizeof(detail));
            if (reviewed == g->hook_reviewed[i]) continue;
            hold_hook(g->hooks[i], reviewed, true);
            hold_hook(g->hooks[i], !reviewed, false);
            g->hook_reviewed[i] = reviewed;
        }
        for (unsigned i = 0; i < g->operand_count && s_reviewed_count; ++i) {
            bool reviewed = false;
            char detail[kDetailCap];
            (void)probe_operand(g, g->operands[i], &reviewed, detail, sizeof(detail), NULL);
            if (reviewed == g->operand_reviewed[i]) continue;
            hold_operand(g->operands[i], g->values[i], reviewed, true);
            hold_operand(g->operands[i], g->values[i], !reviewed, false);
            g->operand_reviewed[i] = reviewed;
        }
        return;
    }
    if (g->holding == hold) return;
    for (unsigned i = 0; i < g->hook_count; ++i) {
        if (hold) {
            char detail[kDetailCap];
            g->hook_reviewed[i] = false;
            if (s_reviewed_count) (void)probe_hook(g, g->hooks[i], &g->hook_reviewed[i], detail, sizeof(detail));
        }
        hold_hook(g->hooks[i], g->hook_reviewed[i], hold);
    }
    for (unsigned i = 0; i < g->operand_count; ++i) {
        if (hold) {
            char detail[kDetailCap];
            g->operand_reviewed[i] = false;
            if (s_reviewed_count)
                (void)probe_operand(g, g->operands[i], &g->operand_reviewed[i], detail, sizeof(detail), NULL);
        }
        hold_operand(g->operands[i], g->values[i], g->operand_reviewed[i], hold);
    }
    g->holding = hold;
}

/* Apply a decision; report and call back on transitions. */
static void settle(Group *g, int verdict, const char *why) {
    if (verdict == kPending) {
        /* Nothing to validate against yet (between machines): hold nothing,
         * decide at the next revalidation. Not a refusal. */
        take(g, false);
        if (g->live && g->on_change) g->on_change(g->context, false, "waiting for the machine");
        g->live = false;
        g->decided = false;
        g->reason[0] = 0;
        return;
    }
    const bool on = verdict == kOn;
    g->reviewed = on ? review_used(g->name) : 0;
    const bool first = !g->decided, changed = first || g->live != on;
    /* Requested after the start report: say once that it runs (off always says so). */
    const bool late = s_reported && on && !g->was_live;
    take(g, on);
    g->live = on;
    if (on) g->was_live = true;
    g->decided = true;
    snprintf(g->reason, sizeof(g->reason), "%s", on ? "" : why);
    if (!changed) return;
    if (!on) {
        fprintf(stderr, "[mods] %s: off -- %s\n", g->name, g->reason);
        g->was_off = true;
    } else if (g->was_off) {
        fprintf(stderr, "[mods] %s: on (its checks hold again)\n", g->name);
    } else if (late) {
        fprintf(stderr, "[mods] %s: on (requested after the start)\n", g->name);
    }
    if (g->on_change) g->on_change(g->context, on, g->reason);
}

/* Nothing is decided during a batch (snes_mod_group_defer): its end does it. */
static void decide_all(void) {
    if (s_defer) return;
    char why[kReasonCap];
    /* Release first, so a group that goes off frees its operand values for
     * one that comes on in the same pass. */
    int verdicts[kMaxGroups];
    for (unsigned i = 0; i < s_group_count; ++i) {
        Group *g = &s_groups[i];
        verdicts[i] = -1;
        if (!g->used || !g->requested) continue;
        verdicts[i] = decide(g, why, sizeof(why));
        if (verdicts[i] != kOn) settle(g, verdicts[i], why);
    }
    for (unsigned i = 0; i < s_group_count; ++i) {
        Group *g = &s_groups[i];
        if (verdicts[i] != kOn) continue;
        int v = decide(g, why, sizeof(why));   /* operand claims may have moved */
        settle(g, v, why);
    }
}

static void on_module_select(const SnesProgramModule *module) {
    (void)module;
    decide_all();
}

/* ---- API ---------------------------------------------------------------- */

int snes_mod_group_request(const SnesModGroupDecl *decl) {
    if (!decl || !decl->name || !decl->name[0]) return -1;
    if (!s_listening) s_listening = snes_program_module_add_select_listener(on_module_select) != 0;
    int id = snes_mod_group_find(decl->name);
    bool was_live = false;
    if (id >= 0) {
        Group *old = &s_groups[id];
        was_live = old->was_live;
        take(old, false);
        if (old->live && old->on_change) old->on_change(old->context, false, "redefined");
        group_free(old);
    } else {
        for (unsigned i = 0; i < s_group_count; ++i)
            if (!s_groups[i].used) { id = (int)i; break; }
        if (id < 0) {
            if (s_group_count == kMaxGroups) {
                fprintf(stderr, "[mods] %s: off -- the feature group table is full (%u)\n",
                        decl->name, (unsigned)kMaxGroups);
                return -1;
            }
            id = (int)s_group_count++;
        }
    }
    Group *g = &s_groups[id];
    memset(g, 0, sizeof(*g));
    g->was_live = was_live;
    snprintf(g->name, sizeof(g->name), "%s", decl->name);
    g->hooks = dup_array(decl->hooks, decl->hook_count, sizeof(*g->hooks));
    g->operands = dup_array(decl->operands, decl->operand_count, sizeof(*g->operands));
    g->values = dup_array(decl->values, decl->operand_count, sizeof(*g->values));
    g->routines = dup_array(decl->routines, decl->routine_count, sizeof(*g->routines));
    g->data = dup_array(decl->data, decl->data_count, sizeof(*g->data));
    g->scratch = dup_array(decl->scratch, decl->scratch_count, sizeof(*g->scratch));
    g->state = dup_array(decl->state, decl->state_count, sizeof(*g->state));
    g->hook_reviewed = calloc(decl->hook_count ? decl->hook_count : 1, sizeof(*g->hook_reviewed));
    g->operand_reviewed = calloc(decl->operand_count ? decl->operand_count : 1, sizeof(*g->operand_reviewed));
    g->code = dup_array(decl->code, decl->code_count, sizeof(*g->code));
    if (decl->summary && decl->summary[0]) {
        size_t n = strlen(decl->summary) + 1;
        if ((g->summary = malloc(n)) != NULL) memcpy(g->summary, decl->summary, n);
    }
    if (decl->need_count && decl->needs) {
        if ((g->needs = calloc(decl->need_count, sizeof(*g->needs))) != NULL)
            for (unsigned i = 0; i < decl->need_count; ++i)
                snprintf(g->needs[i], sizeof(g->needs[i]), "%s",
                         decl->needs[i] ? decl->needs[i] : "");
    }
    if (!g->hook_reviewed || !g->operand_reviewed || (decl->hook_count && !g->hooks) || (decl->operand_count && (!g->operands || !g->values)) ||
        (decl->routine_count && !g->routines) || (decl->data_count && !g->data) ||
        (decl->scratch_count && !g->scratch) || (decl->state_count && !g->state) ||
        (decl->code_count && !g->code) || (decl->need_count && decl->needs && !g->needs)) {
        group_free(g);
        fprintf(stderr, "[mods] %s: off -- out of memory\n", decl->name);
        return -1;
    }
    g->hook_count = decl->hook_count;
    g->operand_count = decl->operand_count;
    g->routine_count = decl->routine_count;
    g->data_count = decl->data_count;
    g->scratch_count = decl->scratch_count;
    g->state_count = decl->state_count;
    g->code_count = decl->code_count;
    g->need_count = decl->needs ? decl->need_count : 0;
    for (unsigned i = 0; i < g->scratch_count; ++i) g->scratch[i] = norm(g->scratch[i]);
    for (unsigned i = 0; i < g->state_count; ++i) g->state[i] = norm(g->state[i]);
    g->on_change = decl->on_change;
    g->unwind_restored = decl->unwind_restored;
    g->context = decl->context;
    g->used = g->requested = true;
    char why[kReasonCap];
    if (s_defer) return id;   /* decided together when the batch ends */
    int verdict = decide(g, why, sizeof(why));
    settle(g, verdict, why);
    if (required_by_other(g->name, g)) decide_all();   /* its dependents follow it */
    return id;
}

void snes_mod_group_withdraw(int id) {
    if (id < 0 || (unsigned)id >= s_group_count || !s_groups[id].used) return;
    Group *g = &s_groups[id];
    g->requested = false;
    take(g, false);
    bool was = g->live;
    g->live = false;
    g->decided = false;
    g->reason[0] = 0;
    if (was && g->on_change) g->on_change(g->context, false, "withdrawn");
    if (required_by_other(g->name, g)) decide_all();   /* its dependents go off */
}

int snes_mod_group_find(const char *name) {
    if (!name) return -1;
    for (unsigned i = 0; i < s_group_count; ++i)
        if (s_groups[i].used && !strcmp(s_groups[i].name, name)) return (int)i;
    return -1;
}

bool snes_mod_group_live(int id) {
    return id >= 0 && (unsigned)id < s_group_count && s_groups[id].live;
}

const char *snes_mod_group_reason(int id) {
    if (id < 0 || (unsigned)id >= s_group_count || !s_groups[id].used) return NULL;
    return s_groups[id].reason;
}

unsigned snes_mod_group_count(void) { return s_group_count; }

bool snes_mod_group_info(unsigned index, SnesModGroupInfo *out) {
    if (index >= s_group_count || !s_groups[index].used || !out) return false;
    const Group *g = &s_groups[index];
    out->name = g->name;
    out->requested = g->requested;
    out->live = g->live;
    out->decided = g->decided;
    out->reason = g->reason;
    out->reviewed = g->reviewed;
    return true;
}

unsigned snes_mod_group_off_count(void) {
    unsigned n = 0;
    for (unsigned i = 0; i < s_group_count; ++i)
        if (s_groups[i].used && s_groups[i].requested && s_groups[i].decided && !s_groups[i].live) ++n;
    return n;
}

void snes_mod_group_report(FILE *out) {
    s_reported = true;
    unsigned off = snes_mod_group_off_count(), requested = 0, on = 0;
    for (unsigned i = 0; i < s_group_count; ++i) {
        const Group *g = &s_groups[i];
        if (!g->used || !g->requested) continue;
        ++requested;
        on += g->live;
    }
    fprintf(out, "[mods] feature groups: %u requested, %u on, %u off", requested, on, off);
    /* Neither: no machine to check them against (yet). */
    if (requested > on + off) fprintf(out, ", %u undecided", requested - on - off);
    fputc('\n', out);
    /* One line naming every group that is on, so a run log is a complete
     * on/off table. */
    bool first = true;
    for (unsigned i = 0; i < s_group_count; ++i) {
        const Group *g = &s_groups[i];
        if (!g->used || !g->requested || !g->live) continue;
        fprintf(out, "%s%s", first ? "[mods] on: " : "; ", g->name);
        if (g->reviewed)
            fprintf(out, " (%s%s%u reviewed difference%s)", g->summary ? g->summary : "",
                    g->summary ? "; " : "", g->reviewed, g->reviewed == 1 ? "" : "s");
        else if (g->summary) fprintf(out, " (%s)", g->summary);
        first = false;
    }
    if (!first) fputc('\n', out);
    for (unsigned i = 0; i < s_group_count; ++i) {
        const Group *g = &s_groups[i];
        if (g->used && g->requested && g->decided && !g->live)
            fprintf(out, "[mods] off: %s -- %s\n", g->name, g->reason);
    }
    /* An entry its live group did not need describes nothing any more: the
     * table and the group's declarations have drifted apart. */
    for (unsigned i = 0; i < s_reviewed_count; ++i) {
        const SnesModReviewed *e = &s_reviewed[i].entry;
        int id = snes_mod_group_find(e->group);
        if (id >= 0 && s_groups[id].requested && s_groups[id].live && !s_reviewed[i].used)
            fprintf(out, "[mods] reviewed difference $%06X+%u of %s is not needed (stale entry)\n",
                    (unsigned)e->pc24, (unsigned)e->length, e->group);
    }
}

bool snes_mod_group_reviewed_used(unsigned index) {
    return index < s_reviewed_count && s_reviewed[index].used;
}

void snes_mod_group_revalidate(unsigned *hooks_revoked, unsigned *hooks_restored,
                               unsigned *operands_revoked, unsigned *operands_restored) {
    unsigned hb = 0, ob = 0;
    unsigned h = snes_mod_hook_revalidate_counts(&hb);
    unsigned o = snes_mod_operand_revalidate_counts(&ob);
    decide_all();
    if (hooks_revoked) *hooks_revoked = h;
    if (hooks_restored) *hooks_restored = hb;
    if (operands_revoked) *operands_revoked = o;
    if (operands_restored) *operands_restored = ob;
}

void snes_mod_group_reset(void) {
    for (unsigned i = 0; i < s_group_count; ++i) {
        Group *g = &s_groups[i];
        if (!g->used) continue;
        take(g, false);
        if (g->live && g->on_change) g->on_change(g->context, false, "mod plan reset");
        group_free(g);
    }
    s_group_count = 0;
    s_reported = false;
}

void snes_mod_group_set_reference_loader(void (*load)(void), const uint8_t sha256[32]) {
    s_reference_loader = load;
    s_reference_named = load && sha256;
    if (s_reference_named) memcpy(s_reference_sha256, sha256, 32);
}

bool snes_mod_group_set_reference_image(const uint8_t *rom, size_t size) {
    free(s_reference);
    s_reference = NULL;
    s_reference_size = 0;
    if (!rom || !size) return true;
    if (size % 0x8000u == 0x200u) { rom += 0x200; size -= 0x200; }   /* copier header */
    s_reference = malloc(size);
    if (!s_reference) return false;
    memcpy(s_reference, rom, size);
    s_reference_size = size;
    return true;
}

bool snes_mod_group_set_reviewed(const uint8_t image_sha256[32],
                                 const SnesModReviewed *entries, unsigned count) {
    free(s_reviewed);
    s_reviewed = NULL;
    s_reviewed_count = 0;
    s_reviewed_stale_said = false;
    bool ok = true;
    if (entries && count && image_sha256) {
        for (unsigned i = 0; i < count && ok; ++i) {
            const SnesModReviewed *e = &entries[i];
            ok = e->group && e->group[0] && e->length && e->pc24 <= 0xFFFFFFu &&
                 e->kind >= SNES_MOD_REVIEWED_CODE && e->kind <= SNES_MOD_REVIEWED_ADDED &&
                 (e->kind != SNES_MOD_REVIEWED_GUARD || e->length <= 4);
            if (!ok) fprintf(stderr, "[mods] reviewed difference %u is malformed; none is accepted\n", i);
        }
        Reviewed *copy = ok ? calloc(count, sizeof(*copy)) : NULL;
        ok = copy != NULL;
        if (copy) {
            for (unsigned i = 0; i < count; ++i) copy[i].entry = entries[i];
            memcpy(s_reviewed_image, image_sha256, 32);
            s_reviewed = copy;
            s_reviewed_count = count;
        }
    }
    decide_all();
    return ok;
}

static int compare_ranges(const void *a, const void *b) {
    const SnesModRamRange *x = a, *y = b;
    if (x->first != y->first) return x->first < y->first ? -1 : 1;
    return x->last < y->last ? -1 : x->last > y->last;
}

/* Normalised, sorted, overlapping/adjacent ranges merged, in place; returns
 * the new count. Two manifests listing the same RAM in any order or split
 * agree. */
static unsigned canonical_ranges(SnesModRamRange *r, unsigned n) {
    if (!r || !n) return 0;
    for (unsigned i = 0; i < n; ++i) r[i] = norm(r[i]);
    qsort(r, n, sizeof(*r), compare_ranges);
    unsigned out = 0;
    for (unsigned i = 0; i < n; ++i) {
        if (out && (uint64_t)r[i].first <= (uint64_t)r[out - 1].last + 1) {
            if (r[i].last > r[out - 1].last) r[out - 1].last = r[i].last;
        } else {
            r[out++] = r[i];
        }
    }
    return out;
}

void snes_mod_group_set_content_ram(const char *label, bool claims_unused,
                                    const SnesModRamRange *free_ranges, unsigned free_count,
                                    const SnesModRamRange *claimed, unsigned claimed_count) {
    free(s_content_free); free(s_content_claimed);
    s_content_free = s_content_claimed = NULL;
    s_content_free_count = s_content_claimed_count = 0;
    s_content_active = label != NULL;
    s_content_claims_unused = label && claims_unused;
    snprintf(s_content_label, sizeof(s_content_label), "%s", label ? label : "");
    if (label && free_count && free_ranges) {
        s_content_free = dup_array(free_ranges, free_count, sizeof(*s_content_free));
        if (s_content_free) s_content_free_count = canonical_ranges(s_content_free, free_count);
    }
    if (label && claimed_count && claimed) {
        s_content_claimed = dup_array(claimed, claimed_count, sizeof(*s_content_claimed));
        if (s_content_claimed) s_content_claimed_count = canonical_ranges(s_content_claimed, claimed_count);
    }
    decide_all();
}

bool snes_mod_group_set_summary(int id, const char *summary) {
    if (id < 0 || (unsigned)id >= s_group_count || !s_groups[id].used) return false;
    Group *g = &s_groups[id];
    free(g->summary);
    g->summary = NULL;
    if (!summary || !summary[0]) return true;
    size_t n = strlen(summary) + 1;
    if (!(g->summary = malloc(n))) return false;
    memcpy(g->summary, summary, n);
    return true;
}

/* ---- batching and state restore ----------------------------------------- */

static void unwind_off(bool from_file) {
    for (unsigned i = 0; i < s_group_count; ++i) {
        Group *g = &s_groups[i];
        /* Undecided (between machines): there is no guest state to undo. A
         * withdrawn group is off for good, decided or not. */
        const bool off = g->used && !g->live && (!g->requested || g->decided);
        if (off && g->unwind_restored && (from_file || g->was_live)) g->unwind_restored(g->context);
    }
}

void snes_mod_group_defer(bool defer) {
    if (defer) { ++s_defer; return; }
    if (!s_defer || --s_defer) return;
    decide_all();
    if (s_restored) {
        s_restored = false;
        unwind_off(s_restored_from_file);
    }
}

void snes_mod_group_state_restored(bool from_file) {
    /* A restored machine carries the plugins' saved in-flight state. Groups
     * are decided by the loaded image, the plan and the content's RAM
     * claims, none of which a state restore changes, so the verdicts stand;
     * re-decide anyway (cheap; the image may have been edited since the save;
     * decide_all calls on_change only on a change). Then unwind a group that
     * is off now -- refused or withdrawn -- and may have state in the
     * snapshot: one that was on earlier in this session, also under an
     * earlier definition (rewind, rollback and run-ahead restore this
     * session's snapshots, so a group never on has none in them), or any off
     * group for a state read from a file, which another session may have
     * saved while it was on. */
    if (s_defer) {   /* the batch may still turn it on */
        s_restored_from_file = from_file || (s_restored && s_restored_from_file);
        s_restored = true;
        return;
    }
    decide_all();
    unwind_off(from_file);
}
