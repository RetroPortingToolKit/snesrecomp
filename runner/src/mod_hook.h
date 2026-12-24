#ifndef SNESRECOMP_MOD_HOOK_H
#define SNESRECOMP_MOD_HOOK_H

/*
 * Mutating, runtime-armable guest-PC hooks (cfg `mod_hook`). Contract and
 * placement: docs/MOD_HOOK.md.
 *
 * A port declares `mod_hook <pc16> <Fn>` (and any `mod_hook_target
 * <pc16> <target16>`) in a bank cfg and provides
 *
 *     uint32 Fn(CpuState *cpu, uint32 pc24);
 *
 * The generator emits a per-program table (mod_hooks_v2.c) that registers
 * itself here before main(). Every hook starts disarmed. While armed, Fn runs
 * immediately before the instruction at the hooked PC executes, whether a
 * compiled body or the interpreter executes it. Fn may change A, X, Y, D, DB,
 * the N/V/Z/C/I/D flag mirrors (`cpu->_flag_*`) and guest memory. It must not
 * change M, X, E, S or PB. It returns 0 to continue at the hooked instruction
 * or a declared `mod_hook_target` PC (any bank that aliases the hook's bank)
 * to continue there instead.
 *
 * Checks (SNESRECOMP_MOD_HOOK_STRICT, default on unless NDEBUG): a changed
 * M/X/E/S/PB or an undeclared return aborts with a message naming the hook.
 * Without strict checks, M/X/E/S/PB are restored, an undeclared return is
 * treated as 0, and each kind of violation is logged once per hook.
 */

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

#include "cpu_state.h"

