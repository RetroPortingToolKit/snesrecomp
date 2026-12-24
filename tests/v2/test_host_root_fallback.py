"""Interpreter fallback contract of HOST-CALLED roots (generated host aliases).

A host alias (I_RESET, I_NMI, ReadJoypadInputs ...) runs its interpreter tier
when native-source selection excluded the compiled body (a guarded image edit
touched its dependency chain: a translation, a Lua cartridge write, a ROM-hack
image). The fallback must keep the compiled body's own contract:

  * interrupt roots end at the RTI that consumes their frame;
  * other roots end at RTS/RTL past entry, OR where the compiled body hands
    control back to the host: arrival in a cfg exclude_range of the bank
    (SMW/Zelda's reset falling into the main loop the host drives) or a tail
    jump into an hle_func entry, whose registered body runs first (MMX's
    reset reaching its HLE'd scheduler stub).

Before this contract a reset handler interpreted straight into its infinite
main loop until the step cap. Everything here runs the REAL interpreter
(interp816.c + interp_bridge.c) through the generated alias text.
"""
import os
import pathlib
import subprocess

import pytest

from shared_mod_core import link_flags
from c_toolchain import find_c_compiler

_REPO = pathlib.Path(__file__).resolve().parents[2]

# bank $00 code, loaded at $00 and $80 (LoROM mirror).
_CODE = {
    # Reset root: REP #$30; LDX #$1FFF; TXS; SEP #$20; LDA #$42; STA $10;
    # JMP $8020 (the host-driven main loop: excluded, never compiled).
    0x8000: 'C2 30 A2 FF 1F 9A E2 20 A9 42 85 10 4C 20 80',
    0x8020: '80 FE',                         # BRA self: the asm main loop
    # Root tail-jumping into an hle_func entry ($8100 is the bridge fixture's
    # registered compiled body): LDA #$07; STA $11; JMP $8100.
    0x8040: 'A9 07 85 11 4C 00 81',
    # Ordinary host-called routine: LDA #$05; STA $12; RTS.
    0x8060: 'A9 05 85 12 60',
    # Root that CALLS into an excluded range and continues after it:
    # JSR $8080; LDA #$0B; STA $14; JMP $8020 (then the host's main loop).
    0x8070: '20 80 80 A9 0B 85 14 4C 20 80',
    # Excluded helper (asm the host never calls itself): LDA #$09; STA $13; RTS.
    0x8080: 'A9 09 85 13 60',
    # Interrupt handler inside an excluded range: LDA #$0C; STA $15; RTI.
    0x8090: 'A9 0C 85 15 40',
}

