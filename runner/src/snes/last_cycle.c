/* The length of a 65816 instruction's last bus cycle, for the beam frame
 * driver's NMI recognition (beam_frame_driver.c): the NMI is taken after an
 * instruction only if that instruction starts a cycle at V=225 H=6 or later
 * (MesenCE SnesCpu::DetectNmiSignalEdge).
 *
 * The last cycle is an internal operation (6 master clocks), a code fetch, a
 * stack access or the instruction's last data access (the region's speed: 6
 * for I/O and FastROM, 8 for WRAM and SlowROM, 12 for the joypad ports).
 * Called after the instruction ran, with the registers it left: an index or D
 * that the instruction itself changed is not undone, which can only matter for
 * the region of an indexed or direct-page address. */
#include "snes/last_cycle.h"

#include "common_cpu_infra.h"
#include "cpu_state.h"
#include "snes/snes.h"

extern CpuState g_cpu;

enum Mode {
  IO,    /* internal operation last: implied, accumulator, transfers, REP/SEP, XBA, BRA/BRL, RTS, MVN/MVP, WAI/STP */
  IMM,   /* operand fetch last: immediate (a 16-bit one ends one byte later), WDM, JMP abs, JML long */
  PUSH,  /* stack write last, at the stack pointer the instruction left plus 1 */
  PULL,  /* stack read last, at the stack pointer the instruction left: pulls, RTI, RTL */
  VEC,   /* BRK/COP: the vector read from bank $00 */
  BR,    /* conditional branch: internal when taken, the operand fetch when not */
  DP, DPX, DPY, DPI, DPIX, DPIY, DPIL, DPILY, ABS, ABSX, ABSY, LONG, LONGX, SR, SRIY,
  JMPI,  /* JMP (abs): the pointer's high byte read from bank $00 */
  JMPIL, /* JML [abs]: the pointer's bank byte read from bank $00 */
  JMPIX, /* JMP (abs,X) / JSR (abs,X): the pointer's high byte read from the program bank */
};

/* How wide the instruction's data access is. Immediate and memory operands of the accumulator operations follow M,
 * the index register ones X. A 16-bit read or write ends on the high byte; a 16-bit read-modify-write ends on
 * the low byte (it writes the high byte first). */
enum Width { W8, WM, WX };

typedef struct { uint8_t mode, width, rmw; } Op;

