/* Reuse the HDMA harness's peripheral stubs; snes.c and dma.c are real.
 * These checks need no guest image, PPU renderer, or audio implementation. */
#define main hdma_harness_main
#include "hdma_timing_test.c"
#undef main
#include <assert.h>

typedef struct Buffer {
  SaveLoadInfo base;
  unsigned char bytes[0x22000];
  size_t pos;
  bool reading;
} Buffer;
static void transfer(SaveLoadInfo *base,void *data,size_t size) {
  Buffer *b=(Buffer *)base;
  assert(b->pos+size<=sizeof(b->bytes));
  if(b->reading) memcpy(data,b->bytes+b->pos,size);
  else memcpy(b->bytes+b->pos,data,size);
  b->pos+=size;
}
static void vblank(Snes *s) {
  s->hPos=1360;s->vPos=224;
  snes_advance_master_cycles(s,8);
  assert(s->vPos==225 && s->inVblank);
}
int main(void) {
  Cpu cpu={0};Dma dma={0};Snes s={0},other={0};
  s.cpu=&cpu;s.dma=&dma;s.ram=ram;s.hdmaBeamOff=1;
  assert(snes_readReg(&s,0x4210)==2);
  for(unsigned enabled=0;enabled<2;++enabled) {
    s.nmiEnabled=enabled;vblank(&s);
    assert(!s.inNmi); // latching does not claim an interrupt was serviced
    assert(snes_readReg(&other,0x4210)==2); // no process-global latch
    assert(snes_readReg(&s,0x4210)==0x82);
    assert(snes_readReg(&s,0x4210)==2);
  }
  vblank(&s);s.hPos=1360;s.vPos=261;snes_advance_master_cycles(&s,8);
  assert(snes_readReg(&s,0x4210)==2); // unread flag expires next field
  s.inNmi=true;
  assert(snes_readReg(&s,0x4210)==0x82 && snes_readReg(&s,0x4210)==2);
  static Buffer b;
  b.base.func=transfer;
  /* Both supported layouts carry the RDNMI latch. */
  for(unsigned version=19;version<=20;++version) {
    for(unsigned pending=0;pending<2;++pending) {
      snes_saveload_set_version(version);s.rdnmiPending=pending;
      b.pos=0;b.reading=false;snes_saveload(&s,&b.base);
      size_t saved=b.pos;
      s.rdnmiPending=!pending;b.pos=0;b.reading=true;
      snes_saveload(&s,&b.base);
      assert(b.pos==saved);
      assert(s.rdnmiPending==pending);
    }
  }
  Cart cart={0}; cart.type=CART_EXHIROM;
  s.cart=&cart; dma.snes=&s;
  s.ramAdr=0x1000; s.hdmaBeamOff=true;
  dma.channel[6].bAdr=0x80; dma.channel[6].aBank=0x80;
  dma.channel[6].aAdr=0x6000; dma.channel[6].fromB=false; dma.channel[6].size=1;
  uint8_t mask=0x40;
  s.cpuDmaRequest=&mask;
  s.dmaGrantClock=1400; s.dmaStartup=12; s.dmaTail=4; s.dmaMaster=48;
  snes_saveload_set_version(0);
  assert(snes_saveload_get_version()==20u);
  s.hPos=1360; s.vPos=261;
  snes_advance_master_cycles(&s,8); /* a field cut before the next CPU cycle */
  assert(mask==0x40);
  b.pos=0;b.reading=false;snes_saveload(&s,&b.base);
  size_t pending_size=b.pos;
  snes_reset(&s,false);
  assert(!mask && !s.dmaGrantClock && !s.dmaMaster);
  b.pos=0;b.reading=true;snes_saveload(&s,&b.base);
  assert(b.pos==pending_size && mask==0x40 && s.dmaGrantClock==1400 &&
         s.dmaStartup==12 && s.dmaTail==4 && s.dmaMaster==48);
  /* The restored request owns the bus exactly once and observes its next
   * cycle's MDR at the first undriven A read. Channel 6 writes to WMDATA. */
  uint8_t mdr=0x5a; s.cpuMdr=&mdr;
  snes_grant_dma(&s);
  assert(!mask && ram[0x1000]==0x5a && dma.channel[6].size==0);
  snes_grant_dma(&s);
  assert(s.ramAdr==0x1001);
  /* The v19 layout ends before the pending-grant fields. */
  snes_saveload_set_version(19);b.pos=0;snes_saveload(&s,&b.base);
  assert(b.pos<pending_size && !mask && !s.dmaGrantClock && !s.dmaMaster);
  s.rdnmiPending=true;snes_reset(&s,false);assert(!s.rdnmiPending);
  puts("RDNMI: disabled/enabled NMI, read-clear, field expiry, instance isolation, host compatibility, current snapshots and reset PASS");
  return 0;
}