_MAIN = r'''
uint32 g_cpu_program_generation = 1;
/* Every slot excluded by the selection: the aliases must fall back. */
uint32 cpu_selected_variants(uint32 pc24, RecompReturn (*out[4])(CpuState *)) {
  (void)pc24; for (int i = 0; i < 4; ++i) out[i] = NULL; return g_cpu_program_generation;
}
static CpuState c;
static void load(void) {
{LOADS}
}
static void fresh(void) {
  memset(RAM, 0, MEMSZ); load();
  memset(&c, 0, sizeof c);
  c.S = 0x01FF; c.m_flag = 1; c.x_flag = 1; c.emulation = 0; c.ram = RAM; c.PB = 0;
  cpu_mirrors_to_p(&c);
  g_aot_called = 0;
}
{ALIASES}
/* The host takes an interrupt while a host root is interpreted (a hook, a
 * suspended guest): the handler's own run is not the root's frame, so it runs
 * to its RTI although its code lies in one of the root's exit ranges. */
void cpu_with_host_context(CpuState *cpu, void (*host)(void *), void *argument) { (void)cpu; host(argument); }
static uint16 handler_s;
static void handler(void *argument) {
  (void)argument;
  CpuState h = c;
  h.S = 0x0180; h.PB = 0;
  RAM[0x0181] = 0x30; RAM[0x0182] = 0x34; RAM[0x0183] = 0x12; RAM[0x0184] = 0;
  (void)interp_tier_dispatch_interrupt(&h, 0x008090);
  handler_s = h.S;
}
static void take_directly(CpuState *cpu, uint32 pc24) { (void)cpu; (void)pc24; handler(NULL); }
static void take_in_host_context(CpuState *cpu, uint32 pc24) {
  (void)pc24; interp_bridge_with_host_context(cpu, handler, NULL);
}
/* The host runs ANOTHER root while one is interpreted: each reports its own
 * exit, also when the outer one ends without any (its RTS). */
static uint32 nested_exit;
static void nested(void *argument) {
  (void)argument;
  CpuState h = c;
  h.S = 0x0180; h.PB = 0;
  ResetRoot(&h);
  nested_exit = interp_tier_host_root_exit_pc();
}
static void nest_directly(CpuState *cpu, uint32 pc24) { (void)cpu; (void)pc24; nested(NULL); }
static void nest_in_host_context(CpuState *cpu, uint32 pc24) {
  (void)pc24; interp_bridge_with_host_context(cpu, nested, NULL);
}
static void nested_case(const char *name, void (*take)(CpuState *, uint32)) {
  fresh(); nested_exit = 0; cpu_push_jsr_return_frame(&c);
  interp_bridge_set_pre_opcode_hook(0x008062, take);   /* STA $12, in OrdinaryRoot */
  OrdinaryRoot(&c);
  interp_bridge_remove_pre_opcode_hook(0x008062, take);
  printf("%s exit=%06X nested=%06X r12=%02X\n", name, (unsigned)interp_tier_host_root_exit_pc(),
         (unsigned)nested_exit, RAM[0x12]);
}
static jmp_buf abandoned;
static void abandon(CpuState *cpu, uint32 pc24) { (void)cpu; (void)pc24; longjmp(abandoned, 1); }
static void irq_case(const char *name, void (*take)(CpuState *, uint32)) {
  fresh(); handler_s = 0;
  interp_bridge_set_pre_opcode_hook(0x00800A, take);   /* STA $10, in the root */
  ResetRoot(&c);
  interp_bridge_remove_pre_opcode_hook(0x00800A, take);
  printf("%s exit=%06X r10=%02X r15=%02X handler_S=%04X\n", name,
         (unsigned)interp_tier_host_root_exit_pc(), RAM[0x10], RAM[0x15], handler_s);
}
int main(void) {
  RAM = malloc(MEMSZ);
  g_test_cart.type = CART_LOROM; g_test_snes.cart = &g_test_cart;
  fresh(); ResetRoot(&c);
  printf("reset exit=%06X S=%04X r10=%02X x=%u m=%u\n", (unsigned)interp_tier_host_root_exit_pc(),
         c.S, RAM[0x10], c.x_flag, c.m_flag);
  fresh(); c.PB = 0x80; ResetRootMirror(&c);
  printf("mirror exit=%06X r10=%02X\n", (unsigned)interp_tier_host_root_exit_pc(), RAM[0x10]);
  fresh(); HleTailRoot(&c);
  printf("hle exit=%06X r11=%02X aot=%d A=%04X\n", (unsigned)interp_tier_host_root_exit_pc(),
         RAM[0x11], g_aot_called, c.A);
  fresh(); CallingRoot(&c);
  printf("call exit=%06X r13=%02X r14=%02X S=%04X\n", (unsigned)interp_tier_host_root_exit_pc(),
         RAM[0x13], RAM[0x14], c.S);
  fresh(); cpu_push_jsr_return_frame(&c); { uint16 s0 = (uint16)(c.S + 2); OrdinaryRoot(&c);
  printf("ordinary exit=%06X r12=%02X balanced=%d\n", (unsigned)interp_tier_host_root_exit_pc(),
         RAM[0x12], c.S == s0); }
  /* The old contract for contrast: a plain dispatch of the reset root does
   * not stop at the main loop; it runs it until the step cap bails. */
  fresh(); (void)interp_tier_dispatch(&c, 0x008000);
  printf("plain exit=%06X r10=%02X\n", (unsigned)interp_tier_host_root_exit_pc(), RAM[0x10]);
  irq_case("irq", take_directly);
  irq_case("context", take_in_host_context);
  nested_case("nested", nest_directly);
  nested_case("nested-context", nest_in_host_context);
  /* A root the host abandons (RtlGuestScope) takes its exits with it: the next
   * ordinary dispatch, into one of those ranges, runs as ordinary code. */
  fresh();
  interp_bridge_set_pre_opcode_hook(0x00800A, abandon);
  if (!setjmp(abandoned)) ResetRoot(&c);
  interp_bridge_guest_scope_unwind();
  interp_bridge_remove_pre_opcode_hook(0x00800A, abandon);
  fresh(); cpu_push_jsr_return_frame(&c); (void)interp_tier_dispatch(&c, 0x008080);
  printf("abandoned r13=%02X\n", RAM[0x13]);
  return 0;
}
'''