static Op decode(uint8_t op) {
  Op o = {IO, W8, 0};
  switch (op) {
    case 0x00: case 0x02: o.mode = VEC; return o;
    /* pushes: PHP PHD PHK PHA PHB PHX PHY, JSR JSL PEA PEI PER */
    case 0x08: case 0x0B: case 0x20: case 0x22: case 0x48: case 0x4B: case 0x5A: case 0x62: case 0x8B: case 0xD4:
    case 0xDA: case 0xF4: o.mode = PUSH; return o;
    /* pulls: PLP PLD PLA PLB PLX PLY, RTI RTL */
    case 0x28: case 0x2B: case 0x40: case 0x68: case 0x6B: case 0x7A: case 0xAB: case 0xFA: o.mode = PULL; return o;
    case 0x10: case 0x30: case 0x50: case 0x70: case 0x90: case 0xB0: case 0xD0: case 0xF0: o.mode = BR; return o;
    case 0x09: case 0x29: case 0x49: case 0x69: case 0x89: case 0xA9: case 0xC9: case 0xE9: o.mode = IMM; o.width = WM; return o;
    case 0xA0: case 0xA2: case 0xC0: case 0xE0: o.mode = IMM; o.width = WX; return o;
    case 0x42: case 0x4C: case 0x5C: o.mode = IMM; return o;
    case 0x6C: o.mode = JMPI; return o;
    case 0xDC: o.mode = JMPIL; return o;
    case 0x7C: case 0xFC: o.mode = JMPIX; return o;
    /* index register loads, stores and compares */
    case 0x84: case 0xA4: case 0xC4: case 0xE4: o.mode = DP; o.width = WX; return o;
    case 0x86: case 0xA6: o.mode = DP; o.width = WX; return o;
    case 0x94: case 0xB4: o.mode = DPX; o.width = WX; return o;
    case 0x96: case 0xB6: o.mode = DPY; o.width = WX; return o;
    case 0x8C: case 0x8E: case 0xAC: case 0xAE: case 0xCC: case 0xEC: o.mode = ABS; o.width = WX; return o;
    case 0xBC: o.mode = ABSX; o.width = WX; return o;
    case 0xBE: o.mode = ABSY; o.width = WX; return o;
    /* STZ, BIT, TSB, TRB */
    case 0x64: o.mode = DP; o.width = WM; return o;
    case 0x74: o.mode = DPX; o.width = WM; return o;
    case 0x9C: o.mode = ABS; o.width = WM; return o;
    case 0x9E: o.mode = ABSX; o.width = WM; return o;
    case 0x24: o.mode = DP; o.width = WM; return o;
    case 0x34: o.mode = DPX; o.width = WM; return o;
    case 0x2C: o.mode = ABS; o.width = WM; return o;
    case 0x3C: o.mode = ABSX; o.width = WM; return o;
    case 0x04: case 0x14: o.mode = DP; o.width = WM; o.rmw = 1; return o;
    case 0x0C: case 0x1C: o.mode = ABS; o.width = WM; o.rmw = 1; return o;
  }
  const uint8_t lo = op & 0x0F, odd_row = (op >> 4) & 1;
  switch (lo) {
    case 0x1: o.mode = odd_row ? DPIY : DPIX; o.width = WM; return o;
    case 0x2: if (odd_row) { o.mode = DPI; o.width = WM; } return o;   /* even rows: COP/JSL/WDM/PER/BRL/REP/SEP, above or internal */
    case 0x3: o.mode = odd_row ? SRIY : SR; o.width = WM; return o;
    case 0x5: o.mode = odd_row ? DPX : DP; o.width = WM; return o;
    case 0x6:
      o.mode = odd_row ? DPX : DP; o.width = WM;
      o.rmw = op < 0x80 || op >= 0xC0;   /* ASL ROL LSR ROR, DEC INC; 86 96 A6 B6 are STX/LDX (above) */
      return o;
    case 0x7: o.mode = odd_row ? DPILY : DPIL; o.width = WM; return o;
    case 0x9: o.mode = odd_row ? ABSY : IMM; o.width = WM; return o;   /* IMM here: the immediates above */
    case 0xD: o.mode = odd_row ? ABSX : ABS; o.width = WM; return o;
    case 0xE:
      o.mode = odd_row ? ABSX : ABS; o.width = WM;
      o.rmw = op < 0x80 || op >= 0xC0;   /* 8E AE CE... STX LDX are above; 9E is STZ */
      return o;
    case 0xF: o.mode = odd_row ? LONGX : LONG; o.width = WM; return o;
    default: return o;
  }
}

/* WSEL region speed of one bus access. */
static unsigned speed(uint32_t bank, uint32_t addr) {
  bank &= 0xFF;
  addr &= 0xFFFF;
  if (bank >= 0x7E && bank <= 0x7F) return 8;
  if (bank & 0x40) return (bank & 0x80) && g_memsel ? 6 : 8;
  if (addr < 0x2000) return 8;
  if (addr < 0x4000) return 6;
  if (addr < 0x4200) return 12;
  if (addr < 0x6000) return 6;
  if (addr < 0x8000) return 8;
  return (bank & 0x80) && g_memsel ? 6 : 8;
}
static unsigned speed24(uint32_t a) { return speed(a >> 16, a); }

/* A read with no side effect: I/O registers (some clear on read) count as 0. */
static uint8_t peek(uint32_t bank, uint32_t addr) {
  bank &= 0xFF;
  addr &= 0xFFFF;
  if (!(bank & 0x40) && addr >= 0x2000 && addr < 0x6000) return 0;
  return snes_read(g_snes, (bank << 16) | addr);
}
static uint32_t peek16(uint32_t bank, uint32_t addr) { return peek(bank, addr) | (uint32_t)peek(bank, addr + 1) << 8; }

/* A direct page access of bsnes readDirect: within the page in emulation mode with D's low byte clear. */
static uint32_t dp_addr(uint32_t d, uint32_t off) {
  return g_cpu.emulation && !(d & 0xFF) ? (d | (off & 0xFF)) & 0xFFFF : (d + off) & 0xFFFF;
}

static bool branch_taken(uint8_t op) {
  switch (op) {
    case 0x10: return !g_cpu._flag_N;
    case 0x30: return g_cpu._flag_N;
    case 0x50: return !g_cpu._flag_V;
    case 0x70: return g_cpu._flag_V;
    case 0x90: return !g_cpu._flag_C;
    case 0xB0: return g_cpu._flag_C;
    case 0xD0: return !g_cpu._flag_Z;
    default:   return g_cpu._flag_Z;   /* F0 BEQ */
  }
}

