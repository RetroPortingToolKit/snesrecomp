/*
 * interp816 Phase-0 validation harness.
 *
 * Proves the vendored + renamed + de-cruft'd LakeSnes core is semantically
 * intact: directed 65816 opcode sequences over a flat-RAM bus, asserting
 * register / flag / memory results. Build/run via WSL (validation only).
 *   gcc -I runner/src/snes _interp_recover/interp816_test.c \
 *       runner/src/snes/interp816.c -o _interp_recover/interp816_test
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdbool.h>
#include "interp816.h"

#define MEMSZ 0x1000000u            /* 16 MB, 24-bit address space */
static uint8_t *MEM;

static uint8_t bus_read(void *mem, uint32_t adr)            { (void)mem; return MEM[adr & 0xFFFFFF]; }
static void    bus_write(void *mem, uint32_t adr, uint8_t v){ (void)mem; MEM[adr & 0xFFFFFF] = v; }

/* BRK bridge seam stub — Phase 0 has no bridge; treat BRK as a no-op. */
int interp816_opcode_hook(uint32_t addr) { (void)addr; return 0; }

static int g_fail = 0, g_check = 0;
#define CHECK(cond, ...) do { g_check++; if (!(cond)) { \
    g_fail++; printf("    FAIL: "); printf(__VA_ARGS__); printf("\n"); } } while (0)

static Interp816 *g_cpu;

/* Reset, lay code at 00:8000, point PC at it. Returns the cpu. */
static Interp816 *prep(const uint8_t *code, int len) {
  memset(MEM, 0, MEMSZ);
  interp816_reset(g_cpu);            /* e=1, mf=xf=1, sp=0x100, DB=0 */
  memcpy(&MEM[0x8000], code, (size_t)len);
  g_cpu->pc = 0x8000;
  g_cpu->k  = 0;
  return g_cpu;
}
static void run(Interp816 *cpu, int n) { for (int i = 0; i < n; i++) interp816_runOpcode(cpu); }

