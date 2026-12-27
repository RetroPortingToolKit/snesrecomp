"""A jump-table helper leaves its work in the registers and scratch bytes.

SMW's ExecutePtr / ExecutePtrLong ($00:86DF / $00:86FA) and ALttP's copies
($00:8781 / $00:879C) end with the target address in A, Y reloaded from
scratch, N/Z/C from their own arithmetic and four or six direct-page bytes
written. The compiled site jumps through a switch, so it has to run the
helper's instructions as well. These tests compile and execute such sites."""
import os
from pathlib import Path
import shutil
import subprocess

import pytest
from _helpers import make_lorom_bank0
from v2.decoder import classify_dispatch_helper, dispatch_helper_body
from v2.emit_function import emit_function

SHORT = bytes.fromhex('84037a8400c23029ff000aa8688501c8b7008500e230a403dc0000')
LONG = bytes.fromhex('84057a8402c23029ff0085030a6503a8688503c8b7028500c8b7028501'
                     'e230a405dc0000')
HELPER = 0x86DF
SITE = 0x9000
TARGETS = (0xC000, 0xC180, 0xF2FF)


def _rom(kind, form):
    helper = bytes([HELPER & 0xFF, HELPER >> 8, 0x00])
    call = (b'\x22' + helper if form == 'jsl' else
            b'\x4B\x62\x03\x00\x5C' + helper)       # PHK; PER table-1; JML
    table = b''.join(t.to_bytes(2, 'little') + (b'\x00' if kind == 'long' else b'')
                     for t in TARGETS)
    blobs = {HELPER: SHORT if kind == 'short' else LONG,
             SITE: call + table + b'\xFF\xFF\xFF'}
    blobs.update({t: b'\x60' for t in TARGETS})
    return make_lorom_bank0(blobs), SITE + len(call)


def _emit(kind, form, **kwargs):
    rom, table = _rom(kind, form)
    assert classify_dispatch_helper(rom, 0, HELPER) == kind
    return rom, table, emit_function(
        rom=rom, bank=0, start=SITE, entry_m=1, entry_x=1, func_name='Site',
        dispatch_helpers={HELPER: kind}, **kwargs)


PRELUDE = r'''
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
typedef uint8_t uint8; typedef uint16_t uint16; typedef uint32_t uint32;
typedef int RecompReturn;
#define RECOMP_RETURN_NORMAL 0
#define BD_EXIT_KIND_SKIP_PROPAGATION 0
enum { CPU_TR_NLR_PROPAGATE, CPU_TR_PHK, CPU_TR_JSL, CPU_TR_RTL, CPU_STACK_OP_PHK, CPU_STACK_OP_PEA,
       CPU_STACK_OP_PLA, CPU_STACK_OP_PLY };
#define NOTHING(...) ((void)0)
#define RecompStackPush NOTHING
#define RecompStackPop NOTHING
#define RecompStackPopYield NOTHING
#define cpu_dbg_funcname NOTHING
#define cpu_trace_func_entry NOTHING
#define cpu_trace_block NOTHING
#define cpu_trace_event NOTHING
#define cpu_trace_stack_op NOTHING
#define cpu_trace_px_record NOTHING
#define cpu_trace_pb_change NOTHING
#define interp_bridge_lle_unwind_pending() 0
#define cpu_trace_mark_nlr_exit NOTHING
#define cpu_aot_fetch NOTHING
#define WatchdogCheck NOTHING
#define interp_bridge_lle_master_deadline_reached(c) 0
#define interp_bridge_lle_yield_unwind(c, pc) 0
#define cpu_take_tailcall_return_context(s, h) 0
#define cpu_trace_dispatch_oob(c, pc, i) (oob++, 0)
#define cpu_unresolved_abandon_balanced(c, pc, s, h) ((c)->S = (s), 0)
typedef struct {
    uint16 A, X, Y, S, D; uint8 DB, PB, P, m_flag, x_flag, emulation;
    uint8 _flag_N, _flag_V, _flag_D, _flag_I, _flag_Z, _flag_C, open_bus;
    uint8 host_return_valid; uint32 cycles, master_cycles, coprocessor_master_cycles;
} CpuState;
const char *g_last_recomp_func;
static int g_recomp_stack_top, g_memsel, oob;
static uint16 g_cpu_entry_s[4];
static uint8 mem[0x10000];
/* $80 is bank $00's mirror: one 64 KiB image serves both. */
static uint8 cpu_read8(CpuState *c, uint8 b, uint16 a) { (void)c; (void)b; return mem[a]; }
static void cpu_write8(CpuState *c, uint8 b, uint16 a, uint8 v) { (void)c; (void)b; mem[a] = v; }
static uint16 cpu_read16(CpuState *c, uint8 b, uint16 a) {
    return (uint16)(cpu_read8(c, b, a) | (cpu_read8(c, b, (uint16)(a + 1)) << 8)); }
#define cpu_read16_linear cpu_read16
static void cpu_write16(CpuState *c, uint8 b, uint16 a, uint16 v) {
    cpu_write8(c, b, a, (uint8)v); cpu_write8(c, b, (uint16)(a + 1), (uint8)(v >> 8)); }
static void cpu_mirrors_to_p(CpuState *c) {
    c->P = (uint8)((c->_flag_N << 7) | (c->_flag_V << 6) | (c->m_flag << 5) | (c->x_flag << 4) |
                   (c->_flag_D << 3) | (c->_flag_I << 2) | (c->_flag_Z << 1) | c->_flag_C); }
static void cpu_p_to_mirrors(CpuState *c) {
    c->_flag_N = c->P >> 7; c->_flag_V = (c->P >> 6) & 1; c->m_flag = (c->P >> 5) & 1;
    c->x_flag = (c->P >> 4) & 1; c->_flag_D = (c->P >> 3) & 1; c->_flag_I = (c->P >> 2) & 1;
    c->_flag_Z = (c->P >> 1) & 1; c->_flag_C = c->P & 1;
    if (c->x_flag) { c->X &= 0xFF; c->Y &= 0xFF; } }
#define cpu_read_a16(c) ((c)->A)
#define cpu_read_y16(c) ((c)->Y)
static void cpu_write_a_m(CpuState *c, uint16 v) {
    c->A = c->m_flag ? (uint16)((c->A & 0xFF00) | (v & 0xFF)) : v; }
static void cpu_write_y_x(CpuState *c, uint16 v) { c->Y = c->x_flag ? (v & 0xFF) : v; }
/* A handler: report what it was entered with. */
static RecompReturn entered(CpuState *c, unsigned pc) {
    cpu_mirrors_to_p(c);
    printf("%04X A=%04X X=%04X Y=%04X P=%02X S=%04X hrv=%d ", pc, c->A, c->X, c->Y, c->P,
           c->S, c->host_return_valid);
    for (int i = 0; i < 7; i++) printf("%02X", mem[(uint16)(c->D + i)]);
    printf("\n");
    return 0; }
'''


