"""Feature groups (runner/src/mod_group.c): one atomic on/off decision per mod
feature from its hook and operand sites, the original routines it assumes,
the ROM data it reads at fixed addresses and the RAM it writes.

Runs the REAL mod_group.c, mod_hook.c, mod_operand.c, program_sources.c
(source certificate + guarded image edits), program_module.c and cart.c with
generator-emitted hook/operand tables. Covers:

  * all-or-nothing: one member's bytes change -> every site of the group stops
    at once, the off callback unwinds in-flight state, and the engine's own
    per-hook revalidation never brings one member back alone;
  * shared hooks stay live for the group that still holds them;
  * routine (certificate), data (reference image) and RAM (content claims)
    checks, each turning the group off with its reason and back on when the
    condition holds again;
  * operand value conflicts between groups;
  * no decision (and no callback) before a machine exists.

Validation of operations only: nothing here refuses a group for writing the
image or guest RAM (owner rule 2026-11-24).
"""
import os
import pathlib
import re
import subprocess
import sys

import pytest

from _helpers import make_lorom_bank0
from v2.program_emit import (ModHookDecl, _mod_hook_guards, emit_mod_hook_table,
                             emit_mod_operand_table, guarded_instruction_bytes)

REPO = pathlib.Path(__file__).resolve().parents[2]

