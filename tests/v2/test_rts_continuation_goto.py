"""Pushed-continuation RTS gotos, saved-stack restores and longjmp slots.

An RTS that pops a word its own function pushed (PEA <cont-1>, or a cfg
`rtsstack` PHA) is a local goto to the popped value + 1, not a return. The
decoder proves which RTSes do that with a value-set analysis over abstract
stack locations (Balakrishnan & Reps, CC 2004) and re-decodes them as gotos.
Peer tests: recompiler-rs/src/decoder.rs.
"""
from _helpers import make_lorom_bank0  # noqa: E402

from v2.decoder import (  # noqa: E402
    analyze_function_exit_mx,
    clear_decode_cache,
    decode_function,
    function_exit_mx_equation,
    set_active_longjmp_slots,
)
from v2.emit_function import emit_function  # noqa: E402

NONLOCAL = (0xFFFFFFFF, 0, 0)


def _insn_at(graph, pc24):
    found = [di for di in graph.insns.values()
             if (di.insn.addr & 0xFFFFFF) == pc24]
    assert len(found) == 1, found
    return found[0]


def _pea_continuation_rom():
    return make_lorom_bank0({
        0x8000: bytes([
            0xF4, 0x05, 0x80,  # PEA $8005  ; continuation $8006
            0x60,              # RTS        ; local goto, not a return
            0x00, 0x00,        # never executed
            0xC2, 0x20,        # $8006: REP #$20
            0x60,              # RTS        ; the real return
        ]),
    })


def test_pea_rts_is_a_local_goto():
    clear_decode_cache()
    graph = decode_function(_pea_continuation_rom(), 0, 0x8000, 1, 1)
    goto = _insn_at(graph, 0x008003)
    assert goto.insn.dispatch_rts_pop
    assert goto.insn.dispatch_local_goto
    assert list(goto.insn.dispatch_entries) == [0x008006]
    assert [k.pc for k in goto.successors] == [0x008006]
    # The goto is not an exit; the only return is the one after REP #$20.
    assert analyze_function_exit_mx(graph) == (0, 1)
    local_modes, dependencies = function_exit_mx_equation(graph)
    assert local_modes == {(0, 1)}
    assert NONLOCAL not in dependencies


def test_pea_rts_goto_emits_pop_and_value_switch():
    clear_decode_cache()
    src = emit_function(rom=_pea_continuation_rom(), bank=0, start=0x8000,
                        entry_m=1, entry_x=1, func_name='PeaGoto')
    assert 'RTS pops this function' in src
    assert 'case 0x8006: goto L_8006_M1X1;' in src
    # Anything else the stack held goes to the interpreter, not a drop.
    assert 'interp_tier_dispatch_tail(cpu, ((uint32)cpu->PB << 16) | _target' in src


def test_two_pea_synthetic_call_becomes_two_gotos():
    # PEA <ret-1>; PEA <callee-1>; RTS calls the callee with <ret> as its
    # return address. Both words are constants, so both RTSes are gotos.
    rom = make_lorom_bank0({
        0x8000: bytes([
            0xF4, 0x06, 0x80,  # PEA $8006 ; return to $8007
            0xF4, 0x0A, 0x80,  # PEA $800A ; call $800B
            0x60,              # $8006: RTS ; goto $800B
            0xC2, 0x20,        # $8007: REP #$20
            0x60,              # RTS ; the real return
            0x00,
            0x60,              # $800B: callee RTS ; goto $8007
        ]),
    })
    clear_decode_cache()
    graph = decode_function(rom, 0, 0x8000, 1, 1)
    assert list(_insn_at(graph, 0x008006).insn.dispatch_entries) == [0x00800B]
    assert list(_insn_at(graph, 0x00800B).insn.dispatch_entries) == [0x008007]
    assert analyze_function_exit_mx(graph) == (0, 1)


def test_unknown_pushed_word_stays_an_unproven_return():
    # PHA of a computed value: nothing proves what the RTS pops.
    rom = make_lorom_bank0({
        0x8000: bytes([
            0xC2, 0x20,        # REP #$20
            0xAD, 0x00, 0x02,  # LDA $0200
            0x48,              # PHA
            0x60,              # RTS
        ]),
    })
    clear_decode_cache()
    graph = decode_function(rom, 0, 0x8000, 1, 1)
    assert not _insn_at(graph, 0x008006).insn.dispatch_rts_pop
    assert NONLOCAL in function_exit_mx_equation(graph)[1]


def test_rtsstack_pha_names_its_pushed_continuations():
    rom = make_lorom_bank0({
        0x8000: bytes([
            0xC2, 0x20,        # REP #$20
            0xAD, 0x00, 0x02,  # LDA $0200  ; target-1, from RAM
            0x48,              # PHA        ; cfg rtsstack: $800C or $800E
            0xE2, 0x20,        # SEP #$20
            0x60,              # RTS
            0x00, 0x00, 0x00,
            0x60,              # $800C: RTS
            0x00,
            0x60,              # $800E: RTS
        ]),
    })
    site = {0x008005: {'site_pc16': 0x8005, 'count': 2, 'idx_reg': 'X',
                       'table_bases': (), 'rts_stack': True,
                       'pointer_match': False,
                       'targets': (0x00800C, 0x00800E)}}
    clear_decode_cache()
    graph = decode_function(rom, 0, 0x8000, 1, 1, indirect_dispatch=site)
    assert tuple(_insn_at(graph, 0x008005).insn.rts_push_targets) == (
        0x00800C, 0x00800E)
    goto = _insn_at(graph, 0x008008)
    assert goto.insn.dispatch_rts_pop
    assert sorted(goto.insn.dispatch_entries) == [0x00800C, 0x00800E]
    assert analyze_function_exit_mx(graph) == (1, 1)