unsigned snes_last_cycle_clocks(uint32_t pc24, uint32_t next_pc24) {
  (void)next_pc24;
  const uint32_t pb = pc24 >> 16, pc = pc24 & 0xFFFF;
  const uint8_t opc = peek(pb, pc);
  const Op op = decode(opc);
  const uint32_t o8 = peek(pb, pc + 1), o16 = peek16(pb, pc + 1), o24 = o16 | (uint32_t)peek(pb, pc + 3) << 16;
  const uint32_t d = g_cpu.D, db = g_cpu.DB, x = g_cpu.X, y = g_cpu.Y, s = g_cpu.S;
  const bool wide = op.width == WM ? !g_cpu.m_flag : op.width == WX ? !g_cpu.x_flag : false;
  /* 16-bit data ends one byte on, except a read-modify-write (low byte written last). */
  const uint32_t hi = wide && !op.rmw ? 1u : 0u;
  switch (op.mode) {
    case IO: return 6;
    case IMM: {
      /* the last operand byte: 1, 2 (16-bit immediate, JMP abs) or 3 (JML long) after the opcode */
      const uint32_t n = opc == 0x5C ? 3u : opc == 0x4C ? 2u : 1u + hi;
      return speed(pb, pc + n);
    }
    case PUSH: return g_cpu.emulation ? 8 : speed(0, s + 1);
    case PULL: return g_cpu.emulation ? 8 : speed(0, s);
    case VEC: return speed(0, 0xFFE7);
    case BR: return branch_taken(opc) ? 6 : speed(pb, pc + 1);
    case DP: return speed(0, dp_addr(d, o8 + hi));
    case DPX: return speed(0, dp_addr(d, o8 + x + hi));
    case DPY: return speed(0, dp_addr(d, o8 + y + hi));
    case DPI: return speed24((db << 16) + peek16(0, dp_addr(d, o8)) + hi);
    case DPIX: return speed24((db << 16) + peek16(0, dp_addr(d, o8 + x)) + hi);
    case DPIY: return speed24((db << 16) + peek16(0, dp_addr(d, o8)) + y + hi);
    case DPIL: return speed24((peek(0, (d + o8 + 2) & 0xFFFF) << 16 | peek16(0, (d + o8) & 0xFFFF)) + hi);
    case DPILY: return speed24((peek(0, (d + o8 + 2) & 0xFFFF) << 16 | peek16(0, (d + o8) & 0xFFFF)) + y + hi);
    case ABS: return speed24((db << 16) + o16 + hi);
    case ABSX: return speed24((db << 16) + o16 + x + hi);
    case ABSY: return speed24((db << 16) + o16 + y + hi);
    case LONG: return speed24(o24 + hi);
    case LONGX: return speed24(o24 + x + hi);
    case SR: return speed(0, s + o8 + hi);
    case SRIY: return speed24((db << 16) + peek16(0, (s + o8) & 0xFFFF) + y + hi);
    case JMPI: return speed(0, o16 + 1);
    case JMPIL: return speed(0, o16 + 2);
    case JMPIX: return speed(pb, o16 + x + 1);
  }
  return 6;
}

bool snes_idle_cycle_reads_for_interrupt(uint32_t pc24) {
  switch (peek(pc24 >> 16, pc24 & 0xFFFF)) {
    case 0x18: case 0xD8: case 0x58: case 0xB8: case 0x38: case 0xF8: case 0x78:   /* CLC CLD CLI CLV SEC SED SEI */
    case 0xAA: case 0xA8: case 0x8A: case 0x9B: case 0x98: case 0xBB:               /* TAX TAY TXA TXY TYA TYX */
    case 0x5B: case 0x1B: case 0x7B: case 0x3B: case 0xBA: case 0x9A:               /* TCD TCS TDC TSC TSX TXS */
    case 0x1A: case 0xE8: case 0xC8: case 0x3A: case 0xCA: case 0x88:               /* INC INX INY DEC DEX DEY */
    case 0x0A: case 0x4A: case 0x2A: case 0x6A: case 0xEA: case 0xFB:               /* ASL LSR ROL ROR NOP XCE */
      return true;
  }
  return false;
}