def test_host_root_fallback_keeps_the_compiled_contract(tmp_path):
    from v2.emit_bank import emit_host_alias
    if not find_c_compiler():
        pytest.skip('C compiler required')
    exits = [(0x008020, 0x008030, False), (0x008100, 0x008101, True),
             (0x008080, 0x008090, False), (0x008090, 0x0080A0, False)]
    aliases = '\n'.join([
        emit_host_alias('ResetRoot', 0x008000, False, exits),
        emit_host_alias('ResetRootMirror', 0x808000, False, exits),
        emit_host_alias('HleTailRoot', 0x008040, False, exits),
        emit_host_alias('OrdinaryRoot', 0x008060, False, exits),
        emit_host_alias('CallingRoot', 0x008070, False, exits),
    ])
    # The generator gives an alias exits only when it is not an interrupt.
    assert 'interp_tier_dispatch_host_root' in aliases
    assert 'interp_tier_dispatch_interrupt' in emit_host_alias('I_NMI', 0x008000, True, ())
    assert 'interp_tier_dispatch(cpu, 0x008000u)' in emit_host_alias('Plain', 0x008000, False, ())
    bridge = (_REPO / 'tests' / 'interp816' / 'bridge_test.c').read_text(encoding='utf-8')
    prelude = bridge.split('static int g_fail = 0, g_check = 0;')[0]
    # The fixture's own refuses a host context; this test takes one.
    assert prelude.count('void cpu_with_host_context(') == 1
    prelude = prelude.replace('void cpu_with_host_context(', 'void fixture_host_context(')
    def c_bytes(code):
        return ''.join('\\x%02X' % b for b in bytes.fromhex(code))
    loads = '\n'.join(
        f'  for (unsigned b = 0; b < 2; ++b) memcpy(&RAM[((b ? 0x80u : 0u) << 16) | 0x{pc:04X}u], '
        f'"{c_bytes(code)}", {len(bytes.fromhex(code))});'
        for pc, code in _CODE.items())
    c_file = tmp_path / 'host_root_fallback.c'
    c_file.write_text('#include <setjmp.h>\n' + prelude + _MAIN.replace('{LOADS}', loads).replace('{ALIASES}', aliases),
                      encoding='utf-8')
    src = _REPO / 'runner' / 'src'
    import test_mod_hook as mh
    exe = mh._build(tmp_path, 'host_root_fallback', [
        c_file, src / 'snes' / 'interp816.c', src / 'snes' / 'interp_bridge.c',
        src / 'snes' / 'tier2_capture.c', src / 'sha256.c', src / 'snes' / 'cx4.c',
        *link_flags()],
        ('-DSNESRECOMP_TIER2_TEST=1',
         '-I' + str(_REPO / 'external/shared-cores/recomp-mod-core/include')))
    env = dict(os.environ, SNESRECOMP_TIER2_JOURNAL=str(tmp_path / 'j.jsonl'))
    run = subprocess.run([str(exe)], capture_output=True, text=True, cwd=tmp_path,
                         env=env, timeout=300)
    assert run.returncode == 0, run.stdout + run.stderr
    rows = {line.split(' ', 1)[0]: line for line in run.stdout.splitlines()}
    # Reset: ran its init, stopped on arrival at the excluded main loop, with
    # the stack and widths it set -- what the compiled body leaves the host.
    assert rows['reset'] == 'reset exit=008020 S=1FFF r10=42 x=0 m=1', rows['reset']
    assert rows['mirror'] == 'mirror exit=808020 r10=42', rows['mirror']
    # hle_func tail: the registered body ran (the fixture adds $0100 to A).
    assert rows['hle'] == 'hle exit=008100 r11=07 aot=1 A=0107', rows['hle']
    # Ordinary root: RTS past entry, frame consumed, no host exit involved.
    assert rows['ordinary'] == 'ordinary exit=000000 r12=05 balanced=1', rows['ordinary']
    # A JSR from the root into an excluded range is a call, not the root
    # handing control back: the helper runs and returns, the code after the
    # JSR runs, and the root exits only where its own frame reaches the host
    # loop (S back at entry).
    assert rows['call'] == 'call exit=008020 r13=09 r14=0B S=01FF', rows['call']
    # Without exits the reset root never reaches the host's loop boundary.
    assert rows['plain'] == 'plain exit=000000 r10=42', rows['plain']
    # An interrupt taken inside the root runs its handler to the RTI, then the
    # root goes on to its own exit -- also from a host context, which starts
    # the bridge's depth over.
    for name in ('irq', 'context'):
        assert rows[name] == f'{name} exit=008020 r10=42 r15=0C handler_S=0184', rows[name]
    for name in ('nested', 'nested-context'):
        assert rows[name] == f'{name} exit=000000 nested=008020 r12=05', rows[name]
    assert rows['abandoned'] == 'abandoned r13=09', rows['abandoned']
