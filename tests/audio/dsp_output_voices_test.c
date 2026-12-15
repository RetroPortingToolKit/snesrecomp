#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "snes/dsp.h"
#ifdef SNES_COSIM
#include "cpu_state.h"
CpuState g_cpu;
#endif
void RtlApuLock(void) {}
void RtlApuUnlock(void) {}
int snes_frame_counter;

#define CHECK(x) do { if (!(x)) { fprintf(stderr,"DSP output voices failed at line %d: %s\n",__LINE__,#x);return 1; } } while(0)

static void seed(Dsp *dsp) {
  dsp_reset(dsp);
  dsp->mute=dsp->reset=false;
  dsp->masterVolumeL=dsp->masterVolumeR=127;
  dsp->echoVolumeL=70;dsp->echoVolumeR=-55;dsp->feedbackVolume=32;
  dsp->echoWrites=true;dsp->echoBufferAdr=0x6000;
  dsp->echoDelay=dsp->echoRemain=8;dsp->firValues[7]=64;
  for(unsigned i=0;i<8;++i) {
    DspChannel *c=&dsp->channel[i];
    c->gain=c->gainValue=1500+i*50;c->directGain=true;c->adsrState=3;
    c->useNoise=true;c->echoEnable=true;
    c->volumeL=(int8_t)(i==0?55:i==6?35:0);
    c->volumeR=(int8_t)(i==0?-30:i==6?40:0);
  }
}