def _run(tmp_path, kind, form, cases):
    compiler = os.environ.get('CC') or ('C:/msys64/mingw64/bin/gcc.exe'
        if Path('C:/msys64/mingw64/bin/gcc.exe').is_file() else shutil.which('cc'))
    if not compiler:
        pytest.skip('C compiler required')
    rom, table, emitted = _emit(kind, form)
    source = PRELUDE + '\n'.join(
        f'static RecompReturn bank_00_{t:04X}_M1X1(CpuState *c) {{ return entered(c, 0x{t:X}); }}'
        for t in TARGETS) + '\n' + emitted
    source += 'static const uint8 rom[] = {' + ','.join(map(str, rom)) + '};\nint main(void) {\n'
    for index, y, d, pb in cases:
        source += f'''{{ memset(mem, 0xEE, sizeof mem); memcpy(mem + 0x8000, rom, sizeof rom);
  CpuState c = {{0}}; c.A = 0x{0x5500 | index:X}; c.X = 0x77; c.Y = {y}; c.D = {d}; c.PB = {pb};
  c.S = 0x1F0; c.P = 0x35; cpu_p_to_mirrors(&c); Site_M1X1(&c); }}\n'''
    source += 'printf("oob %d\\n", oob); return 0; }\n'
    c = tmp_path / 'site.c'
    c.write_text(source, encoding='utf-8')
    exe = tmp_path / ('site.exe' if os.name == 'nt' else 'site')
    build = subprocess.run([compiler, '-std=c11', '-O1', str(c), '-o', str(exe)],
                           capture_output=True, text=True)
    assert build.returncode == 0, build.stderr
    run = subprocess.run([str(exe)], check=True, capture_output=True, text=True)
    return table, run.stdout.splitlines()


@pytest.mark.parametrize('form', ['jsl', 'jml'])
@pytest.mark.parametrize('kind', ['short', 'long'])
def test_handler_sees_what_the_helper_leaves(tmp_path, kind, form):
    # Y at entry: zero, positive, negative. D moves the scratch bytes; PB $80
    # is the FastROM mirror, which the helper stores and reads the table from.
    cases = [(0, 0x00, 0, 0), (1, 0x12, 0, 0), (2, 0x9A, 0x40, 0x80)]
    table, lines = _run(tmp_path, kind, form, cases)
    expected = []
    for index, y, _d, pb in cases:
        target, last = TARGETS[index], table - 1       # last: the pulled PC
        # Carry set at entry is replaced by the helper's own ASL / ADC (0).
        p = 0x34 | (0x80 if y & 0x80 else 0) | (0x02 if y == 0 else 0)
        if kind == 'short':
            # $00-$01 target, $02 table bank, $03 saved Y; A = target.
            a = target
            scratch = [target & 0xFF, target >> 8, pb, y, 0xEE, 0xEE, 0xEE]
        else:
            # $00-$02 target, $03-$04 pulled PC high/bank, $05 saved Y;
            # A = the table word that starts at the target's high byte.
            a = target >> 8
            scratch = [target & 0xFF, target >> 8, 0x00, last >> 8, pb, y, 0xEE]
        expected.append(f'{target:04X} A={a:04X} X=0077 Y={y:04X} P={p:02X} S=01F0 hrv=0 '
                        + ''.join(f'{b:02X}' for b in scratch))
    assert lines == expected + ['oob 0']


@pytest.mark.parametrize('form', ['jsl', 'jml'])
def test_index_past_the_table_leaves_the_stack_balanced(tmp_path, form):
    _table, lines = _run(tmp_path, 'short', form, [(9, 0, 0, 0)])
    assert lines == ['oob 1']


def test_only_a_balanced_straight_line_helper_is_run_at_the_site():
    def body(code, m=1, x=1):
        return [i.mnem for i in dispatch_helper_body(
            make_lorom_bank0({HELPER: code}), 0, HELPER, m, x)]
    assert body(SHORT)[-1] == 'LDY' and len(body(SHORT)) == 14
    assert len(body(LONG)) == 19
    assert body(SHORT, x=0) == []                      # would pull four bytes
    assert body(SHORT[:-7] + SHORT[-5:]) == []         # leaves 16-bit registers
    assert body(b'\xF0\x00' + SHORT) == []             # a branch
    assert body(b'\x20\x00\x90' + SHORT) == []         # a call
