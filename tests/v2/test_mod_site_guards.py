"""Expected-byte guards for mod_hook and mod_operand sites (beads-8wg.2.291).

The generator records the bytes of every hooked instruction, every redirect
target and every mod-owned operand site. A site whose loaded-cartridge bytes
differ is REFUSED (reason kept), a guarded image edit that overwrites a live
site stops it, and restoring the bytes brings the request back by itself;
observers hear both transitions. Arming/setting returns false only for an
undeclared site. Untouched sites keep working, and edits elsewhere in the
image never block a mod: this validates the operation, it is not a ban on
in-memory cartridge writes (owner rule 2026-11-24).

Two program modules may declare the same site with different expected bytes:
only the active module's declaration can be live.

Uses the generator's own table emitters, the real cart mapping, program_sources
(guarded image edits + observers), program_module (module selection),
mod_hook.c and mod_operand.c.
"""
import os
import pathlib
import subprocess

import pytest

from _helpers import make_lorom_bank0
from v2.program_emit import (ModHookDecl, _mod_hook_guards, emit_mod_hook_table,
                             emit_mod_operand_table, guarded_instruction_bytes)

REPO = pathlib.Path(__file__).resolve().parents[2]


def test_guard_length_covers_every_reaching_width():
    from snes65816 import get_rom_mapping, set_rom_mapping
    old = get_rom_mapping()
    try:
        set_rom_mapping('lorom')
        rom = make_lorom_bank0({0x8000: bytes.fromhex('A9 34 12 22 00 80 00 A2 05 00 60')})
        # Width-dependent immediate: the widths the emitted variants decoded.
        assert guarded_instruction_bytes(rom, 0, 0x8000, {2}) == bytes.fromhex('A9 34')
        assert guarded_instruction_bytes(rom, 0, 0x8000, {3}) == bytes.fromhex('A9 34 12')
        # Variants disagree, or none reaches the site: never under-guard.
        assert guarded_instruction_bytes(rom, 0, 0x8000, {2, 3}) == bytes.fromhex('A9 34 12')
        assert guarded_instruction_bytes(rom, 0, 0x8000) == bytes.fromhex('A9 34 12')
        assert guarded_instruction_bytes(rom, 0, 0x8007, {2}) == bytes.fromhex('A2 05')
        assert guarded_instruction_bytes(rom, 0, 0x8007) == bytes.fromhex('A2 05 00')
        # Fixed-length opcodes ignore widths.
        assert guarded_instruction_bytes(rom, 0, 0x8003, {2}) == bytes.fromhex('22 00 80 00')
        assert guarded_instruction_bytes(rom, 0x80, 0x800A) == b'\x60'
    finally:
        set_rom_mapping(old)


def test_emission_records_reaching_widths_for_guards(tmp_path, monkeypatch):
    """End to end: a 16-bit-A operand site is guarded over all three bytes,
    an 8-bit one over two, from what the generated variants decode."""
    from copy import deepcopy
    from v2 import codegen
    import test_source_selection as sel
    for name in ('_NAME_RESOLVER', '_UNRESOLVED_CALL_TARGETS', '_ROM_SIZE',
                 '_REJECTED_CALL_TARGETS', '_FORCE_VARIANT_AT', '_CURRENT_SOURCE_PC24',
                 '_TRAMPOLINE_RETURNS', '_VALID_VARIANTS',
                 '_VALID_VARIANTS_AUTHORITATIVE', '_EMITTED_NAMES'):
        monkeypatch.setattr(codegen, name, deepcopy(getattr(codegen, name)))
    image = bytearray(make_lorom_bank0({
        # REP #$20 ; LDA #$1234 ; SEP #$20 ; LDA #$56 ; RTS
        0x8000: bytes.fromhex('C2 20 A9 34 12 E2 20 A9 56 60'),
    }))
    image[0x7FFC:0x7FFE] = bytes([0x00, 0x80])
    _rom, _cfg, out = sel._generate_with_host_aliases(
        bytes(image),
        'func Root 8000 entry_mx:1,1\nmod_operand 8002\nmod_operand 8007\n',
        'void Root(CpuState *cpu);\n', tmp_path / 'project')
    table = (out / 'mod_operands_v2.c').read_text(encoding='utf-8')
    assert '{ 0x000002u, 3u, { 0xA9, 0x34, 0x12 } }' in table
    assert '{ 0x000007u, 2u, { 0xA9, 0x56 } }' in table
    assert 'snes_mod_operand_register_guarded_module("", k_sites,' in table
    cache = __import__('json').loads((out / '.snesrecomp-cache.json').read_text())
    assert cache['bank_guard_widths']['00'] == {'2': [3], '7': [2]}