_MAIN = r'''
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "mod_group.h"
#include "mod_hook.h"
#include "mod_operand.h"
#include "program_module.h"
#include "program_sources.h"
#include "sha256.h"
#include "rnet_sha256.h"
#include "snes/snes.h"
#include "snes/sdd1.h"
#include "snes/sa1.h"

Snes *g_snes;
int g_recomp_stack_top;
int cpu_entry_frame(int slot,uint16_t *s,uint8_t *hrv,int *tail) {(void)slot;(void)s;(void)hrv;(void)tail;return 0;}
void cpu_select_program(const DispatchEntry *d,unsigned n,const RamRoutineGuard *g,unsigned gn) {(void)d;(void)n;(void)g;(void)gn;}
void cpu_select_program_resumes(const AotResumeEntry *r,unsigned n) {(void)r;(void)n;}
void sha256_compute(const uint8_t *p,size_t n,uint8_t out[32]) { rnet_sha256_compute(p,n,out); }
uint32_t sdd1_mmc_offset(Sdd1 *s, uint32_t a) { (void)s;(void)a;return UINT32_MAX; }
uint32_t sdd1_lorom_window_offset(Sdd1 *s, uint8_t b, uint16_t a) { (void)s;(void)b;(void)a;return UINT32_MAX; }
uint8_t *sa1_cpu_memory_ptr(Sa1 *s, uint8_t b, uint16_t a) { (void)s;(void)b;(void)a;return NULL; }
typedef void (*InterpPreOpcodeHook)(CpuState *cpu, uint32_t pc24);
bool interp_bridge_add_pre_opcode_hook(uint32_t pc24, InterpPreOpcodeHook h) { (void)pc24;(void)h;return true; }
bool interp_bridge_remove_pre_opcode_hook(uint32_t pc24, InterpPreOpcodeHook h) { (void)pc24;(void)h;return true; }
void interp_bridge_pre_opcode_redirect(uint32_t pc24) { (void)pc24; }
void interp_bridge_select_idle_loops(const IdleLoopTable *table) { (void)table; }
void interp816_set_operand_override(bool (*fn)(uint32 pc24, uint16 *value)) { (void)fn; }
uint32 HookA(CpuState *cpu, uint32 pc24) { (void)cpu;(void)pc24;return 0; }
uint32 HookB(CpuState *cpu, uint32 pc24) { (void)cpu;(void)pc24;return 0; }
uint32 HookL(CpuState *cpu, uint32 pc24) { (void)cpu;(void)pc24;return 0; }
uint32 HookU(CpuState *cpu, uint32 pc24) { (void)cpu;(void)pc24;return 0; }
uint32 HookW(CpuState *cpu, uint32 pc24) { (void)cpu;(void)pc24;return 0; }

static uint8 image[0x8000];
static const uint8 *k_rom;

/* A hand-built source certificate: four routines and one caller, plus
 * generator-shaped entries (source_graph.py merged_ranges): RoutineL's whole
 * compiled footprint is ONE 40-byte range and its hook sits 32 bytes in;
 * RoutineM is its callee; RoutineW is a whole-image (uncertified) node.
 * Nothing covers $8A00-$8A1F (an interpreter-only routine). */
static SnesSourceSpan k_spans[] = {
  { 0x100, 0x10, 0x10, {0} },   /* RoutineA: contains hook A ($8104) */
  { 0x200, 0x10, 0x10, {0} },   /* RoutineB: hook B ($8200) + target $8208 */
  { 0x300, 0x08, 0x08, {0} },   /* RoutineC: operand site ($8300) */
  { 0x500, 0x10, 0x10, {0} },   /* RoutineX: assumed by a group */
  { 0x600, 0x04, 0x04, {0} },   /* Caller: calls RoutineX */
  { 0x800, 0x30, 0x30, {0} },   /* RoutineL */
  { 0x900, 0x08, 0x08, {0} },   /* RoutineM (called by RoutineL) */
  { 0xB00, 0x10, 0x10, {0} },   /* RoutineW (whole-image node) */
};
static const uint32_t k_node_spans[] = { 0, 1, 2, 3, 4, 5, 6, 7 };
static const uint32_t k_deps[] = { 3, 6 };
static const SnesSourceInstruction k_instr[] = {
  { 0x104, 2 }, { 0x200, 2 }, { 0x208, 1 }, { 0x300, 3 }, { 0x500, 1 }, { 0x600, 4 },
  { 0x800, 0x28 }, { 0x900, 4 }, { 0xB00, 0x10 },
};
static RecompReturn Body(CpuState *c) { (void)c; return 0; }
static const SnesSourceNode k_nodes[] = {
  { 0x808100u, 0, 1, 0, 0, 0, 0, 0, 1, UINT32_MAX, 0, SNES_SOURCE_COMPILED, "RoutineA", NULL, Body },
  { 0x808200u, 1, 1, 0, 0, 0, 0, 1, 2, UINT32_MAX, 0, SNES_SOURCE_COMPILED, "RoutineB", NULL, Body },
  { 0x808300u, 2, 1, 0, 0, 0, 0, 3, 1, UINT32_MAX, 0, SNES_SOURCE_COMPILED, "RoutineC", NULL, Body },
  { 0x808500u, 3, 1, 0, 0, 0, 0, 4, 1, UINT32_MAX, 0, SNES_SOURCE_COMPILED, "RoutineX", NULL, Body },
  { 0x808600u, 4, 1, 0, 0, 0, 1, 5, 1, UINT32_MAX, 0, SNES_SOURCE_COMPILED, "Caller", NULL, Body },
  { 0x808800u, 5, 1, 0, 0, 1, 1, 6, 1, UINT32_MAX, 0, SNES_SOURCE_COMPILED, "RoutineL", NULL, Body },
  { 0x808900u, 6, 1, 0, 0, 0, 0, 7, 1, UINT32_MAX, 0, SNES_SOURCE_COMPILED, "RoutineM", NULL, Body },
  { 0x808B00u, 7, 1, 0, 0, 0, 0, 8, 1, UINT32_MAX, 0, SNES_SOURCE_COMPILED | SNES_SOURCE_WHOLE_IMAGE,
    "RoutineW", "uncertified body", Body },
};
static SnesProgramFacts k_facts = { 0, 0x8000, {0} };
static const SnesProgramModule k_main = { .id = "main", .symbol_prefix = "" };
static SnesProgramSources k_sources = {
  &k_main, k_nodes, 8, k_spans, 8, k_node_spans, NULL, k_deps, k_instr, &k_facts, 0x8000, {0}, {0} };

static void revalidate(const char *entry) { (void)entry; snes_mod_group_revalidate(NULL, NULL, NULL, NULL); }
static void poke(uint32 offset, uint8 value) {
  SnesImageEdit edit;
  assert(snes_image_edit_begin(&edit, image, sizeof image, "test edit"));
  edit.data[offset] = value;
  assert(snes_image_edit_commit(&edit));
}
static void restore(uint32 offset) { poke(offset, k_rom[offset]); }

/* A feature with in-flight state (like a direct-missile swap between a begin
 * and an end hook): the off callback must unwind it, and at that moment
 * neither hook may still be live. */
typedef struct Feature { bool live; int ons, offs; int inflight, unwinds; char reason[256]; } Feature;
static Feature f1, f2, f3, f4, f5, f6, f7, fl, fm, fu, fc, fw;
static Feature fb, ft, fh, fa, fz, fx, f0;
static void changed(void *ctx, bool live, const char *reason) {
  Feature *f = ctx;
  f->live = live;
  if (live) { f->ons++; assert(reason && !reason[0]); }
  else {
    f->offs++;
    assert(reason && reason[0]);
    snprintf(f->reason, sizeof f->reason, "%s", reason);
    if (f == &f1) {
      /* Atomic: both of f1's hooks are already off when it hears it. */
      assert(!snes_mod_hook_is_armed(0x008200));
      f->inflight = 0;     /* unwind */
    }
  }
}

static void unwind(void *ctx) { Feature *f = ctx; f->unwinds++; f->inflight = 0; }

static int reference_loads;
static void load_reference(void) {
  ++reference_loads;
  assert(snes_mod_group_set_reference_image(ROM, sizeof image));
}

int main(void) {
  memcpy(image, ROM, sizeof image);
  k_rom = ROM;
  for (unsigned i = 0; i < 8; ++i)
    sha256_compute(image + k_spans[i].offset, k_spans[i].length, k_spans[i].sha256);
  sha256_compute(image, sizeof image, k_sources.image_sha256);
  static const unsigned rel[] = {0x1c, 0x0a, 0x0e, 0x1a, 0x1e};
  for (unsigned i = 0; i < 5; ++i) {
    unsigned pc = image[0x7fe0 + rel[i]] | image[0x7fe0 + rel[i] + 1] << 8;
    k_facts.vectors[i] = (uint16_t)(pc == 0xffff ? 0 : pc);
  }
  assert(snes_program_sources_register(&k_sources));
  Cart cart = {0}; cart.type = CART_LOROM; cart.rom = image; cart.romSize = sizeof image;
  cart.romImageSize = sizeof image;
  Snes machine = {0}; machine.cart = &cart;
  /* The original is registered through a loader. While the loaded image is
   * the original by digest, no check needs its bytes: they are never read,
   * hashed or copied, however many groups declare data (f0, below). The
   * first check on an edited image loads them, once. */
  snes_mod_group_set_reference_loader(load_reference, k_sources.image_sha256);
  assert(reference_loads == 0);

  static const uint32_t hooks1[] = { 0x008104, 0x008200 };
  static const uint32_t hooks2[] = { 0x808104 };
  static const uint32_t ops[] = { 0x008300 };
  static const uint16_t v5[] = { 5 }, v6[] = { 6 };
  static const uint32_t routines[] = { 0x008600 };
  static const SnesModDataRange data[] = { { 0x008700, 8 } };
  static const SnesModRamRange scratch[] = { { 0x0B28, 0x0B29 } };
  static const SnesModRamRange state[] = { { 0x7E09D2, 0x7E09D3 } };

  /* No machine yet: requested, undecided, no callback. */
  SnesModGroupDecl d1 = { "begin-end", hooks1, 2, NULL, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0, changed, &f1 };
  int g1 = snes_mod_group_request(&d1);
  assert(g1 >= 0 && !snes_mod_group_live(g1) && !f1.ons && !f1.offs);
  SnesModGroupInfo info;
  assert(snes_mod_group_info((unsigned)g1, &info) && info.requested && !info.decided);

  g_snes = &machine;
  /* Machine exists but no program selected yet: still pending. */
  revalidate("machine");
  assert(!snes_mod_group_live(g1) && !f1.ons && !f1.offs);
  assert(snes_image_edit_add_observer(revalidate));
  assert(snes_program_sources_apply(&k_main, image, sizeof image, "apply"));
  revalidate("activated");
  assert(snes_mod_group_live(g1) && f1.ons == 1 && f1.live);
  assert(snes_mod_hook_is_armed(0x008104) && snes_mod_hook_is_armed(0x008200));

  SnesModGroupDecl d2 = { "shares-a", hooks2, 1, NULL, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0, changed, &f2 };
  int g2 = snes_mod_group_request(&d2);
  assert(snes_mod_group_live(g2) && f2.ons == 1);

  /* Data, declared code and an uncertified-by-digest check at boot: all on,
   * the original's bytes still not loaded. */
  {
    static const uint32_t hooks_0[] = { 0x008A10 };
    static const SnesModDataRange code_0[] = { { 0x008A00, 0x20 } };
    SnesModGroupDecl d0 = { "boot-data", hooks_0, 1, NULL, NULL, 0, NULL, 0, data, 1, NULL, 0, NULL, 0,
                            changed, &f0, code_0, 1 };
    int g0 = snes_mod_group_request(&d0);
    assert(snes_mod_group_live(g0) && reference_loads == 0);
    revalidate("again");
    assert(snes_mod_group_live(g0) && reference_loads == 0);
    poke(0x7000, (uint8)~k_rom[0x7000]);     /* unrelated: compared now, against the original */
    assert(snes_mod_group_live(g0) && f0.offs == 0 && reference_loads == 1);
    restore(0x7000);
    snes_mod_group_withdraw(g0);
  }

  /* In flight between begin and end; then the END hook's bytes change. */
  f1.inflight = 1;
  poke(0x0200, 0xEA);
  assert(!snes_mod_group_live(g1) && f1.offs == 1 && !f1.inflight);
  assert(strstr(f1.reason, "hook $008200"));
  /* The other member is off too, although its own bytes hold ... */
  /* ... except that the shared hook stays live for the group still holding it. */
  assert(snes_mod_hook_is_armed(0x008104) && snes_mod_group_live(g2) && f2.offs == 0);
  snes_mod_group_withdraw(g2);
  assert(!snes_mod_hook_is_armed(0x008104) && f2.offs == 1);
  /* The engine's per-site revalidation never revives one member alone:
   * break and restore hook A's bytes while B is still broken. */
  poke(0x0105, 0x07); restore(0x0105);
  assert(!snes_mod_hook_is_armed(0x008104) && !snes_mod_hook_is_armed(0x008200));
  assert(snes_mod_hook_state(0x008104, NULL) == SNES_MOD_HOOK_OFF);
  /* B's bytes come back: the whole group returns. */
  restore(0x0200);
  assert(snes_mod_group_live(g1) && f1.ons == 2 && snes_mod_hook_is_armed(0x008104) &&
         snes_mod_hook_is_armed(0x008200));

  /* The routine containing a site changed elsewhere (not the site's bytes):
   * the certificate excludes it and the group goes off. */
  poke(0x020A, 0x55);
  assert(!snes_mod_group_live(g1) && strstr(f1.reason, "RoutineB") && strstr(f1.reason, "changed"));
  restore(0x020A);
  assert(snes_mod_group_live(g1));

  /* A declared routine is judged on its OWN bytes: a change in its callee
   * (RoutineX) excludes Caller from native code through the dependency, but
   * the feature relies on Caller only, so it stays on ... */
  SnesModGroupDecl d3 = { "assumes-caller", NULL, 0, NULL, NULL, 0, routines, 1, NULL, 0, NULL, 0, NULL, 0, changed, &f3 };
  int g3 = snes_mod_group_request(&d3);
  assert(snes_mod_group_live(g3));
  poke(0x0505, 0x11);                       /* RoutineX's span */
  assert(snes_mod_group_live(g3) && f3.offs == 0);
  restore(0x0505);
  poke(0x0602, 0x11);                       /* ... and a change in Caller itself counts. */
  assert(!snes_mod_group_live(g3) && strstr(f3.reason, "Caller") && strstr(f3.reason, "changed"));
  restore(0x0602);
  assert(snes_mod_group_live(g3) && f3.ons == 2);
  /* A declared routine that is not code of the program: a build defect. */
  static const uint32_t bogus[] = { 0x008D00 };
  SnesModGroupDecl d4 = { "bogus-routine", NULL, 0, NULL, NULL, 0, bogus, 1, NULL, 0, NULL, 0, NULL, 0, changed, &f4 };
  int g4 = snes_mod_group_request(&d4);
  assert(!snes_mod_group_live(g4) && strstr(f4.reason, "build defect"));
  snes_mod_group_withdraw(g4);

  /* Fixed-address ROM data compared with the verified original. */
  SnesModGroupDecl d5 = { "reads-table", NULL, 0, NULL, NULL, 0, NULL, 0, data, 1, NULL, 0, NULL, 0, changed, &f5 };
  int g5 = snes_mod_group_request(&d5);
  assert(snes_mod_group_live(g5));
  poke(0x0703, 0x99);
  assert(!snes_mod_group_live(g5) && strstr(f5.reason, "$008700+8") && strstr(f5.reason, "differs"));
  restore(0x0703);
  assert(snes_mod_group_live(g5) && f5.ons == 2);

  /* RAM: content that is not the original claims RAM the original never
   * uses unless its manifest frees it; original-game RAM only when claimed. */
  SnesModGroupDecl d6 = { "scratch-user", NULL, 0, NULL, NULL, 0, NULL, 0, NULL, 0, scratch, 1, state, 1, changed, &f6 };
  SnesModGroupDecl d7 = { "state-user", NULL, 0, NULL, NULL, 0, NULL, 0, NULL, 0, NULL, 0, state, 1, changed, &f7 };
  int g6 = snes_mod_group_request(&d6), g7 = snes_mod_group_request(&d7);
  assert(snes_mod_group_live(g6) && snes_mod_group_live(g7));
  snes_mod_group_set_content_ram("Some Hack", true, NULL, 0, NULL, 0);
  assert(!snes_mod_group_live(g6) && snes_mod_group_live(g7));
  assert(strstr(f6.reason, "$7E:0B28-$7E:0B29") && strstr(f6.reason, "Some Hack") &&
         strstr(f6.reason, "no free-RAM list"));
  static const SnesModRamRange freed[] = { { 0x7E0B00, 0x7E0B2F } };
  snes_mod_group_set_content_ram("Some Hack", true, freed, 1, NULL, 0);
  assert(snes_mod_group_live(g6) && snes_mod_group_live(g7));
  static const SnesModRamRange claims[] = { { 0x09D3, 0x09D3 } };
  snes_mod_group_set_content_ram("Some Hack", true, freed, 1, claims, 1);
  assert(!snes_mod_group_live(g6) && !snes_mod_group_live(g7) && strstr(f7.reason, "claims"));
  snes_mod_group_set_content_ram(NULL, false, NULL, 0, NULL, 0);
  assert(snes_mod_group_live(g6) && snes_mod_group_live(g7));

  /* Operand values: two groups cannot ask one site for different values. */
  SnesModGroupDecl o5 = { "operand-5", NULL, 0, ops, v5, 1, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, NULL };
  SnesModGroupDecl o6 = { "operand-6", NULL, 0, ops, v6, 1, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, NULL };
  int go5 = snes_mod_group_request(&o5);
  uint16 v = 0;
  assert(snes_mod_group_live(go5) && snes_mod_operand_get(0x008300, &v) && v == 5);
  int go6 = snes_mod_group_request(&o6);
  assert(!snes_mod_group_live(go6) && strstr(snes_mod_group_reason(go6), "already set to 5"));
  assert(snes_mod_operand_get(0x008300, &v) && v == 5);
  snes_mod_group_withdraw(go5);
  revalidate("plan change");
  assert(snes_mod_group_live(go6) && snes_mod_operand_get(0x008300, &v) && v == 6);
  /* The operand's own bytes change: off, stock value, back when restored. */
  poke(0x0302, 0x13);
  assert(!snes_mod_group_live(go6) && !snes_mod_operand_get(0x008300, &v));
  restore(0x0302);
  assert(snes_mod_group_live(go6) && snes_mod_operand_get(0x008300, &v) && v == 6);

  /* Generator-shaped coverage: hook L sits 32 bytes into ONE merged 40-byte
   * instruction range. A change anywhere in RoutineL's own bytes turns it off;
   * a change in its callee only does not, unless the callee is declared. */
  static const uint32_t hooks_l[] = { 0x008820 };
  static const uint32_t callee[] = { 0x808900 };
  SnesModGroupDecl dl = { "long-range", hooks_l, 1, NULL, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0, changed, &fl };
  SnesModGroupDecl dm = { "declares-callee", hooks_l, 1, NULL, NULL, 0, callee, 1, NULL, 0, NULL, 0, NULL, 0, changed, &fm };
  int gl = snes_mod_group_request(&dl), gm = snes_mod_group_request(&dm);
  assert(snes_mod_group_live(gl) && snes_mod_group_live(gm));
  char why[256];
  assert(snes_program_sources_code_state(0x008820, 0x0820, why, sizeof why) == 1);
  poke(0x0803, 0x42);                       /* 29 bytes before the site, same range */
  assert(!snes_mod_group_live(gl) && strstr(fl.reason, "RoutineL") && strstr(fl.reason, "$008820"));
  assert(snes_program_sources_code_state(0x008820, 0x0820, why, sizeof why) == 0 && strstr(why, "RoutineL"));
  restore(0x0803);
  assert(snes_mod_group_live(gl) && fl.ons == 2);
  poke(0x0902, 0x42);                       /* the callee */
  assert(snes_mod_group_live(gl) && !snes_mod_group_live(gm) && strstr(fm.reason, "RoutineM"));
  restore(0x0902);
  assert(snes_mod_group_live(gm));

  /* A site no certified routine covers: off as a declaration defect unless
   * the feature declares the original code it relies on, which is then
   * compared byte for byte with the verified original. */
  static const uint32_t hooks_u[] = { 0x008A10 };
  static const SnesModDataRange code_u[] = { { 0x008A00, 0x20 } };
  assert(snes_program_sources_code_state(0x008A10, 0x0A10, why, sizeof why) == -3);
  SnesModGroupDecl du = { "uncovered", hooks_u, 1, NULL, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0, changed, &fu };
  int gu = snes_mod_group_request(&du);
  assert(!snes_mod_group_live(gu) && strstr(fu.reason, "no certified routine covers $008A10") &&
         strstr(fu.reason, "build defect"));
  snes_mod_group_withdraw(gu);
  SnesModGroupDecl dc = { "uncovered-declared", hooks_u, 1, NULL, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0,
                          changed, &fc, code_u, 1, "declares its code" };
  int gc = snes_mod_group_request(&dc);
  assert(snes_mod_group_live(gc));
  poke(0x0A02, 0x42);
  assert(!snes_mod_group_live(gc) && strstr(fc.reason, "original code $008A00+32"));
  restore(0x0A02);
  assert(snes_mod_group_live(gc));

  /* A whole-image node: any image change excludes it from native code, but
   * the feature verdict looks at its own spans only. */
  static const uint32_t hooks_w[] = { 0x008B04 };
  SnesModGroupDecl dw = { "whole-image", hooks_w, 1, NULL, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0, changed, &fw };
  int gw = snes_mod_group_request(&dw);
  assert(snes_mod_group_live(gw));
  poke(0x0C00, 0x42);                       /* unrelated data (a palette, say) */
  assert(snes_mod_group_live(gw) && fw.offs == 0 && snes_mod_group_live(gl));
  poke(0x0B0A, 0x42);
  assert(!snes_mod_group_live(gw) && strstr(fw.reason, "RoutineW"));
  restore(0x0B0A); restore(0x0C00);
  assert(snes_mod_group_live(gw));

  /* A state restore changes no verdict, so it is no transition: on_change
   * stays silent on every kind of restore, for groups that are on and off.
   * State the snapshot brought back into a group that is off is undone by
   * unwind_restored, when the snapshot can hold any: for a group that was on
   * earlier in this session, always. */
  {
    static Feature fr1;
    SnesModGroupDecl dr1 = { .name = "restored", .hooks = hooks_l, .hook_count = 1, .on_change = changed,
                             .context = &fr1, .unwind_restored = unwind };
    int gr1 = snes_mod_group_request(&dr1);
    assert(snes_mod_group_live(gr1) && fr1.ons == 1 && fr1.offs == 0);
    fr1.inflight = 1;
    for (int from_file = 0; from_file < 2; ++from_file) snes_mod_group_state_restored(from_file);
    assert(fr1.ons == 1 && fr1.offs == 0 && fr1.unwinds == 0 && fr1.inflight);   /* on: kept */
    poke(0x0803, 0x42);
    assert(!snes_mod_group_live(gr1) && !snes_mod_group_live(gl) && fr1.offs == 1);
    int offs = fl.offs;
    for (int from_file = 0; from_file < 2; ++from_file)
      for (int frame = 0; frame < 3; ++frame) {
        fr1.inflight = 1;
        snes_mod_group_state_restored(from_file);
        assert(!fr1.inflight);
      }
    assert(fr1.unwinds == 6 && fr1.offs == 1 && fr1.ons == 1);
    assert(fl.offs == offs);                                   /* no unwind declared: nothing */
    restore(0x0803);
    assert(snes_mod_group_live(gr1) && fr1.ons == 2);
    /* An image the restore finds changed is a real transition: one call. */
    image[0x0820] ^= 0xFF;
    snes_mod_group_state_restored(false);
    assert(!snes_mod_group_live(gr1) && fr1.offs == 2);
    image[0x0820] ^= 0xFF;
    snes_mod_group_state_restored(false);
    assert(snes_mod_group_live(gr1) && snes_mod_group_live(gl) && fr1.ons == 3);
    snes_mod_group_withdraw(gr1);
  }

  /* A group never on this session: this session's snapshots (rewind,
   * rollback, run-ahead: every frame) cannot hold its state, so no call; a
   * state from elsewhere (a file) may. */
  {
    static Feature fn;
    SnesModGroupDecl dn = { .name = "never-on", .hooks = hooks_u, .hook_count = 1, .on_change = changed,
                            .context = &fn, .unwind_restored = unwind };
    int gn = snes_mod_group_request(&dn);
    assert(!snes_mod_group_live(gn) && fn.offs == 1);
    for (int frame = 0; frame < 3; ++frame) snes_mod_group_state_restored(false);
    assert(fn.unwinds == 0);
    snes_mod_group_state_restored(true);
    assert(fn.unwinds == 1 && fn.offs == 1);
    snes_mod_group_withdraw(gn);
    /* Withdrawn, never on: the same rule. */
    snes_mod_group_state_restored(false);
    assert(fn.unwinds == 1);
    snes_mod_group_state_restored(true);
    assert(fn.unwinds == 2);
  }

  /* Snapshots outlive a withdrawal and a redefinition: what was on when they
   * were taken is unwound although the group is withdrawn, or is off under
   * its new definition and was never on under it. */
  {
    static Feature fs;
    SnesModGroupDecl ds = { .name = "snapshot-history", .hooks = hooks_l, .hook_count = 1,
                            .on_change = changed, .context = &fs, .unwind_restored = unwind };
    int gs = snes_mod_group_request(&ds);
    assert(snes_mod_group_live(gs));
    snes_mod_group_withdraw(gs);
    fs.inflight = 1;                                          /* the rewind brings it back */
    snes_mod_group_state_restored(false);
    assert(fs.unwinds == 1 && !fs.inflight && fs.offs == 1);
    assert(snes_mod_group_request(&ds) == gs && snes_mod_group_live(gs));
    snes_mod_group_state_restored(false);
    assert(fs.unwinds == 1);                                  /* on again: kept */
    SnesModGroupDecl dn = ds;
    dn.hooks = hooks_u;                                       /* cannot go live */
    assert(snes_mod_group_request(&dn) == gs && !snes_mod_group_live(gs));
    fs.inflight = 1;
    snes_mod_group_state_restored(false);
    assert(fs.unwinds == 2 && !fs.inflight);
    /* And once more redefined, then withdrawn: still the same history. */
    assert(snes_mod_group_request(&dn) == gs);
    snes_mod_group_withdraw(gs);
    fs.inflight = 1;
    snes_mod_group_state_restored(false);
    assert(fs.unwinds == 3 && !fs.inflight);
  }

  /* During a batch nothing is decided, whatever asks for it: the content's
   * RAM claims, a program selection, an image edit, a restore. The report
   * counts such a group as undecided, not as on. */
  {
    static Feature fp, fo;
    SnesModGroupDecl dp = { .name = "batch-pending", .hooks = hooks_l, .hook_count = 1,
                            .on_change = changed, .context = &fp };
    SnesModGroupDecl dof = { .name = "batch-off", .hooks = hooks_l, .hook_count = 1,
                             .on_change = changed, .context = &fo, .unwind_restored = unwind };
    int go = snes_mod_group_request(&dof);
    assert(snes_mod_group_live(go));
    snes_mod_group_defer(true);
    int gp = snes_mod_group_request(&dp);
    dof.hooks = hooks_u;
    assert(snes_mod_group_request(&dof) == go);
    snes_mod_group_set_content_ram("Some Hack", true, NULL, 0, NULL, 0);
    snes_mod_group_set_content_ram(NULL, false, NULL, 0, NULL, 0);
    assert(!fp.ons && !fp.offs);
    snes_program_module_select(&k_main);
    assert(!fp.ons && !fp.offs);
    revalidate("mid-batch");
    fo.inflight = 1;
    snes_mod_group_state_restored(false);
    assert(!fp.ons && !fp.offs && fo.offs == 1 && fo.unwinds == 0);
    puts("mid-batch report:");
    snes_mod_group_report(stdout);
    snes_mod_group_defer(false);
    assert(fp.ons == 1 && fp.offs == 0 && snes_mod_group_live(gp));
    assert(fo.offs == 2 && fo.unwinds == 1 && !fo.inflight);   /* the restore, after the verdicts */
    snes_mod_group_withdraw(gp); snes_mod_group_withdraw(go);
  }
  snes_mod_group_withdraw(gl); snes_mod_group_withdraw(gm); snes_mod_group_withdraw(gc);
  snes_mod_group_withdraw(gw);

  /* Requirements: a group is on only while every group it requires (and
   * theirs) is requested and passes its own checks; dependents follow the
   * required group's transitions; mutual requirements go on and off
   * together. */
  static const SnesModDataRange base_data[] = { { 0x008C00, 2 } };
  static const SnesModDataRange mutual_data[] = { { 0x008C02, 2 } };
  static const char *const need_base[] = { "dep-base" };
  static const char *const need_top[] = { "dep-top" };
  static const char *const need_b[] = { "dep-mutual-b" };
  static const char *const need_a[] = { "dep-mutual-a" };
  static const char *const need_nothing[] = { "dep-nowhere" };
  SnesModGroupDecl dt = { .name = "dep-top", .on_change = changed, .context = &ft,
                          .needs = need_base, .need_count = 1 };
  int gt = snes_mod_group_request(&dt);
  assert(!snes_mod_group_live(gt) && strstr(ft.reason, "needs dep-base, which is not requested"));
  SnesModGroupDecl db = { .name = "dep-base", .data = base_data, .data_count = 1,
                          .on_change = changed, .context = &fb };
  int gb = snes_mod_group_request(&db);
  assert(snes_mod_group_live(gb) && snes_mod_group_live(gt));        /* requesting it brings the dependent on */
  SnesModGroupDecl dh = { .name = "dep-chain", .on_change = changed, .context = &fh,
                          .needs = need_top, .need_count = 1 };
  int gh = snes_mod_group_request(&dh);
  assert(snes_mod_group_live(gh));
  poke(0x0C01, 0x99);
  assert(!snes_mod_group_live(gb) && !snes_mod_group_live(gt) && !snes_mod_group_live(gh));
  assert(strstr(ft.reason, "needs dep-base, which is off -- ROM data $008C00+2"));
  assert(strstr(fh.reason, "needs dep-base, which is off"));          /* transitive */
  restore(0x0C01);
  assert(snes_mod_group_live(gb) && snes_mod_group_live(gt) && snes_mod_group_live(gh));
  snes_mod_group_withdraw(gb);
  assert(!snes_mod_group_live(gt) && strstr(ft.reason, "not requested") && !snes_mod_group_live(gh));
  gb = snes_mod_group_request(&db);
  assert(snes_mod_group_live(gt) && snes_mod_group_live(gh));
  SnesModGroupDecl da = { .name = "dep-mutual-a", .on_change = changed, .context = &fa,
                          .needs = need_b, .need_count = 1 };
  SnesModGroupDecl dz = { .name = "dep-mutual-b", .data = mutual_data, .data_count = 1,
                          .on_change = changed, .context = &fz, .needs = need_a, .need_count = 1 };
  int ga = snes_mod_group_request(&da), gz = snes_mod_group_request(&dz);
  assert(snes_mod_group_live(ga) && snes_mod_group_live(gz));
  poke(0x0C03, 0x99);
  assert(!snes_mod_group_live(ga) && !snes_mod_group_live(gz));
  assert(strstr(fa.reason, "needs dep-mutual-b, which is off -- ROM data $008C02+2"));
  restore(0x0C03);
  assert(snes_mod_group_live(ga) && snes_mod_group_live(gz));
  SnesModGroupDecl dx = { .name = "dep-missing", .on_change = changed, .context = &fx,
                          .needs = need_nothing, .need_count = 1 };
  int gx = snes_mod_group_request(&dx);
  assert(!snes_mod_group_live(gx) && strstr(fx.reason, "needs dep-nowhere, which is not requested"));
  snes_mod_group_withdraw(gx);
  /* A batch (activation) decides together: requiring a group requested later
   * in the same batch never shows a transient off. */
  static Feature fq, fr;
  static const char *const need_late[] = { "late-base" };
  SnesModGroupDecl dq = { .name = "late-top", .on_change = changed, .context = &fq,
                          .needs = need_late, .need_count = 1 };
  SnesModGroupDecl dr = { .name = "late-base", .data = base_data, .data_count = 1,
                          .on_change = changed, .context = &fr };
  snes_mod_group_defer(true);
  int gq = snes_mod_group_request(&dq);
  snes_mod_group_defer(true);                      /* nested */
  int gr = snes_mod_group_request(&dr);
  snes_mod_group_defer(false);
  assert(!snes_mod_group_live(gq) && !fq.ons && !fq.offs);   /* still undecided */
  snes_mod_group_defer(false);
  assert(snes_mod_group_live(gq) && snes_mod_group_live(gr) && fq.ons == 1 && fq.offs == 0);
  snes_mod_group_withdraw(gq); snes_mod_group_withdraw(gr);

  /* A group that goes off with its data names why; restoring the byte
   * brings it (and the group that needs it) back by itself. */
  poke(0x0C03, 0x99);
  assert(!snes_mod_group_live(ga) && !snes_mod_group_live(gz) &&
         strstr(snes_mod_group_reason(gz), "differs from the original"));
  restore(0x0C03);
  assert(snes_mod_group_live(ga) && snes_mod_group_live(gz));
  const int withdraw[] = {gt, gb, gh, ga, gz};
  for (unsigned i = 0; i < sizeof withdraw / sizeof withdraw[0]; ++i) snes_mod_group_withdraw(withdraw[i]);

  assert(snes_mod_group_off_count() == 0);
  snes_mod_group_report(stdout);
  /* Requested after the report: the log says once that it runs. */
  SnesModGroupDecl late = { .name = "late-comer", .data = base_data, .data_count = 1 };
  for (unsigned i = 0; i < 3; ++i) snes_mod_group_withdraw(snes_mod_group_request(&late));
  /* Reset: live groups hear off; everything released. */
  int offs_before = f1.offs;
  snes_mod_group_reset();
  assert(f1.offs == offs_before + 1 && !snes_mod_hook_is_armed(0x008104) && !snes_mod_operand_get(0x008300, &v));
  assert(snes_mod_group_count() == 0);
  puts("ok");
  return 0;
}
'''