int main(void) {
  /* These are the pre-routing canonical stream sizes, not sizeof(Dsp).
   * Adding host fields must never silently change saved states/digests. */
  CHECK(offsetof(Dsp,sampleBuffer)-offsetof(Dsp,ram)==884);
  CHECK(sizeof(Dsp)-offsetof(Dsp,ram)==(sizeof(void*)==8?33664:33660));
  CHECK(offsetof(Dsp,output_filter)<offsetof(Dsp,ram));
  uint8_t *ram[3];Dsp *dsp[3];
  for(unsigned i=0;i<3;++i) {
    ram[i]=calloc(1,0x10000);CHECK(ram[i]);
    dsp[i]=dsp_init(ram[i]);CHECK(dsp[i]);seed(dsp[i]);
  }
  /* Native reference with only the retained voice audible, including its
   * echo. All voices still execute, preserving pitch/noise dependencies. */
  dsp[2]->channel[0].volumeL=dsp[2]->channel[0].volumeR=0;
  CHECK(dsp_set_output_voices(dsp[1],0x40));
  unsigned different=0,echoed=0;
  for(unsigned n=0;n<1024;++n) {
    for(unsigned i=0;i<3;++i)dsp_cycle(dsp[i]);
    unsigned at=n*2;
    CHECK(!memcmp(dsp[0]->ram,dsp[1]->ram,offsetof(Dsp,sampleBuffer)-offsetof(Dsp,ram)));
    CHECK(!memcmp(ram[0],ram[1],0x10000));
    CHECK(dsp[0]->sampleWrite==dsp[1]->sampleWrite);
    CHECK(dsp[1]->sampleBuffer[at]==dsp[2]->sampleBuffer[at]);
    CHECK(dsp[1]->sampleBuffer[at+1]==dsp[2]->sampleBuffer[at+1]);
    different+=dsp[0]->sampleBuffer[at]!=dsp[1]->sampleBuffer[at];
    if(n>16) {
      DspChannel *c=&dsp[1]->channel[6];
      int dry=(((c->sampleOut*c->volumeL)>>6)*dsp[1]->masterVolumeL)>>7;
      echoed+=dsp[1]->sampleBuffer[at]!=dry;
    }
  }
  CHECK(different>100);CHECK(echoed>100);
  CHECK(dsp_set_output_voices(dsp[1],0xff));
  for(unsigned n=1024;n<1100;++n) {
    dsp_cycle(dsp[0]);dsp_cycle(dsp[1]);
    CHECK(!memcmp(dsp[0]->ram,dsp[1]->ram,offsetof(Dsp,sampleBuffer)-offsetof(Dsp,ram)));
    CHECK(!memcmp(&dsp[0]->sampleBuffer[n*2],&dsp[1]->sampleBuffer[n*2],4));
  }
  CHECK(dsp_set_output_voices(dsp[1],0));
  for(unsigned n=1100;n<1200;++n) {
    dsp_cycle(dsp[0]);dsp_cycle(dsp[1]);
    CHECK(!dsp[1]->sampleBuffer[n*2] && !dsp[1]->sampleBuffer[n*2+1]);
    CHECK(!memcmp(dsp[0]->ram,dsp[1]->ram,offsetof(Dsp,sampleBuffer)-offsetof(Dsp,ram)));
    CHECK(!memcmp(ram[0],ram[1],0x10000));
  }
  dsp_suspend_output_filter(dsp[1],true);
  for(unsigned n=1200;n<1280;++n) {
    dsp_cycle(dsp[0]);dsp_cycle(dsp[1]);
    CHECK(!memcmp(&dsp[0]->sampleBuffer[n*2],&dsp[1]->sampleBuffer[n*2],4));
    CHECK(!memcmp(dsp[0]->ram,dsp[1]->ram,offsetof(Dsp,sampleBuffer)-offsetof(Dsp,ram)));
    CHECK(!memcmp(ram[0],ram[1],0x10000));
  }
  dsp_suspend_output_filter(dsp[1],false);
  dsp_cycle(dsp[1]);
  CHECK(!dsp[1]->sampleBuffer[1280*2] && !dsp[1]->sampleBuffer[1280*2+1]);
  for(unsigned i=0;i<3;++i) {dsp_free(dsp[i]);free(ram[i]);}
  /* Driver-owned voices: keep the voices whose bits are set in a guest SPC
   * RAM byte when each sample is produced (an N-SPC driver's effect voices),
   * without restarting the presentation echo when that byte changes. */
  {
    uint8_t *fixed_ram=calloc(1,0x10000),*owned_ram=calloc(1,0x10000);CHECK(fixed_ram && owned_ram);
    Dsp *fixed=dsp_init(fixed_ram),*owned=dsp_init(owned_ram);CHECK(fixed && owned);
    seed(fixed);seed(owned);
    fixed_ram[0x1c]=owned_ram[0x1c]=0x40;
    CHECK(dsp_set_output_voices(fixed,0x40));
    CHECK(dsp_set_output_voices_owned(owned,0x00,0x1c));
    unsigned silent=0,resumed=0;
    for(unsigned n=0;n<1800;++n) {
      if(n==300) CHECK(dsp_set_output_voices_owned(owned,0x00,0x1c)); /* same routing: no echo restart */
      if(n==600) owned_ram[0x1c]=0x00; /* the effect ended: its voice is music again */
      if(n==1200) owned_ram[0x1c]=0x40; /* a new effect takes the voice */
      dsp_cycle(fixed);dsp_cycle(owned);
      unsigned at=(n*2)%(DSP_SAMPLE_RING*2);
      CHECK(!memcmp(fixed->ram,owned->ram,offsetof(Dsp,sampleBuffer)-offsetof(Dsp,ram)));
      if(n<600) {
        CHECK(fixed->sampleBuffer[at]==owned->sampleBuffer[at]);
        CHECK(fixed->sampleBuffer[at+1]==owned->sampleBuffer[at+1]);
        CHECK(!memcmp(fixed_ram,owned_ram,0x10000));
      } else if(n<1200) {
        DspChannel *c=&owned->channel[6];
        int dry=(((c->sampleOut*c->volumeL)>>6)*owned->masterVolumeL)>>7;
        silent+=dry!=0 && owned->sampleBuffer[at]!=fixed->sampleBuffer[at];
      } else if(n<1210) resumed+=owned->sampleBuffer[at]!=0;
    }
    CHECK(silent>100);CHECK(resumed>=9);
    /* A reset keeps the routing configuration. */
    dsp_reset(owned);owned->mute=owned->reset=false;owned->masterVolumeL=owned->masterVolumeR=127;
    CHECK(dsp_set_output_voices_owned(owned,0x00,0x1c));
    CHECK(dsp_set_output_voices_owned(owned,0xff,70000)); /* out of range disables */
    dsp_free(fixed);dsp_free(owned);free(fixed_ram);free(owned_ram);
  }
  puts("DSP output voices: native echo, canonical-state isolation, stream layout and ordinary-output restoration and driver-owned voices passed");
  return 0;
}