_MAIN = r'''
#include <assert.h>
#include <stdio.h>
#include <string.h>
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
/* No dispatch tables here: module selection only drives the mod registries. */
void cpu_select_program(const DispatchEntry *d,unsigned n,const RamRoutineGuard *g,unsigned gn) {(void)d;(void)n;(void)g;(void)gn;}
void cpu_select_program_resumes(const AotResumeEntry *r,unsigned n) {(void)r;(void)n;}
void sha256_compute(const uint8_t *p,size_t n,uint8_t out[32]) { rnet_sha256_compute(p,n,out); }
uint32_t sdd1_mmc_offset(Sdd1 *s, uint32_t a) { (void)s;(void)a;return UINT32_MAX; }
uint32_t sdd1_lorom_window_offset(Sdd1 *s, uint8_t b, uint16_t a) { (void)s;(void)b;(void)a;return UINT32_MAX; }
uint8_t *sa1_cpu_memory_ptr(Sa1 *s, uint8_t b, uint16_t a) { (void)s;(void)b;(void)a;return NULL; }
typedef void (*InterpPreOpcodeHook)(CpuState *cpu, uint32_t pc24);
static unsigned g_adds, g_removes;
bool interp_bridge_add_pre_opcode_hook(uint32_t pc24, InterpPreOpcodeHook h) { (void)pc24;(void)h;g_adds++;return true; }
bool interp_bridge_remove_pre_opcode_hook(uint32_t pc24, InterpPreOpcodeHook h) { (void)pc24;(void)h;g_removes++;return true; }
void interp_bridge_pre_opcode_redirect(uint32_t pc24) { (void)pc24; }
void interp_bridge_select_idle_loops(const IdleLoopTable *table) { (void)table; }
void interp816_set_operand_override(bool (*fn)(uint32 pc24, uint16 *value)) { (void)fn; }
uint32 HookA(CpuState *cpu, uint32 pc24) { (void)cpu;(void)pc24;return 0; }
uint32 HookB(CpuState *cpu, uint32 pc24) { (void)cpu;(void)pc24;return 0; }

/* A second program module ("alt", e.g. a ROM hack's tree) that declares the
 * same hook site and operand site, generated from an image whose bytes there
 * differ (BEQ +5 instead of BEQ +2; LDA #$1235 instead of #$1234). */
static const SnesModHookGuard k_alt_guard[] = { { 0x008104u, 2u, { 0xF0, 0x05 } } };
/* Plus a hook only the alt tree declares ($8110). */
static uint8 g_alt_armed[2];
static const SnesModHookDecl k_alt_table[] = {
  { HookA, "AltHookA", {0x008104u, 0x808104u}, 2u, NULL, 0u, 0u, k_alt_guard, 1u },
  { HookB, "AltOnlyHook", {0x008110u, 0x808110u}, 2u, NULL, 0u, 1u, NULL, 0u },
};
static const SnesModOperandSite k_alt_sites[] = { { 0x000300u, 3u, { 0xA9, 0x35, 0x12 } } };
static const SnesProgramModule k_alt_module = { .id = "alt", .symbol_prefix = "alt" };

/* The desktop host's observer (host_main.c HostRevalidateModSites). */
static unsigned g_revoked_hooks, g_revoked_operands, g_restored_hooks, g_restored_operands;
static void revalidate(const char *entry) {
  (void)entry;
  unsigned back = 0;
  g_revoked_hooks += snes_mod_hook_revalidate_counts(&back); g_restored_hooks += back;
  g_revoked_operands += snes_mod_operand_revalidate_counts(&back); g_restored_operands += back;
}
/* Owning-feature notifications. */
static unsigned g_hook_on, g_hook_off, g_operand_on, g_operand_off;
static void hook_seen(const SnesModHookDecl *d, bool live, const char *reason) {
  (void)d; if (live) { g_hook_on++; assert(reason && !reason[0]); } else { g_hook_off++; assert(reason && reason[0]); }
}
static void operand_seen(uint32 offset, bool live, const char *reason) {
  assert(offset == 0x300); if (live) g_operand_on++; else { g_operand_off++; assert(reason && reason[0]); }
}

static uint8 image[0x8000];
static void poke(uint32 offset, uint8 value) {
  SnesImageEdit edit;
  assert(snes_image_edit_begin(&edit, image, sizeof image, "test edit"));
  edit.data[offset] = value;
  assert(snes_image_edit_commit(&edit));
}
static SnesModHookState hstate(uint32 pc, const char **why) { return snes_mod_hook_state(pc, why); }

int main(void) {
  memcpy(image, ROM, sizeof image);
  Cart cart = {0}; cart.type = CART_LOROM; cart.rom = image; cart.romSize = sizeof image;
  Snes machine = {0}; machine.cart = &cart;
  assert(snes_mod_hook_add_observer(hook_seen) && snes_mod_operand_add_observer(operand_seen));
  const char *why = NULL;

  /* Undeclared: the only false. */
  assert(!snes_mod_hook_arm(0x008400, true) && hstate(0x008400, NULL) == SNES_MOD_HOOK_UNDECLARED);

  /* No machine yet: the request is kept, nothing can be validated. */
  assert(snes_mod_hook_arm(0x008104, true));
  assert(hstate(0x008104, &why) == SNES_MOD_HOOK_REFUSED && why && strstr(why, "no loaded cartridge"));
  assert(!snes_mod_hook_is_armed(0x008104));
  g_snes = &machine;
  assert(snes_image_edit_add_observer(revalidate));
  assert(snes_mod_hook_revalidate() == 0 && snes_mod_hook_is_armed(0x008104));
  assert(hstate(0x808104, NULL) == SNES_MOD_HOOK_LIVE);

  /* Stock image: everything is live. */
  assert(snes_mod_hook_arm(0x008200, true) && hstate(0x008200, NULL) == SNES_MOD_HOOK_LIVE);
  assert(snes_mod_operand_set(0x008300, 0x1234));
  uint16 v = 0; assert(snes_mod_operand_get(0x008300, &v) && v == 0x1234);
  assert(snes_mod_operand_state(0x008300, NULL) == SNES_MOD_OPERAND_LIVE);
  unsigned on0 = g_hook_on;

  /* An edit elsewhere never blocks or revokes anything. */
  poke(0x0400, 0x99);
  assert(!g_revoked_hooks && !g_revoked_operands);
  assert(snes_mod_hook_is_armed(0x008104) && snes_mod_hook_is_armed(0x008200));

  /* Overwrite one byte of hook A's site: A stops with its PC and reason;
   * B, whose bytes are untouched, keeps firing. */
  poke(0x0105, 0x03);
  assert(g_revoked_hooks == 1 && g_hook_off == 1 && !snes_mod_hook_is_armed(0x008104));
  assert(snes_mod_hook_is_armed(0x008200));
  why = snes_mod_hook_refusal(0x808104);
  assert(why && strstr(why, "$008104") && strstr(why, "expected 02"));
  assert(snes_mod_hook_arm(0x008104, true));                 /* declared: true */
  assert(hstate(0x008104, NULL) == SNES_MOD_HOOK_REFUSED);   /* but not live */

  /* Overwrite hook B's redirect TARGET: B stops too. */
  poke(0x0208, 0xEA);
  assert(g_revoked_hooks == 2 && g_hook_off == 2 && !snes_mod_hook_is_armed(0x008200));
  why = snes_mod_hook_refusal(0x008200);
  assert(why && strstr(why, "target $008208"));

  /* Overwrite the operand's HIGH immediate byte (16-bit site): the value is
   * withdrawn, the request kept. */
  poke(0x0302, 0x13);
  assert(g_revoked_operands == 1 && g_operand_off == 1 && !snes_mod_operand_get(0x008300, &v));
  assert(snes_mod_operand_set(0x008300, 0x1234));
  assert(snes_mod_operand_state(0x008300, &why) == SNES_MOD_OPERAND_REFUSED && strstr(why, "byte 2"));
  assert(snes_mod_hook_refusal_count() == 2 && snes_mod_operand_refusal_count() == 1);

  /* Restoring the bytes brings every request back by itself. */
  poke(0x0105, 0x02); poke(0x0208, 0x60); poke(0x0302, 0x12);
  assert(g_restored_hooks == 2 && g_restored_operands == 1);
  assert(g_hook_on == on0 + 2 && g_operand_on >= 1);
  assert(snes_mod_hook_is_armed(0x008104) && snes_mod_hook_is_armed(0x008200));
  assert(snes_mod_operand_get(0x008300, &v) && v == 0x1234);
  assert(!snes_mod_hook_refusal(0x008104) && !snes_mod_operand_refusal(0x008300));

  /* Two modules, one site, different expected bytes. */
  assert(snes_mod_hook_register_module("alt", k_alt_table, 2, g_alt_armed));
  assert(snes_mod_operand_register_guarded_module("alt", k_alt_sites, 1));
  assert(snes_mod_hook_arm(0x008104, true) && snes_mod_operand_set(0x008300, 0x4321));
  /* Stock active: the stock rows decide; alt's are merely inactive. */
  assert(hstate(0x008104, NULL) == SNES_MOD_HOOK_LIVE && !g_alt_armed[0]);
  assert(snes_mod_operand_get(0x008300, &v) && v == 0x4321);
  /* A hook only the inactive module declares: declared (true), but INACTIVE
   * -- not refused, not firing. */
  assert(snes_mod_hook_arm(0x808110, true));
  assert(hstate(0x008110, &why) == SNES_MOD_HOOK_INACTIVE_PROGRAM && why && strstr(why, "inactive"));
  assert(!g_alt_armed[1] && !snes_mod_hook_refusal(0x008110));
  /* Switch to alt: its guard checks ITS bytes (F0 05) against the image. */
  snes_program_module_select(&k_alt_module);
  assert(!snes_mod_hook_is_armed(0x008104) && !g_alt_armed[0]);
  assert(hstate(0x008104, &why) == SNES_MOD_HOOK_REFUSED && strstr(why, "expected 05"));
  assert(snes_mod_operand_state(0x008300, &why) == SNES_MOD_OPERAND_REFUSED && strstr(why, "expected 35"));
  assert(!snes_mod_operand_get(0x008300, &v));     /* the stock row never leaks */
  /* The image becomes alt's: alt's rows go live, stock's stay inactive. */
  poke(0x0105, 0x05); poke(0x0301, 0x35);
  assert(g_alt_armed[0] && hstate(0x808104, NULL) == SNES_MOD_HOOK_LIVE);
  assert(g_alt_armed[1] && hstate(0x008110, NULL) == SNES_MOD_HOOK_LIVE);
  assert(snes_mod_operand_get(0x008300, &v) && v == 0x4321);
  /* Back to stock with alt's bytes loaded: stock's rows refuse. */
  snes_program_module_select(NULL);
  assert(!g_alt_armed[0] && hstate(0x008104, &why) == SNES_MOD_HOOK_REFUSED && strstr(why, "expected 02"));
  assert(!g_alt_armed[1] && hstate(0x008110, NULL) == SNES_MOD_HOOK_INACTIVE_PROGRAM);
  assert(!snes_mod_operand_get(0x008300, &v));
  poke(0x0105, 0x02); poke(0x0301, 0x34);
  assert(hstate(0x008104, NULL) == SNES_MOD_HOOK_LIVE && snes_mod_operand_get(0x008300, &v));
  /* Disarming drops every request, in every module. */
  snes_mod_hook_disarm_all();
  assert(hstate(0x008104, NULL) == SNES_MOD_HOOK_OFF && !g_alt_armed[1]);
  snes_program_module_select(&k_alt_module);
  assert(hstate(0x008110, NULL) == SNES_MOD_HOOK_OFF && !g_alt_armed[1]);
  snes_program_module_select(NULL);
  puts("ok");
  return 0;
}
'''