def run_group_program(tmp_path, main_source):
    """Build `main_source` (this file's _MAIN shape) with the real engine files and
    run it: the completed process."""
    import test_hle_func_seam as seam
    from snes65816 import get_rom_mapping, set_rom_mapping
    cc = seam._compiler()
    if not cc:
        pytest.skip('C compiler required')
    old = get_rom_mapping()
    try:
        set_rom_mapping('lorom')
        rom = make_lorom_bank0({
            0x8100: bytes.fromhex('EA EA EA EA F0 02 EA EA 60'),   # RoutineA, hook A at $8104
            0x8200: bytes.fromhex('D0 06 EA EA EA EA EA EA 60 EA EA'),  # RoutineB, BNE -> $8208
            0x8300: bytes.fromhex('A9 34 12 60'),                    # RoutineC, 16-bit operand site
            0x8500: bytes.fromhex('60'),                             # RoutineX
            0x8600: bytes.fromhex('20 00 85 60'),                    # Caller: JSR RoutineX
            0x8700: bytes.fromhex('01 02 03 04 05 06 07 08'),        # a data table
            0x8800: bytes.fromhex('EA' * 0x20 + 'A9 34 12 20 00 89 EA 60'),  # RoutineL, hook at $8820
            0x8900: bytes.fromhex('EA EA EA 60'),                    # RoutineM
            0x8A00: bytes.fromhex('EA' * 0x10 + 'A9 34 12 60'),      # uncertified code, hook at $8A10
            0x8B00: bytes.fromhex('EA EA EA EA A9 34 12 60'),        # RoutineW, hook at $8B04
            0x8C00: bytes.fromhex('11 22 33 44'),                    # unrelated data
        })
        decls = [
            ModHookDecl(0, 0x0104, 'HookA', (0x008104, 0x808104), (),
                        _mod_hook_guards(rom, (0x008104, 0x808104), ())),
            ModHookDecl(1, 0x0200, 'HookB', (0x008200, 0x808200), (0x8208,),
                        _mod_hook_guards(rom, (0x008200, 0x808200), (0x8208,))),
            ModHookDecl(2, 0x0820, 'HookL', (0x008820, 0x808820), (),
                        _mod_hook_guards(rom, (0x008820, 0x808820), ())),
            ModHookDecl(3, 0x0A10, 'HookU', (0x008A10, 0x808A10), (),
                        _mod_hook_guards(rom, (0x008A10, 0x808A10), ())),
            ModHookDecl(4, 0x0B04, 'HookW', (0x008B04, 0x808B04), (),
                        _mod_hook_guards(rom, (0x008B04, 0x808B04), ())),
        ]
        operand = {0x0300: guarded_instruction_bytes(rom, 0, 0x8300, {3})}
    finally:
        set_rom_mapping(old)
    table = emit_mod_hook_table(decls)
    operands = emit_mod_operand_table([0x0300], operand)
    rom_array = '{' + ','.join(str(b) for b in rom) + '}'
    source = tmp_path / 'groups.c'
    source.write_text(
        main_source.replace('int main(void) {', table + '\n' + operands + '\nint main(void) {')
             .replace('static const uint8 *k_rom;',
                      f'static const uint8 ROM[] = {rom_array};\nstatic const uint8 *k_rom;'),
        encoding='utf-8')
    runner = REPO / 'runner/src'
    auth = REPO / 'lib/recomp-net/src/auth'
    exe = tmp_path / ('groups.exe' if os.name == 'nt' else 'groups')
    gc = ['-Wl,-dead_strip'] if sys.platform == 'darwin' else ['-Wl,--gc-sections']
    build = subprocess.run(
        [cc, '-std=c11', '-O1', '-UNDEBUG', '-flto', '-fwhole-program', '-ffunction-sections', '-fdata-sections',
         '-DSNESRECOMP_TRACE=0', '-I', str(runner), '-I', str(runner / 'snes'), '-I', str(auth),
         str(source), str(runner / 'mod_group.c'), str(runner / 'mod_hook.c'),
         str(runner / 'mod_operand.c'), str(runner / 'program_module.c'),
         str(runner / 'program_sources.c'), str(runner / 'program_source_cover.c'), str(runner / 'snes/cart.c'),
         str(auth / 'rnet_sha256.c'), *gc, '-o', str(exe)],
        capture_output=True, text=True, timeout=300)
    assert build.returncode == 0, build.stdout + build.stderr
    return subprocess.run([str(exe)], capture_output=True, text=True, timeout=60, cwd=tmp_path)


