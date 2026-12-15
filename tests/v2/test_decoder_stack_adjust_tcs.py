"""Pin v2 decoder: ``TSC; CLC; ADC #n; TCS`` discards a known frame.

FFMQ drops pushed argument blocks this way before PLD/PLP/RTS (for example
$00:DEB4 and $00:E648). Treating every TCS as an indeterminate height marked
those functions as unproven non-local returns, which blocked exit-width
inference for their callers. The local stack delta must move by the constant
instead. Mirrors ``tsc_adc_tcs_discards_a_known_frame`` in recompiler-rs.
"""
import pytest

from _helpers import make_lorom_bank0  # noqa: E402

from v2.decoder import decode_function, _return_stack_delta_states  # noqa: E402


def _frame(discard):
    return {
        0x8000: bytes([
            0xC2, 0x30,         # REP #$30
            0x0B,               # PHD
            0xF4, 0x34, 0x12,   # PEA $1234
            0xF4, 0x78, 0x56,   # PEA $5678
            *discard,           # TSC ; CLC (either order)
            0x69, 0x04, 0x00,   # ADC #$0004
            0x1B,               # TCS
            0x2B,               # PLD
            0x60,               # RTS at $8010
        ]),
    }


@pytest.mark.parametrize("discard,expected", [
    ((0x3B, 0x18), 0),      # TSC ; CLC
    ((0x18, 0x3B), 0),      # CLC ; TSC
    ((0x3B, 0xEA), None),   # TSC ; NOP -- carry unknown, height unproven
])
def test_tsc_adc_tcs_discards_a_known_frame(discard, expected):
    rom = make_lorom_bank0(_frame(discard))
    graph = decode_function(rom, bank=0, start=0x8000, entry_m=1, entry_x=1)
    assert _return_stack_delta_states(graph).get(0x008010) == {expected}
