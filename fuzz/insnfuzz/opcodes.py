"""The 65816 opcode map used by the single-instruction fuzzer.

One row per opcode: (mnemonic, mode). Operand length follows from the mode
(and from M/X for the two width-dependent immediates). The table is written
out in full here rather than borrowed from the recompiler's decoder, so a
decoder table mistake cannot hide itself from the fuzzer.

Source: WDC W65C816S datasheet, opcode matrix (table 5-4) and addressing
mode table (5-3).
"""

# Operand bytes per mode. imm_m / imm_x are resolved against M / X.
MODE_LEN = {
    'imp': 0, 'acc': 0,
    'imm_m': None, 'imm_x': None, 'imm8': 1,
    'dp': 1, 'dpx': 1, 'dpy': 1, 'ind': 1, 'indx': 1, 'indy': 1,
    'lind': 1, 'lindy': 1, 'sr': 1, 'sry': 1,
    'abs': 2, 'absx': 2, 'absy': 2, 'absind': 2, 'absindx': 2, 'abslind': 2,
    'long': 3, 'longx': 3,
    'rel8': 1, 'rel16': 2, 'bm': 2,
}

_ROWS = """
00 BRK imm8   01 ORA indx   02 COP imm8   03 ORA sr     04 TSB dp     05 ORA dp     06 ASL dp     07 ORA lind
08 PHP imp    09 ORA imm_m  0A ASL acc    0B PHD imp    0C TSB abs    0D ORA abs    0E ASL abs    0F ORA long
10 BPL rel8   11 ORA indy   12 ORA ind    13 ORA sry    14 TRB dp     15 ORA dpx    16 ASL dpx    17 ORA lindy
18 CLC imp    19 ORA absy   1A INC acc    1B TCS imp    1C TRB abs    1D ORA absx   1E ASL absx   1F ORA longx
20 JSR abs    21 AND indx   22 JSL long   23 AND sr     24 BIT dp     25 AND dp     26 ROL dp     27 AND lind
28 PLP imp    29 AND imm_m  2A ROL acc    2B PLD imp    2C BIT abs    2D AND abs    2E ROL abs    2F AND long
30 BMI rel8   31 AND indy   32 AND ind    33 AND sry    34 BIT dpx    35 AND dpx    36 ROL dpx    37 AND lindy
38 SEC imp    39 AND absy   3A DEC acc    3B TSC imp    3C BIT absx   3D AND absx   3E ROL absx   3F AND longx
40 RTI imp    41 EOR indx   42 WDM imm8   43 EOR sr     44 MVP bm     45 EOR dp     46 LSR dp     47 EOR lind
48 PHA imp    49 EOR imm_m  4A LSR acc    4B PHK imp    4C JMP abs    4D EOR abs    4E LSR abs    4F EOR long
50 BVC rel8   51 EOR indy   52 EOR ind    53 EOR sry    54 MVN bm     55 EOR dpx    56 LSR dpx    57 EOR lindy
58 CLI imp    59 EOR absy   5A PHY imp    5B TCD imp    5C JML long   5D EOR absx   5E LSR absx   5F EOR longx
60 RTS imp    61 ADC indx   62 PER rel16  63 ADC sr     64 STZ dp     65 ADC dp     66 ROR dp     67 ADC lind
68 PLA imp    69 ADC imm_m  6A ROR acc    6B RTL imp    6C JMP absind 6D ADC abs    6E ROR abs    6F ADC long
70 BVS rel8   71 ADC indy   72 ADC ind    73 ADC sry    74 STZ dpx    75 ADC dpx    76 ROR dpx    77 ADC lindy
78 SEI imp    79 ADC absy   7A PLY imp    7B TDC imp    7C JMP absindx 7D ADC absx  7E ROR absx   7F ADC longx
80 BRA rel8   81 STA indx   82 BRL rel16  83 STA sr     84 STY dp     85 STA dp     86 STX dp     87 STA lind
88 DEY imp    89 BIT imm_m  8A TXA imp    8B PHB imp    8C STY abs    8D STA abs    8E STX abs    8F STA long
90 BCC rel8   91 STA indy   92 STA ind    93 STA sry    94 STY dpx    95 STA dpx    96 STX dpy    97 STA lindy
98 TYA imp    99 STA absy   9A TXS imp    9B TXY imp    9C STZ abs    9D STA absx   9E STZ absx   9F STA longx
A0 LDY imm_x  A1 LDA indx   A2 LDX imm_x  A3 LDA sr     A4 LDY dp     A5 LDA dp     A6 LDX dp     A7 LDA lind
A8 TAY imp    A9 LDA imm_m  AA TAX imp    AB PLB imp    AC LDY abs    AD LDA abs    AE LDX abs    AF LDA long
B0 BCS rel8   B1 LDA indy   B2 LDA ind    B3 LDA sry    B4 LDY dpx    B5 LDA dpx    B6 LDX dpy    B7 LDA lindy
B8 CLV imp    B9 LDA absy   BA TSX imp    BB TYX imp    BC LDY absx   BD LDA absx   BE LDX absy   BF LDA longx
C0 CPY imm_x  C1 CMP indx   C2 REP imm8   C3 CMP sr     C4 CPY dp     C5 CMP dp     C6 DEC dp     C7 CMP lind
C8 INY imp    C9 CMP imm_m  CA DEX imp    CB WAI imp    CC CPY abs    CD CMP abs    CE DEC abs    CF CMP long
D0 BNE rel8   D1 CMP indy   D2 CMP ind    D3 CMP sry    D4 PEI dp     D5 CMP dpx    D6 DEC dpx    D7 CMP lindy
D8 CLD imp    D9 CMP absy   DA PHX imp    DB STP imp    DC JML abslind DD CMP absx  DE DEC absx   DF CMP longx
E0 CPX imm_x  E1 SBC indx   E2 SEP imm8   E3 SBC sr     E4 CPX dp     E5 SBC dp     E6 INC dp     E7 SBC lind
E8 INX imp    E9 SBC imm_m  EA NOP imp    EB XBA imp    EC CPX abs    ED SBC abs    EE INC abs    EF SBC long
F0 BEQ rel8   F1 SBC indy   F2 SBC ind    F3 SBC sry    F4 PEA abs    F5 SBC dpx    F6 INC dpx    F7 SBC lindy
F8 SED imp    F9 SBC absy   FA PLX imp    FB XCE imp    FC JSR absindx FD SBC absx  FE INC absx   FF SBC longx
"""