def test_feature_groups_are_atomic_and_objective(tmp_path):
    run = run_group_program(tmp_path, _MAIN)
    assert run.returncode == 0, run.stdout + run.stderr
    assert run.stdout.strip().endswith('ok'), run.stdout
    assert '[mods] feature groups:' in run.stdout
    # Mid-batch: the two requested groups the batch has not decided are
    # neither on nor off.
    middle = run.stdout.split('mid-batch report:\n', 1)[1].splitlines()[0]
    counts = re.fullmatch(r'\[mods\] feature groups: (\d+) requested, (\d+) on, (\d+) off, '
                          r'(\d+) undecided', middle)
    assert counts, middle
    requested, on, off, undecided = map(int, counts.groups())
    assert (off, undecided) == (0, 2) and requested == on + 2, middle
    listed = run.stdout.split('mid-batch report:\n', 1)[1].splitlines()[1]
    assert listed.startswith('[mods] on: ') and listed.count(';') + 1 == on, listed
    on_line = next(l for l in run.stdout.splitlines() if l.startswith('[mods] on: '))
    assert 'operand-6' in on_line, on_line  # every live group is named
    # One line per transition, naming the feature and the reason.
    assert run.stderr.count('[mods] begin-end: off -- hook $008200') == 1, run.stderr
    assert '[mods] begin-end: on (its checks hold again)' in run.stderr
    assert run.stderr.count('[mods] late-comer: on (requested after the start)') == 1, run.stderr
    assert '[mods] scratch-user: off -- WRAM $7E:0B28-$7E:0B29' in run.stderr
    assert '[mods] long-range: off -- the routine containing $008820 changed' in run.stderr, run.stderr
