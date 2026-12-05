#ifndef SNESRECOMP_LAST_CYCLE_H
#define SNESRECOMP_LAST_CYCLE_H
#include <stdbool.h>
#include <stdint.h>

/* Master clocks of the last bus cycle of the instruction at pc24, which ran
 * and left the CPU at next_pc24 (a conditional branch: taken or not). */
unsigned snes_last_cycle_clocks(uint32_t pc24, uint32_t next_pc24);

/* Does the instruction at pc24 end in an internal cycle that becomes a read at the next opcode when an interrupt is
 * to be taken after it? The 2-cycle implied and accumulator opcodes do (CLC CLD CLI CLV SEC SED SEI, TAX TAY TXA TXY
 * TYA TYX TCD TCS TDC TSC TSX TXS, INC INX INY DEC DEX DEY, ASL LSR ROL ROR, NOP, XCE): that cycle then costs the
 * region's speed (8 in SlowROM and WRAM) instead of 6. bsnes WDC65816::idleIRQ; the MiSTer core raises VPA for a
 * two-cycle instruction while IRQ or NMI is active. */
bool snes_idle_cycle_reads_for_interrupt(uint32_t pc24);

#endif