int main(void) {
  MEM = malloc(MEMSZ);
  g_cpu = interp816_init(NULL, bus_read, bus_write);

  /* T1: LDA #$42 (8-bit) */
  { uint8_t c[] = {0xA9,0x42};            Interp816 *p = prep(c,sizeof c); run(p,1);
    printf("T1 LDA #$42\n");
    CHECK((p->a & 0xFF)==0x42, "A.lo=%02X exp 42", p->a & 0xFF);
    CHECK(!p->z && !p->n, "z=%d n=%d exp 0/0", p->z, p->n); }

  /* T2: LDA #$00 -> Z set */
  { uint8_t c[] = {0xA9,0x00};            Interp816 *p = prep(c,sizeof c); run(p,1);
    printf("T2 LDA #$00\n");
    CHECK(p->z, "z=%d exp 1", p->z); }

  /* T3: LDA #$80 -> N set */
  { uint8_t c[] = {0xA9,0x80};            Interp816 *p = prep(c,sizeof c); run(p,1);
    printf("T3 LDA #$80\n");
    CHECK(p->n, "n=%d exp 1", p->n); }

  /* T4: CLC; XCE; REP #$30; LDA #$1234  -> native 16-bit, A=0x1234 */
  { uint8_t c[] = {0x18,0xFB,0xC2,0x30,0xA9,0x34,0x12}; Interp816 *p = prep(c,sizeof c); run(p,4);
    printf("T4 enter native 16-bit + LDA #$1234\n");
    CHECK(!p->e, "e=%d exp 0 (native)", p->e);
    CHECK(!p->mf && !p->xf, "mf=%d xf=%d exp 0/0 (16-bit)", p->mf, p->xf);
    CHECK(p->a==0x1234, "A=%04X exp 1234", p->a); }

  /* T5: 16-bit store then reload from RAM */
  { uint8_t c[] = {0x18,0xFB,0xC2,0x30, 0xA9,0x34,0x12, 0x8D,0x10,0x00,
                   0xA9,0x00,0x00, 0xAD,0x10,0x00};
    Interp816 *p = prep(c,sizeof c); run(p,7);
    printf("T5 STA $0010 / LDA $0010 (16-bit)\n");
    CHECK(MEM[0x10]==0x34 && MEM[0x11]==0x12, "mem[10,11]=%02X %02X exp 34 12", MEM[0x10], MEM[0x11]);
    CHECK(p->a==0x1234, "A=%04X exp 1234", p->a); }

  /* T6: LDX #$FF; INX -> 8-bit wrap to 0, Z set */
  { uint8_t c[] = {0xA2,0xFF,0xE8};       Interp816 *p = prep(c,sizeof c); run(p,2);
    printf("T6 LDX #$FF; INX (8-bit wrap)\n");
    CHECK((p->x & 0xFF)==0x00, "X.lo=%02X exp 00", p->x & 0xFF);
    CHECK(p->z, "z=%d exp 1", p->z); }

  /* T7: CLC; LDA #$10; ADC #$22 -> 0x32 (binary) */
  { uint8_t c[] = {0x18,0xA9,0x10,0x69,0x22}; Interp816 *p = prep(c,sizeof c); run(p,3);
    printf("T7 ADC binary 10+22\n");
    CHECK((p->a & 0xFF)==0x32, "A.lo=%02X exp 32", p->a & 0xFF); }

  /* T8: CLC; SED; LDA #$19; ADC #$01 -> 0x20 (decimal) */
  { uint8_t c[] = {0x18,0xF8,0xA9,0x19,0x69,0x01}; Interp816 *p = prep(c,sizeof c); run(p,4);
    printf("T8 ADC decimal 19+01\n");
    CHECK((p->a & 0xFF)==0x20, "A.lo=%02X exp 20 (BCD)", p->a & 0xFF); }

  /* T9: LDA #$55; PHA; LDA #$00; PLA -> A=0x55 */
  { uint8_t c[] = {0xA9,0x55,0x48,0xA9,0x00,0x68}; Interp816 *p = prep(c,sizeof c); run(p,4);
    printf("T9 PHA / PLA\n");
    CHECK((p->a & 0xFF)==0x55, "A.lo=%02X exp 55", p->a & 0xFF); }

  /* T10: LDA #$77; TAX -> X.lo=0x77 */
  { uint8_t c[] = {0xA9,0x77,0xAA};       Interp816 *p = prep(c,sizeof c); run(p,2);
    printf("T10 TAX\n");
    CHECK((p->x & 0xFF)==0x77, "X.lo=%02X exp 77", p->x & 0xFF); }

  /* T11: LDA #$AB; XBA -> A=0xAB00 (swap high/low of 16-bit A) */
  { uint8_t c[] = {0xA9,0xAB,0xEB};       Interp816 *p = prep(c,sizeof c); run(p,2);
    printf("T11 XBA\n");
    CHECK(p->a==0xAB00, "A=%04X exp AB00", p->a); }

  /* T12: LDA #$01; BNE +2 (skip LDA #$FF); BRK -> A stays 0x01 (branch taken) */
  { uint8_t c[] = {0xA9,0x01, 0xD0,0x02, 0xA9,0xFF, 0x00}; Interp816 *p = prep(c,sizeof c); run(p,3);
    printf("T12 BNE taken\n");
    CHECK((p->a & 0xFF)==0x01, "A.lo=%02X exp 01 (branch not taken?)", p->a & 0xFF); }

  /* T13: BRA is relative to the byte after its one-byte operand. */
  { uint8_t c[] = {0x80,0x02}; Interp816 *p = prep(c,sizeof c); run(p,1);
    printf("T13 BRA relative base\n");
    CHECK(p->pc==0x8004, "PC=%04X exp 8004", p->pc); }

  /* T14: BRL is relative to the byte after its two-byte operand. */
  { uint8_t c[] = {0x82,0xFE,0xFF}; Interp816 *p = prep(c,sizeof c); run(p,1);
    printf("T14 BRL relative base\n");
    CHECK(p->pc==0x8001, "PC=%04X exp 8001", p->pc); }

  /* Program-bank bit 7 is architectural state, not a mapper mirror hint.
   * Clearing it changes FastROM timing even when both banks read the same ROM
   * bytes. Exercise every long control-flow form that installs a new PBR. */
  { uint8_t c[] = {0x22,0x00,0x90,0xB5};
    Interp816 *p = prep(c,sizeof c); run(p,1);
    printf("T15 JSL preserves high program-bank bit\n");
    CHECK(p->k==0xB5 && p->pc==0x9000,
          "K:PC=%02X:%04X exp B5:9000", p->k, p->pc); }

  { uint8_t c[] = {0x5C,0x00,0x90,0xBB};
    Interp816 *p = prep(c,sizeof c); run(p,1);
    printf("T16 JML preserves high program-bank bit\n");
    CHECK(p->k==0xBB && p->pc==0x9000,
          "K:PC=%02X:%04X exp BB:9000", p->k, p->pc); }

  { uint8_t c[] = {0x6B}; Interp816 *p = prep(c,sizeof c);
    p->sp=0x01FC; MEM[0x01FD]=0xFF; MEM[0x01FE]=0x8F; MEM[0x01FF]=0xB5;
    run(p,1);
    printf("T17 RTL restores high program-bank bit\n");
    CHECK(p->k==0xB5 && p->pc==0x9000,
          "K:PC=%02X:%04X exp B5:9000", p->k, p->pc); }

  { uint8_t c[] = {0xDC,0x00,0x20}; Interp816 *p = prep(c,sizeof c);
    MEM[0x2000]=0x00; MEM[0x2001]=0x90; MEM[0x2002]=0xBB; run(p,1);
    printf("T18 JMP [abs] preserves high program-bank bit\n");
    CHECK(p->k==0xBB && p->pc==0x9000,
          "K:PC=%02X:%04X exp BB:9000", p->k, p->pc); }

  { uint8_t c[] = {0xCB,0xA9,0x42}; Interp816 *p = prep(c,sizeof c);
    run(p,1);
    int idle_cycles = interp816_runOpcode(p);
    printf("T19 WAI parks until an interrupt request\n");
    CHECK(p->waiting, "waiting=%d exp 1", p->waiting);
    CHECK(p->pc==0x8001, "PC=%04X exp 8001", p->pc);
    CHECK(idle_cycles==1, "idle cycles=%d exp 1", idle_cycles); }

  { uint8_t c[] = {0xCB,0xA9,0x42}; Interp816 *p = prep(c,sizeof c);
    run(p,1);
    p->irqWanted = true;
    interp816_runOpcode(p);
    printf("T20 masked IRQ wakes WAI without vectoring\n");
    CHECK(!p->waiting, "waiting=%d exp 0", p->waiting);
    CHECK(p->pc==0x8003, "PC=%04X exp 8003", p->pc);
    CHECK((p->a & 0xff)==0x42, "A.lo=%02X exp 42", p->a & 0xff);
    CHECK(p->irqWanted, "masked IRQ request was cleared"); }

  { uint8_t c[] = {0xCB}; Interp816 *p = prep(c,sizeof c);
    p->e = false;
    p->mf = false;
    p->xf = false;
    MEM[0xffea]=0x00; MEM[0xffeb]=0x90;
    MEM[0x9000]=0xA9; MEM[0x9001]=0x77; MEM[0x9002]=0x00;
    run(p,1);
    p->nmiWanted = true;
    int interrupt_cycles = interp816_runOpcode(p);
    printf("T21 NMI vectors before executing the handler\n");
    CHECK(!p->waiting, "waiting=%d exp 0", p->waiting);
    CHECK(p->k==0 && p->pc==0x9000,
          "K:PC=%02X:%04X exp 00:9000", p->k, p->pc);
    CHECK(p->a==0, "A=%04X changed before handler opcode", p->a);
    CHECK(interrupt_cycles==8, "NMI cycles=%d exp 8", interrupt_cycles);
    run(p,1);
    CHECK(p->a==0x0077, "handler A=%04X exp 0077", p->a); }

  { uint8_t c[] = {0x18,0xFB, 0xC2,0x30, 0xA2,0x10,0x00, 0xBD,0xE0,0x20};
    Interp816 *p = prep(c,sizeof c);
    run(p,4);
    MEM[0x20f0]=0x34; MEM[0x20f1]=0x12;
    int cycles = interp816_runOpcode(p);
    printf("T22 LDA abs,X read without page cross\n");
    CHECK(cycles==6, "cycles=%d exp 6 (16-bit index)", cycles);
    CHECK(p->a==0x1234, "A=%04X exp 1234", p->a); }

  { uint8_t c[] = {0x18,0xFB, 0xC2,0x30, 0xA2,0x10,0x00, 0xBD,0xF8,0x20};
    Interp816 *p = prep(c,sizeof c);
    run(p,4);
    MEM[0x2108]=0x78; MEM[0x2109]=0x56;
    int cycles = interp816_runOpcode(p);
    printf("T23 LDA abs,X read with page cross\n");
    CHECK(cycles==6, "cycles=%d exp 6", cycles);
    CHECK(p->a==0x5678, "A=%04X exp 5678", p->a); }

  { uint8_t c[] = {0x18,0xFB, 0xC2,0x30, 0xA0,0x10,0x00, 0xB9,0xF8,0x20};
    Interp816 *p = prep(c,sizeof c);
    run(p,4);
    MEM[0x2108]=0xBC; MEM[0x2109]=0x9A;
    int cycles = interp816_runOpcode(p);
    printf("T24 LDA abs,Y read with page cross\n");
    CHECK(cycles==6, "cycles=%d exp 6", cycles);
    CHECK(p->a==0x9ABC, "A=%04X exp 9ABC", p->a); }

  /* Datasheet cycle-table note 4: X=0 OR page cross adds one read
   * cycle; stores already include the unconditional cycle in their base. */
  { const uint8_t ops[]={0xbd,0xb9,0xb1,0x9d,0x99,0x91};
    for(unsigned i=0;i<6;++i) for(unsigned m=0;m<2;++m)
    for(unsigned x=0;x<2;++x) for(unsigned cross=0;cross<2;++cross) {
      uint8_t code[]={ops[i],0x10,0x20};
      Interp816 *p=prep(code,sizeof code);
      p->e=false;p->mf=m;p->xf=x;p->x=1;p->y=1;
      if((ops[i]&15)==1) {MEM[0x8001]=0x20;MEM[0x20]=cross?0xff:0x10;MEM[0x21]=0x20;}
      else MEM[0x8001]=cross?0xff:0x10;
      int expected=(i%3==2?5:4)+(m==0)+(i>=3?1:(!x||cross));
      int actual=interp816_runOpcode(p);
      CHECK(actual==expected,"op=%02X M=%u X=%u cross=%u cycles=%d exp %d",
            ops[i],m,x,cross,actual,expected);
    }
  }

  /* PEA pushes its operand and changes no register, whatever the operand. */
  { uint8_t c[]={0x18,0xFB,0xF4,0xAE,0xC2}; Interp816 *p=prep(c,sizeof c); run(p,2);
    p->sp=0x01ff; p->y=0x77; run(p,1);
    CHECK(p->y==0x77 && MEM[0x01ff]==0xc2 && MEM[0x01fe]==0xae,"PEA $C2AE: y=%04X exp 0077",p->y); }

  /* COP and RTI follow the mode, as BRK does: in emulation mode COP stacks no program bank, takes 7 cycles and the
   * $FFF4 vector, and RTI does not pull a program bank. In native mode both keep the program bank and one more cycle. */
  for(unsigned native=0;native<2;++native) {
    uint8_t code[]={0x02,0x55};
    Interp816 *p=prep(code,sizeof code);
    p->e=native?false:true;p->sp=0x01ff;
    MEM[0xfff4]=0x34;MEM[0xfff5]=0x12;MEM[0xffe4]=0x78;MEM[0xffe5]=0x56;
    int cycles=interp816_runOpcode(p);
    printf("COP %s mode\n",native?"native":"emulation");
    CHECK(p->pc==(native?0x5678:0x1234),"pc=%04X exp %04X",p->pc,native?0x5678:0x1234);
    CHECK(p->sp==(native?0x01fb:0x01fc),"sp=%04X exp %04X",p->sp,native?0x01fb:0x01fc);
    CHECK(cycles==(native?8:7),"cycles=%d exp %d",cycles,native?8:7);
  }
  for(unsigned native=0;native<2;++native) {
    uint8_t code[]={0x00,0x55};
    Interp816 *p=prep(code,sizeof code);
    p->e=native?false:true;p->sp=0x01ff;
    MEM[0xfffe]=0x00;MEM[0xffff]=0x90;MEM[0xffe6]=0x00;MEM[0xffe7]=0x90;MEM[0x9000]=0x40;
    interp816_runOpcode(p);
    int cycles=interp816_runOpcode(p);
    printf("BRK then RTI, %s mode\n",native?"native":"emulation");
    CHECK(p->pc==0x8002 && p->k==0,"pc=%04X k=%02X exp 8002 00",p->pc,p->k);
    CHECK(p->sp==0x01ff,"sp=%04X exp 01FF (what BRK stacked is pulled back)",p->sp);
    CHECK(cycles==(native?7:6),"RTI cycles=%d exp %d",cycles,native?7:6);
  }

  /* A hardware NMI or IRQ (the SA-1 takes both here) follows the mode as well, and in emulation mode stacks P with B
   * clear. RTI then returns to the interrupted instruction with S where it was. */
  for(unsigned kind=0;kind<4;++kind) {
    const bool native=kind&1,irq=kind&2;
    uint8_t code[]={0xEA};
    Interp816 *p=prep(code,sizeof code);
    p->e=!native;p->sp=0x01ff;p->i=false;
    MEM[0xfffa]=0x00;MEM[0xfffb]=0x91;MEM[0xfffe]=0x00;MEM[0xffff]=0x92;
    MEM[0xffea]=0x00;MEM[0xffeb]=0x93;MEM[0xffee]=0x00;MEM[0xffef]=0x94;
    MEM[0x9100]=MEM[0x9200]=MEM[0x9300]=MEM[0x9400]=0x40;
    if(irq) p->irqWanted=true; else p->nmiWanted=true;
    int cycles=interp816_runOpcode(p);
    const uint16_t want=(uint16_t)((native?0x9300:0x9100)+(irq?0x100:0));
    printf("%s, %s mode\n",irq?"IRQ":"NMI",native?"native":"emulation");
    CHECK(p->pc==want,"pc=%04X exp %04X",p->pc,want);
    CHECK(p->sp==(native?0x01fb:0x01fc),"sp=%04X exp %04X",p->sp,native?0x01fb:0x01fc);
    CHECK(cycles==(native?8:7),"cycles=%d exp %d",cycles,native?8:7);
    if(!native) CHECK(!(MEM[0x01fd]&0x10),"stacked P=%02X exp B clear",MEM[0x01fd]);
    interp816_runOpcode(p);
    CHECK(p->pc==0x8000 && p->k==0 && p->sp==0x01ff,"RTI: pc=%04X k=%02X sp=%04X exp 8000 00 01FF",p->pc,p->k,p->sp);
  }

  /* The stack in emulation mode. Expected values are the hardware rules, not
   * another engine's output: S stays in page 1; PEA, PHD, PLD, JSL and RTL use
   * all 16 bits while they run. */
  printf("Emulation-mode stack\n");
  { uint8_t c[]={0x9A,0x48}; Interp816 *p=prep(c,sizeof c); p->x=0xff; p->a=0x5a; run(p,1);
    CHECK(p->sp==0x01ff,"TXS: sp=%04X exp 01FF",p->sp); run(p,1);
    CHECK(MEM[0x01ff]==0x5a && p->sp==0x01fe,"TXS, PHA: [01FF]=%02X sp=%04X",MEM[0x01ff],p->sp); }
  { uint8_t c[]={0x1B}; Interp816 *p=prep(c,sizeof c); p->a=0x1234; run(p,1);
    CHECK(p->sp==0x0134,"TCS: sp=%04X exp 0134",p->sp); }
  { uint8_t c[]={0xF4,0x34,0x12}; Interp816 *p=prep(c,sizeof c); p->sp=0x0100; run(p,1);
    CHECK(MEM[0x0100]==0x12 && MEM[0x00ff]==0x34 && p->sp==0x01fe,
          "PEA at 0100: %02X %02X sp=%04X exp 12 34 01FE",MEM[0x0100],MEM[0x00ff],p->sp); }
  { uint8_t c[]={0x0B,0x2B}; Interp816 *p=prep(c,sizeof c); p->sp=0x0100; p->dp=0x1234; run(p,1);
    CHECK(MEM[0x0100]==0x12 && MEM[0x00ff]==0x34 && p->sp==0x01fe,"PHD at 0100: sp=%04X",p->sp);
    p->sp=0x01ff; p->dp=0; MEM[0x0200]=0x78; MEM[0x0201]=0x56; run(p,1);
    CHECK(p->dp==0x5678 && p->sp==0x0101,"PLD at 01FF: dp=%04X sp=%04X exp 5678 0101",p->dp,p->sp); }
  { uint8_t c[]={0x22,0x00,0x90,0x01}; Interp816 *p=prep(c,sizeof c); p->sp=0x0101; MEM[0x019000]=0x6B; run(p,1);
    CHECK(p->k==1 && p->pc==0x9000 && MEM[0x0101]==0 && MEM[0x0100]==0x80 && MEM[0x00ff]==0x03 && p->sp==0x01fe,
          "JSL at 0101: %02X:%04X sp=%04X",p->k,p->pc,p->sp);
    p->sp=0x01fe; MEM[0x01ff]=0x33; MEM[0x0200]=0x82; MEM[0x0201]=0x02; run(p,1);
    CHECK(p->k==2 && p->pc==0x8234 && p->sp==0x0101,"RTL at 01FE: %02X:%04X sp=%04X",p->k,p->pc,p->sp); }
  /* Older instructions wrap each byte inside page 1. */
  { uint8_t c[]={0x20,0x00,0x90}; Interp816 *p=prep(c,sizeof c); p->sp=0x0100; run(p,1);
    CHECK(MEM[0x0100]==0x80 && MEM[0x01ff]==0x02 && p->sp==0x01fe,"JSR at 0100: sp=%04X",p->sp); }
  /* Native mode copies all 16 bits. */
  { uint8_t c[]={0x18,0xFB,0xC2,0x30,0x9A,0x1B}; Interp816 *p=prep(c,sizeof c); run(p,3);
    p->x=0x1fff; p->a=0x02ff; run(p,1); CHECK(p->sp==0x1fff,"native TXS: sp=%04X",p->sp);
    run(p,1); CHECK(p->sp==0x02ff,"native TCS: sp=%04X",p->sp); }

  printf("\n==== interp816 Phase-0: %d/%d checks passed ====\n", g_check - g_fail, g_check);
  if (g_fail) { printf("RESULT: FAIL (%d)\n", g_fail); return 1; }
  printf("RESULT: PASS\n");
  return 0;
}
