#ifndef SNESRECOMP_MOD_GROUP_H
#define SNESRECOMP_MOD_GROUP_H

/*
 * Feature groups: the unit in which a mod feature is on or off.
 *
 * A feature acts through several hooks (mod_hook.h) and operand values
 * (mod_operand.h) and may also assume or mirror original-game code, read
 * original-game ROM tables directly and write guest RAM. A group declares all
 * of that, and the engine decides objectively, for the loaded image, whether
 * the feature can run:
 *
 *   sites    every hook and operand site is live (expected bytes hold, the
 *            declaring program module is active, no other group or owner
 *            wants a different value at an operand site);
 *   code     every routine the feature assumes or mirrors -- each declared
 *            routine plus every certified routine covering each of its
 *            sites -- has its OWN bytes unchanged by the source certificate
 *            (program_sources.h snes_program_sources_code_state; a change in
 *            a callee does not count unless the callee is declared). A site
 *            no certified routine covers needs a declared original-code range
 *            around it (compared byte for byte with the verified original),
 *            otherwise the group is off as a declaration defect;
 *   data     every ROM range the feature reads at a fixed address holds the
 *            verified original's bytes (snes_mod_group_set_reference_image).
 *            Data reached through pointers the guarded code follows needs no
 *            declaration;
 *   review   a title that plays other content than the original may declare,
 *            for that exact image, which differences each group was reviewed
 *            against (snes_mod_group_set_reviewed). A site, routine or range
 *            above that differs still passes when every differing byte is in
 *            such a difference and holds its reviewed bytes; anything else
 *            turns off the group it concerns and no other;
 *   RAM      no RAM the feature writes is claimed by the loaded content
 *            (snes_mod_group_set_content_ram);
 *   needs    every group it declares it cannot run without (decl.needs) is requested
 *            and passes its own checks (transitively).
 *
 * A group is live only while ALL of that holds; then every site of it is live
 * together, otherwise none is. Image edits (snes_mod_group_revalidate, run by
 * the desktop host's image-edit observer before guest code resumes) and
 * program-module changes re-decide every requested group atomically: a group
 * whose checks hold again comes back by itself, one that stops holding goes
 * off as a whole and its on_change callback unwinds any in-flight state.
 * These checks validate the operation; they never refuse a feature for
 * writing the in-memory image or guest RAM (owner rule 2026-11-24).
 *
 * Each transition prints one line ("[mods] <name>: off -- <reason>" /
 * "[mods] <name>: on"). snes_mod_group_info gives the state to UIs. The
 * player's saved settings are never touched: a group that is off stays
 * requested.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

/* A range of guest WRAM, inclusive, as bus addresses $7E:0000-$7F:FFFF.
 * $00-$3F/$80-$BF:0000-1FFF mirrors may be given; they mean $7E:0000-1FFF. */
typedef struct SnesModRamRange { uint32_t first, last; } SnesModRamRange;
/* ROM data the feature reads at a fixed address: `length` bytes from pc24
 * (contiguous in the cartridge image). */
typedef struct SnesModDataRange { uint32_t pc24, length; } SnesModDataRange;

typedef void (*SnesModGroupChange)(void *context, bool live, const char *reason);
typedef void (*SnesModGroupUnwind)(void *context);