#ifdef __cplusplus
extern "C" {
#endif

#ifndef SNESRECOMP_MOD_HOOK_STRICT
#ifdef NDEBUG
#define SNESRECOMP_MOD_HOOK_STRICT 0
#else
#define SNESRECOMP_MOD_HOOK_STRICT 1
#endif
#endif

typedef uint32 (*SnesModHookFn)(CpuState *cpu, uint32 pc24);

enum { SNES_MOD_HOOK_MAX_ALIASES = 4 };

/* Expected cartridge bytes of one instruction a hook depends on: the hooked
 * instruction itself or a redirect target. `length` covers the bytes that
 * belong to the instruction under every M/X width (program_emit.py
 * guarded_instruction_bytes). */
typedef struct SnesModHookGuard {
    uint32 pc24;
    uint8 length;
    uint8 bytes[4];
} SnesModHookGuard;

/* One generated table row. */
typedef struct SnesModHookDecl {
    SnesModHookFn fn;
    const char *name;
    /* Every execution PC that aliases the hooked ROM byte, declaring bank
     * first (LoROM $00/$80; HiROM $00/$40/$80/$C0 views). */
    uint32 pcs[SNES_MOD_HOOK_MAX_ALIASES];
    unsigned pc_count;
    /* Declared redirect targets, 16-bit PCs in the hook's bank. */
    const uint16 *targets;
    unsigned target_count;
    unsigned slot;
    /* Expected-byte guards (beads-8wg.2.291): the bytes the generator saw at
     * the site and every target. Arming refuses, and a later image edit
     * disarms, when the loaded cartridge (g_snes->cart, read through
     * cart_getRomPtr) holds different bytes. This validates the hook's target
     * identity; it never refuses a mod for writing the in-memory cartridge or
     * guest RAM. Zero guards = a table generated before guards existed. */
    const SnesModHookGuard *guards;
    unsigned guard_count;
} SnesModHookDecl;

/* Called by the generated constructor; `armed` has `count` bytes owned by the
 * generated tree. `symbol_prefix` names the program module the table belongs
 * to ("" = the unprefixed/stock module): only the ACTIVE module's
 * declarations can go live. Returns false (and says so on stderr) when the
 * registry is full. register_program is the older unprefixed form. */
bool snes_mod_hook_register_module(const char *symbol_prefix,
                                   const SnesModHookDecl *table,
                                   unsigned count, uint8 *armed);
bool snes_mod_hook_register_program(const SnesModHookDecl *table,
                                    unsigned count, uint8 *armed);

/* Record the owner's intent to arm (or disarm) every hook declared at pc24 or
 * at a PC that aliases it, in every registered program. Returns false ONLY
 * when no program declares a hook there (a build defect for the caller).
 * Whether the hook actually went live is a separate question:
 * snes_mod_hook_state(). An intended hook is live while its module is the
 * active one and its expected bytes hold in the loaded cartridge; it goes
 * live again by itself when they hold again (snes_mod_hook_revalidate).
 * Going live installs the interpreter pre-opcode hook at every alias; going
 * off removes exactly that registration (other owners' hooks are untouched). */
bool snes_mod_hook_arm(uint32 pc24, bool armed);

typedef enum SnesModHookState {
    SNES_MOD_HOOK_UNDECLARED = 0,     /* no program declares a hook here */
    SNES_MOD_HOOK_OFF,                /* declared, not requested */
    SNES_MOD_HOOK_LIVE,               /* requested and firing */
    SNES_MOD_HOOK_REFUSED,            /* requested; guard bytes differ */
    SNES_MOD_HOOK_INACTIVE_PROGRAM,   /* declared only by a module not running */
} SnesModHookState;
/* State of the hook at pc24 (any alias); the active module's declaration
 * wins. *reason (may be NULL) gets the refusal / inactive reason or NULL. */
SnesModHookState snes_mod_hook_state(uint32 pc24, const char **reason);
/* Why the hook at pc24 (any alias) is refused or revoked, or NULL. */
const char *snes_mod_hook_refusal(uint32 pc24);

/* Feature groups (mod_group.h) own their hooks through holds, separately from
 * a direct owner's snes_mod_hook_arm: the hook is intended while either asks
 * for it. hold=true adds one hold, false releases one. Returns false only for
 * an undeclared PC. The group layer decides when to hold, so a hook it does
 * not hold never comes back by itself after an image edit. */
bool snes_mod_hook_hold(uint32 pc24, bool hold);
/* Would the hook at pc24 be live if requested now (active module, guards
 * hold in the loaded cartridge)? LIVE when yes; REFUSED / INACTIVE_PROGRAM /
 * UNDECLARED with the reason in `reason` otherwise. Changes nothing. */
SnesModHookState snes_mod_hook_probe(uint32 pc24, char *reason, size_t cap);

/* Guards for a caller that has reviewed other bytes for them. `accept` is
 * asked, by the probe only, about each guard whose bytes in the loaded
 * cartridge differ from the generated ones (`live`: those bytes); a guard it
 * takes counts as holding. *accepted (may be NULL) gets how many it took.
 * hold_reviewed adds or releases a hold like snes_mod_hook_hold; taking one
 * also records the guard bytes loaded right now, which its caller has just
 * probed, as the only other bytes the hook may be live on, for as long as a
 * reviewed hold remains. Plain holds and direct arms keep to the generated
 * bytes: on other bytes they never make a hook live by themselves. */
typedef bool (*SnesModHookGuardAccept)(void *context, const SnesModHookGuard *guard, const uint8 *live);
SnesModHookState snes_mod_hook_probe_reviewed(uint32 pc24, SnesModHookGuardAccept accept, void *context,
                                              unsigned *accepted, char *reason, size_t cap);
bool snes_mod_hook_hold_reviewed(uint32 pc24, bool hold);

/* Told when an image edit or module change (snes_mod_hook_revalidate*) makes
 * an INTENDED hook live again (live=true, reason "") or stops it. An owner's
 * own arm call is not reported here: it reads snes_mod_hook_state. */
typedef void (*SnesModHookObserver)(const SnesModHookDecl *decl, bool live,
                                    const char *reason);
bool snes_mod_hook_add_observer(SnesModHookObserver observer);

/* Re-check every intended hook against the active module and the loaded
 * cartridge after an image edit or module change: hooks whose bytes changed
 * stop, hooks whose bytes came back resume. Returns how many stopped;
 * *restored (may be NULL) gets how many resumed. Cost: one byte comparison
 * per guarded byte of each intended hook; never on the hook path. */
unsigned snes_mod_hook_revalidate_counts(unsigned *restored);
unsigned snes_mod_hook_revalidate(void);
/* Total refusals recorded; snes_mod_hook_report prints them (run report). */
unsigned snes_mod_hook_refusal_count(void);
void snes_mod_hook_report(FILE *out);
void snes_mod_hook_disarm_all(void);
bool snes_mod_hook_is_armed(uint32 pc24);

/* Number of hooks declared by all registered programs, and the i-th one. */
unsigned snes_mod_hook_count(void);
const SnesModHookDecl *snes_mod_hook_at(unsigned index);

/* Run one hook: call it, enforce the contract, and return 0 or the redirect
 * target normalised to pc24's bank. Called by generated code (through the
 * per-program `snes_mod_hook_dispatch`) and by the interpreter wrapper. */
uint32 snes_mod_hook_invoke(CpuState *cpu, const SnesModHookDecl *decl,
                            uint32 pc24);

#ifdef __cplusplus
}
#endif

#endif /* SNESRECOMP_MOD_HOOK_H */