def test_guarded_sites_refuse_revoke_and_return(tmp_path):
    import test_hle_func_seam as seam
    from snes65816 import get_rom_mapping, set_rom_mapping
    cc = seam._compiler()
    if not cc:
        pytest.skip('C compiler required')
    old = get_rom_mapping()
    try:
        set_rom_mapping('lorom')
        rom = make_lorom_bank0({
            0x8104: bytes.fromhex('F0 02 EA EA 60'),        # A: BEQ +2 ... RTS
            0x8200: bytes.fromhex('D0 06'),                  # B: BNE -> $8208
            0x8208: bytes.fromhex('60'),
            0x8300: bytes.fromhex('A9 34 12 60'),            # 16-bit operand site
        })
        decls = [
            ModHookDecl(0, 0x0104, 'HookA', (0x008104, 0x808104), (),
                        _mod_hook_guards(rom, (0x008104, 0x808104), ())),
            ModHookDecl(1, 0x0200, 'HookB', (0x008200, 0x808200), (0x8208,),
                        _mod_hook_guards(rom, (0x008200, 0x808200), (0x8208,))),
        ]
        operand = {0x0300: guarded_instruction_bytes(rom, 0, 0x8300, {3})}
    finally:
        set_rom_mapping(old)
    table = emit_mod_hook_table(decls)
    operands = emit_mod_operand_table([0x0300], operand)
    rom_array = '{' + ','.join(str(b) for b in rom) + '}'
    source = tmp_path / 'guards.c'
    source.write_text(
        _MAIN.replace('int main(void) {', table + '\n' + operands
                      + '\nint main(void) {').replace(
            'memcpy(image, ROM, sizeof image);',
            f'static const uint8 ROM[] = {rom_array}; '
            'memcpy(image, ROM, sizeof image);'),
        encoding='utf-8')
    runner = REPO / 'runner/src'
    auth = REPO / 'lib/recomp-net/src/auth'
    exe = tmp_path / ('guards.exe' if os.name == 'nt' else 'guards')
    import sys
    gc = ['-Wl,-dead_strip'] if sys.platform == 'darwin' else ['-Wl,--gc-sections']
    build = subprocess.run(
        [cc, '-std=c11', '-O1', '-UNDEBUG', '-flto', '-fwhole-program', '-ffunction-sections',
         '-fdata-sections', '-DSNESRECOMP_TRACE=0', '-I', str(runner),
         '-I', str(runner / 'snes'), '-I', str(auth), str(source),
         str(runner / 'mod_hook.c'), str(runner / 'mod_operand.c'),
         str(runner / 'program_module.c'),
         str(runner / 'program_sources.c'), str(runner / 'program_source_cover.c'), str(runner / 'snes/cart.c'),
         str(auth / 'rnet_sha256.c'), *gc, '-o', str(exe)],
        capture_output=True, text=True, timeout=300)
    assert build.returncode == 0, build.stdout + build.stderr
    run = subprocess.run([str(exe)], capture_output=True, text=True, timeout=60)
    assert run.returncode == 0, run.stdout + run.stderr
    assert run.stdout.strip() == 'ok'
    # Each refusal is reported once, naming the site.
    assert run.stderr.count('HookA at $008104 disarmed after an image edit') == 1
    assert 'HookB at $008200 disarmed after an image edit: target $008208' in run.stderr