OPCODES = {}
for _line in _ROWS.strip().splitlines():
    _tok = _line.split()
    for _i in range(0, len(_tok), 3):
        OPCODES[int(_tok[_i], 16)] = (_tok[_i + 1], _tok[_i + 2])
assert len(OPCODES) == 256, len(OPCODES)

# Opcodes the fuzzer does not generate, and why. Everything else (247 of
# 256) is generated; control transfers get a landing block (see gen.py).
EXCLUDED = {
    0x00: 'BRK: vectors through $FFE6/$FFFE; generated code hands it to the '
          'interpreter tier (docs/BRK_RTI.md), so there is no translation to test',
    0x02: 'COP: vectors through $FFE4/$FFF4; not translated (interpreter tier)',
    0xCB: 'WAI: halts until an interrupt; no interrupt source in a single-'
          'instruction run, generated code falls back to the interpreter',
    0xDB: 'STP: halts the CPU; generated code falls back to the interpreter',
    0x6C: 'JMP (abs): computed target needs a cfg dispatch table; generated '
          'code hands it to the interpreter tier',
    0x7C: 'JMP (abs,X): computed target needs a cfg dispatch table',
    0xDC: 'JML [abs]: computed long target needs a cfg dispatch table',
    0xFC: 'JSR (abs,X): indirect call is suppressed without an '
          'indirect_call_table authorisation in cfg',
    0x5C: 'JML long: lowered as a transfer to a cfg-named function even '
          'within the bank; a lone emit_function has no name for the target '
          'and drops it (cpu_unresolved_abandon_balanced)',
}

BRANCH8 = {0x10, 0x30, 0x50, 0x70, 0x80, 0x90, 0xB0, 0xD0, 0xF0}
RETURNS = {0x60, 0x6B, 0x40}
CALLS = {0x20, 0x22}


def operand_len(op, m, x):
    mode = OPCODES[op][1]
    if mode == 'imm_m':
        return 1 if m else 2
    if mode == 'imm_x':
        return 1 if x else 2
    return MODE_LEN[mode]