typedef struct SnesModGroupDecl {
    const char *name;
    const uint32_t *hooks; unsigned hook_count;
    const uint32_t *operands; const uint16_t *values; unsigned operand_count;
    /* Entry PCs of original routines the feature assumes or mirrors beyond
     * the routines containing its sites (those are checked automatically). */
    const uint32_t *routines; unsigned routine_count;
    const SnesModDataRange *data; unsigned data_count;
    /* WRAM the original game never uses that the feature writes. Content
     * that is not the original claims all of it unless its manifest frees it. */
    const SnesModRamRange *scratch; unsigned scratch_count;
    /* Original-game WRAM the feature writes. Content claims it only when its
     * manifest says so. */
    const SnesModRamRange *state; unsigned state_count;
    /* Every transition, including the first decision, and nothing else (a
     * restore that leaves the verdict alone calls nothing); may be NULL. Runs
     * after the group's sites changed, before guest code resumes. */
    SnesModGroupChange on_change;
    void *context;
    /* Original code the feature relies on where no certified routine covers
     * a site (e.g. an interpreter-only routine around a hook): compared with
     * the verified original like data. */
    const SnesModDataRange *code; unsigned code_count;
    /* Short description of the configuration, shown with the group when it is
     * on (run report); may be NULL. Copied. */
    const char *summary;
    /* Groups (by name) this one cannot run without: it is on only while each
     * of them is requested and its own checks hold, transitively. Mutual
     * requirements are allowed (the groups go on and off together). Copied. */
    const char *const *needs; unsigned need_count;
    /* For a feature whose in-flight state is part of a snapshot; may be NULL.
     * A restore that may have brought such state back while the group is off
     * (snes_mod_group_state_restored) calls it to undo that state before
     * guest code resumes. Not a transition: on_change is not called. */
    SnesModGroupUnwind unwind_restored;
} SnesModGroupDecl;

/* Define (or redefine, by name) a group and request it. The declaration's
 * arrays are copied. Returns the group id (>= 0), or -1 when the table is
 * full or allocation failed (said on stderr). The group is decided at once
 * when the machine and its source selection exist, otherwise at the next
 * snes_mod_group_revalidate. */
int snes_mod_group_request(const SnesModGroupDecl *decl);
/* Withdraw the request: the group's sites are released (on_change(false)). */
void snes_mod_group_withdraw(int id);
int snes_mod_group_find(const char *name);
/* Fast: is group `id` live right now? */
bool snes_mod_group_live(int id);
/* Why it is off, "" when live, NULL for a bad id. */
const char *snes_mod_group_reason(int id);

typedef struct SnesModGroupInfo {
    const char *name;
    bool requested, live, decided;
    const char *reason;   /* "" when live or undecided */
    unsigned reviewed;    /* reviewed differences its last decision relied on */
} SnesModGroupInfo;
unsigned snes_mod_group_count(void);
bool snes_mod_group_info(unsigned index, SnesModGroupInfo *out);
/* Requested groups that are off, for run reports. */
unsigned snes_mod_group_off_count(void);
void snes_mod_group_report(FILE *out);
/* Re-decide every requested group against the loaded image, the active
 * module and the content's RAM claims. Runs the hook and operand
 * revalidation first, so a caller needs only this one call after an image
 * edit. *revoked / *restored (may be NULL) get the site transition counts. */
void snes_mod_group_revalidate(unsigned *hooks_revoked, unsigned *hooks_restored,
                               unsigned *operands_revoked, unsigned *operands_restored);

/* Forget every group (activation reset). Live groups get on_change(false). */
void snes_mod_group_reset(void);

/* The verified original image (copier header removed) that fixed-address
 * data ranges are compared against. The host registers the identity-checked
 * ROM before any content is built from it. Copied. NULL clears it. */
bool snes_mod_group_set_reference_image(const uint8_t *rom, size_t size);

/* Where that image comes from, registered instead of a copy at boot, with the
 * original's SHA-256. While the loaded image has that digest (which
 * program_sources.c computes for its own certificate) it IS the original, so
 * there is nothing to compare and nothing is loaded. The first check on an
 * image that differs runs `load` once; it is expected to call
 * snes_mod_group_set_reference_image. NULL clears it. */
void snes_mod_group_set_reference_loader(void (*load)(void), const uint8_t sha256[32]);

/* Reviewed differences: bytes of one exact image that differ from the
 * original where a named group depends on the original's, and that the title
 * has reviewed for that group. This is how a title built from other content
 * offers a feature written for the original. */
