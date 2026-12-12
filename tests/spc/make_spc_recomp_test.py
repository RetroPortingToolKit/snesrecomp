#!/usr/bin/env python3
"""Regenerate tests/spc/spc_recomp_test_gen.c: a small synthetic SPC700 sound
program and its tools/spcrecomp translation, for spc_recomp_test.c.

    python tests/spc/make_spc_recomp_test.py          # rewrite the file
    python tests/spc/make_spc_recomp_test.py --check  # fail if it is stale

The program is test code written for this file, not retail audio data. It
answers CPU port writes, reads a timer, writes the S-DSP, calls a subroutine
that rewrites one of its own instructions' operand, jumps through a table and
uses the word and stack instructions.
"""
import pathlib
import sys

HERE = pathlib.Path(__file__).resolve().parent
ROOT = HERE.parent.parent
sys.path.insert(0, str(ROOT / "tools" / "spcrecomp"))
import spcrecomp as sr  # noqa: E402

ORG = 0x0400
OUT = HERE / "spc_recomp_test_gen.c"

# (label, bytes) with symbolic operands: ("rel", label), ("abs", label), ("absp1", label)
PROGRAM = [
    ("start", [0xCD, 0xEF]),              # mov x,#$ef
    (None, [0xBD]),                       # mov sp,x
    (None, [0x8F, 0x31, 0xF1]),           # mov $f1,#$31  timer 0 on, clear ports, IPL ROM off
    (None, [0x8F, 0x10, 0xFA]),           # mov $fa,#$10
    (None, [0x8F, 0x00, 0x10]),           # mov $10,#0
    (None, [0x8F, 0x05, 0x11]),           # mov $11,#5
    ("loop", [0xE4, 0xF4]),               # mov a,$f4
    (None, [0xC4, 0xF4]),                 # mov $f4,a
    (None, [0xEB, 0xF5]),                 # mov y,$f5
    (None, [0xCB, 0xF5]),                 # mov $f5,y
    (None, [0xE4, 0xFD]),                 # mov a,$fd
    (None, [0x60]),                       # clrc
    (None, [0x84, 0x10]),                 # adc a,$10
    (None, [0xC4, 0x10]),                 # mov $10,a
    (None, [0x8F, 0x0C, 0xF2]),           # mov $f2,#$0c   (main volume left)
    (None, [0xC4, 0xF3]),                 # mov $f3,a
    (None, [0x3F, ("abs", "sub")]),       # call sub
    (None, [0xE4, 0x11]),                 # mov a,$11
    (None, [0x28, 0x01]),                 # and a,#1
    (None, [0x1C]),                       # asl a
    (None, [0x5D]),                       # mov x,a
    (None, [0x1F, ("abs", "table")]),     # jmp [!table+x]
    ("t0", [0xAB, 0x13]),                 # inc $13
    (None, [0x2F, ("rel", "join")]),      # bra join
    ("t1", [0x8B, 0x13]),                 # dec $13
    ("join", [0xBA, 0x10]),               # movw ya,$10
    (None, [0x7A, 0x12]),                 # addw ya,$12
    (None, [0xDA, 0x14]),                 # movw $14,ya
    (None, [0x6E, 0x11, ("rel", "loop")]),  # dbnz $11,loop
    (None, [0x8F, 0x05, 0x11]),           # mov $11,#5
    (None, [0x2F, ("rel", "loop")]),      # bra loop
    ("sub", [0xAB, 0x12]),                # inc $12
    (None, [0xE4, 0x12]),                 # mov a,$12
    (None, [0xC5, ("absp1", "smc")]),     # mov smc+1,a   (rewrites the next immediate)
    ("smc", [0x8D, 0x00]),                # mov y,#0
    (None, [0xCB, 0x16]),                 # mov $16,y
    (None, [0x2D]),                       # push a
    (None, [0xCE]),                       # pop x
    (None, [0x6F]),                       # ret
]
DATA = [("table", [("abs", "t0"), ("abs", "t1")])]


def assemble():
    labels, pc, starts = {}, ORG, []
    for lab, bs in PROGRAM + DATA:
        if lab:
            labels[lab] = pc
        pc += sum(2 if isinstance(b, tuple) and b[0] != "rel" else 1 for b in bs)
    out, pc = bytearray(), ORG
    for i, (lab, bs) in enumerate(PROGRAM + DATA):
        if i < len(PROGRAM):
            starts.append(pc)
        size = sum(2 if isinstance(b, tuple) and b[0] != "rel" else 1 for b in bs)
        for b in bs:
            if not isinstance(b, tuple):
                out.append(b)
            elif b[0] == "rel":
                d = labels[b[1]] - (pc + size)
                assert -128 <= d < 128
                out.append(d & 0xff)
            else:
                v = labels[b[1]] + (1 if b[0] == "absp1" else 0)
                out += bytes([v & 0xff, v >> 8])
        pc += size
    return bytes(out), starts


def generate():
    prog, starts = assemble()
    padded = prog + b"\0\0\0"
    variants = {pc: [padded[pc - ORG:pc - ORG + 3]] for pc in starts}
    arr = ", ".join("0x%02x" % b for b in prog)
    prologue = ("/* Test program: tests/spc/make_spc_recomp_test.py. */\n"
                "const unsigned short spcr_test_org = 0x%04x;\n"
                "const unsigned spcr_test_size = %d;\n"
                "const unsigned char spcr_test_program[] = { %s };\n" % (ORG, len(prog), arr))
    tmp = OUT.with_suffix(".tmp")
    sr.write_c(tmp, variants, [("spc_recomp_test program", len(starts))], prologue)
    text = tmp.read_text()
    tmp.unlink()
    return text


def main():
    text = generate()
    if "--check" in sys.argv:
        if OUT.read_text() != text:
            sys.exit("%s is stale: run python tests/spc/make_spc_recomp_test.py" % OUT)
        print("up to date")
        return
    OUT.write_text(text)
    print("wrote", OUT)


if __name__ == "__main__":
    main()