def test_goto_routes_each_stack_only_to_its_own_target():
    # Two paths reach one RTS with different continuations on top, at
    # different heights: path A has an extra word under its continuation.
    # The goto routes each stack only to the target its own word names, so
    # $8019 never sees path A's leftover word and both final RTSes are
    # balanced returns. Without routing, $8019 would be reached at height 2
    # and read as a return into a frame this function pushed.
    rom = make_lorom_bank0({
        0x8000: bytes([
            0xC2, 0x30,        # REP #$30
            0xAD, 0x00, 0x02,  # LDA $0200
            0xF0, 0x08,        # BEQ $800F
            0x48,              # PHA        ; path A: extra word
            0xF4, 0x15, 0x80,  # PEA $8015  ; continuation $8016
            0x4C, 0x12, 0x80,  # JMP $8012
            0x00,
            0xF4, 0x18, 0x80,  # $800F: PEA $8018 ; path B: continuation $8019
            0x60,              # $8012: RTS ; joined goto
            0x00, 0x00, 0x00,
            0x68,              # $8016: PLA (path A drops its extra word)
            0x60,              # $8017: RTS
            0x00,
            0x60,              # $8019: RTS
        ]),
    })
    clear_decode_cache()
    graph = decode_function(rom, 0, 0x8000, 1, 1)
    goto = _insn_at(graph, 0x008012)
    assert goto.insn.dispatch_rts_pop
    assert sorted(goto.insn.dispatch_entries) == [0x008016, 0x008019]
    local_modes, dependencies = function_exit_mx_equation(graph)
    assert local_modes == {(0, 0)}
    assert NONLOCAL not in dependencies


def test_rts_goto_stays_compiled_under_region_pacing():
    # Region pacing sends pointer dispatches to the interpreter, but an RTS
    # goto makes only a plain RTS's two-byte stack pull.
    clear_decode_cache()
    src = emit_function(rom=_pea_continuation_rom(), bank=0, start=0x8000,
                        entry_m=1, entry_x=1, func_name='PeaGotoPaced',
                        instruction_blocks=True, region_paced=True)
    assert 'case 0x8006: goto L_8006_M1X1;' in src
    assert 'cpu_read16_paced(cpu, 0x00, cpu->S)' in src
    assert 'unmodeled region-paced instruction' not in src


def test_saved_stack_restore_across_phb_plb():
    # TSC; STA $0105 ... LDA $0105; TCS restores S. The window changes DB with
    # PLB, but only by putting back the byte its own PHB pushed, so the slot
    # still addresses what the save wrote.
    rom = make_lorom_bank0({
        0x8000: bytes([
            0xC2, 0x20,        # REP #$20
            0x3B,              # TSC
            0x8D, 0x05, 0x01,  # STA $0105
            0xF4, 0x00, 0x00,  # PEA $0000 ; left on the stack
            0x8B,              # PHB
            0xAB,              # PLB
            0xAD, 0x05, 0x01,  # LDA $0105
            0x1B,              # TCS       ; back to the saved height
            0x60,              # RTS
        ]),
    })
    clear_decode_cache()
    graph = decode_function(rom, 0, 0x8000, 1, 1)
    assert analyze_function_exit_mx(graph) == (0, 1)


def test_saved_stack_restore_refused_when_plb_changes_db():
    # Same shape, but PLB pops a byte the window never recorded: DB may now
    # differ, so `LDA $0105` may read another bank's byte.
    rom = make_lorom_bank0({
        0x8000: bytes([
            0xC2, 0x20,        # REP #$20
            0x3B,              # TSC
            0x8D, 0x05, 0x01,  # STA $0105
            0xF4, 0x00, 0x00,  # PEA $0000
            0xAB,              # PLB       ; DB := a pushed constant byte
            0xAD, 0x05, 0x01,  # LDA $0105
            0x1B,              # TCS
            0x60,              # RTS
        ]),
    })
    clear_decode_cache()
    graph = decode_function(rom, 0, 0x8000, 1, 1)
    assert analyze_function_exit_mx(graph) == (None, None)


def test_longjmp_slot_tcs_returns_to_an_outer_frame():
    rom = make_lorom_bank0({
        0x8000: bytes([
            0xC2, 0x20,        # REP #$20
            0xAD, 0x05, 0x01,  # LDA $0105 ; S saved by an enclosing frame
            0x1B,              # TCS
            0x6B,              # RTL       ; returns for that frame
        ]),
    })
    try:
        set_active_longjmp_slots(())
        graph = decode_function(rom, 0, 0x8000, 1, 1)
        assert NONLOCAL in function_exit_mx_equation(graph)[1]

        set_active_longjmp_slots({0x0105})
        graph = decode_function(rom, 0, 0x8000, 1, 1)
        assert _insn_at(graph, 0x008005).insn.longjmp_restore
        local_modes, dependencies = function_exit_mx_equation(graph)
        # The RTL is an outer caller's return, not an exit of this variant.
        assert local_modes == set()
        assert NONLOCAL not in dependencies
    finally:
        set_active_longjmp_slots(())