typedef enum SnesModReviewedKind {
    /* Original code: certified bytes of a routine the group declares or that
     * contains one of its sites, or a declared original-code range. */
    SNES_MOD_REVIEWED_CODE = 1,
    /* ROM data the group reads at a fixed address. */
    SNES_MOD_REVIEWED_DATA,
    /* The expected bytes of one hook or operand site: pc24/length are the
     * guard's own (the hooked instruction, a declared redirect target, or the
     * instruction whose immediate is replaced, which must keep its opcode).
     * The changed instruction needs a CODE entry too, for the routine it
     * belongs to. */
    SNES_MOD_REVIEWED_GUARD,
    /* Bytes the original does not use for this: code or tables the content
     * added, run by a difference reviewed above. The original says nothing
     * about them, so the entry is a requirement: the group is on only while
     * they are as reviewed. */
    SNES_MOD_REVIEWED_ADDED,
} SnesModReviewedKind;
typedef struct SnesModReviewed {
    const char *group;               /* SnesModGroupDecl.name */
    SnesModReviewedKind kind;
    uint32_t pc24, length;           /* contiguous in the cartridge image */
    uint8_t sha256[32];              /* of those `length` reviewed bytes */
    const char *note;                /* what was reviewed, for reports; may be NULL */
} SnesModReviewed;
/* Declare them for the image with SHA-256 `image_sha256`. Call before the
 * machine loads that image (the host's prepare_rom step) and before any group
 * is requested; NULL/0 clears them. Copied except for the strings, which must
 * stay valid. Rules:
 *   - the image the machine loaded, before any mod edited it, must be exactly
 *     `image_sha256`: on another image nothing is accepted (said once);
 *   - each entry holds only while the loaded image has its reviewed bytes, so
 *     a mod editing one byte of it turns off the groups relying on that entry,
 *     and only those, until the byte is back;
 *   - an entry counts for its own group and its own kind of check only;
 *   - nothing is accepted where a check fails for another reason than bytes
 *     (image size, mapping, vectors, an unmapped address, RAM claims).
 * It never refuses a feature or a mod by itself. Returns false when it cannot
 * be stored or an entry is malformed; nothing is accepted then. */
bool snes_mod_group_set_reviewed(const uint8_t image_sha256[32],
                                 const SnesModReviewed *entries, unsigned count);
/* Is entry `index` of that table relied on by its group's last decision? For
 * tests and reports: snes_mod_group_report names the entries no decided group
 * uses. */
bool snes_mod_group_reviewed_used(unsigned index);

/* The loaded content's RAM claims. `label` names the content for reasons;
 * NULL means the original game (claims nothing). claims_unused: the content
 * may use all RAM the original never uses, except `free_ranges` (its
 * manifest's declared free RAM). `claimed`: original-game RAM the content
 * says it repurposes. Arrays are copied and canonicalised (normalised to
 * $7E/$7F, sorted, overlapping or adjacent ranges merged), so the order and
 * splitting of a manifest's lines do not change the verdicts. Re-decides
 * every group (at the end of a running batch). */
void snes_mod_group_set_content_ram(const char *label, bool claims_unused,
                                    const SnesModRamRange *free_ranges, unsigned free_count,
                                    const SnesModRamRange *claimed, unsigned claimed_count);

/* Replace a group's summary (decl.summary): a few words on its
 * configuration, shown with it in the run report while it is on. Copied;
 * NULL or "" clears it. */
bool snes_mod_group_set_summary(int id, const char *summary);

/* Batch requests (nestable): while deferred, requested groups stay
 * undecided (as before a machine exists) and are decided together when the
 * outermost batch ends -- not before, whatever re-decides meanwhile (a
 * program selection, an image edit, the content's RAM claims) -- so a plan's verdicts and transition lines do not
 * depend on the order its groups were requested in (a requirement on a group
 * requested later in the same plan). mod_runtime defers around activation. */
void snes_mod_group_defer(bool defer);

/* After any state restore (savestate, rewind, rollback, replay). Verdicts do
 * not depend on guest state, so they stand (re-decided anyway) and on_change
 * runs only for a group whose verdict really changed. A group that is off,
 * refused or withdrawn, has its unwind_restored called, so in-flight plugin state the snapshot restored
 * is undone before guest code resumes, when the snapshot can hold such state:
 * `from_file` (a state read from a file, possibly saved by another session),
 * or the group was on earlier in this session, also under an earlier
 * definition of its name. A group never on this session gets no call from
 * in-session restores (run-ahead restores every frame). A withdrawn group's
 * callback and context therefore stay in use until the plan is reset. */
void snes_mod_group_state_restored(bool from_file);

#ifdef __cplusplus
}
#endif

#endif /* SNESRECOMP_MOD_GROUP_H */
