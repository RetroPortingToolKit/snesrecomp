/* Exercise host audio delivery (recomp-audio-core behind RtlRenderAudio) and
 * the real DSP FIFO without a device or wall clock.
 * Whole-program LTO omits unrelated host entry points; run audio_delivery/run.ps1. */
#include <assert.h>
#include <stdio.h>
#include <math.h>
#include "../runner/src/common_rtl.c"
/* This test has one thread; only the production host supplies a real mutex.
 * Count the depth so a path that leaves the lock held is caught. */
static int apu_lock_depth;
void RtlApuLock(void) { ++apu_lock_depth; }
void RtlApuUnlock(void) { --apu_lock_depth; }
SpcPlayer *g_spc_player;
/* The output-rate overlays are separate units; record that delivery mixes
 * them over each block at the device rate. */
static unsigned overlay_blocks;
static uint32_t overlay_rate;
void msu1_mix(int16_t *out, int frames) { (void)out; (void)frames; ++overlay_blocks; }
void snes_mod_audio_mix(int16_t *out, int frames, uint32_t rate, uint32_t channels) {
  (void)out; (void)frames; (void)channels; overlay_rate=rate;
}

static Dsp queue;
static Snes machine;
static Apu apu;
Snes *g_snes;
static int16_t output[1600];
static void produce(unsigned count) {
  assert(dsp_available(&queue)+count <= DSP_SAMPLE_RING);
  for(unsigned i=0;i<count;++i) {
    unsigned at=queue.sampleWrite++ & (DSP_SAMPLE_RING-1);
    queue.sampleBuffer[at*2]=10000;
    queue.sampleBuffer[at*2+1]=-10000;
  }
}
static AudioTraceStats stats(void) {
  AudioTraceStats result;audio_trace_get_stats(&result);return result;
}
static void start(int rate) {
  memset(&queue,0,sizeof(queue));
  machine.apu=&apu;apu.dsp=&queue;g_snes=&machine;
  g_audio_fast_forward=false;
  RtlSetAudioOutputRate(rate);
  rtl_reset_audio_delivery();
}
static void render(unsigned frames) {
  uint32_t written=queue.sampleWrite;
  RtlRenderAudio(output,(int)frames,2);
  assert(apu_lock_depth==0);
  assert(queue.sampleWrite==written); /* delivery must never advance guest time */
  assert(queue.sampleRead==written);  /* every render drains the native FIFO */
  for(unsigned i=0;i<frames;++i) {
    assert(output[i*2]>=-50 && output[i*2]<=10050);
    assert(abs(output[i*2+1]+output[i*2])<=2);
  }
}
static bool settled(unsigned frames) {
  return abs(output[(frames-1)*2]-10000)<=50;
}
static uint32_t queued_natives(void) {
  RtlApuLock();
  const uint32_t queued=RtlAudioQueuedNatives();
  RtlApuUnlock();
  return queued;
}
static void rates_and_reset(void) {
  const int rates[]={32040,44100,48000};
  for(unsigned rate=0;rate<3;++rate) {
    start(rates[rate]);
    const int block=rates[rate]/60;
    /* Cold start: the bridge's startup gate holds silence until its cushion
     * (four 534-native frames) has arrived, while still draining the FIFO. */
    const uint64_t priming=stats().output_priming;
    produce(534);render(block);
    assert(output[(block-1)*2]==0 && stats().output_priming>priming);
    for(int i=0;i<4;++i) { produce(534);render(block); }
    const uint64_t underflows=stats().output_underflows;
    for(int i=0;i<600;++i) { produce(534);render(block); }
    assert(settled(block));
    assert(stats().output_underflows==underflows);
    assert(overlay_blocks>600 && overlay_rate==(uint32_t)rates[rate]);
    /* Ten seconds of guest frames against the device rate: the bridge holds
     * its cushion instead of draining or filling without bound. */
    const uint32_t queued=queued_natives();
    assert(queued>1000 && queued<4096);
    /* A state load replaces the queue: delivery re-primes behind a fresh
     * cushion and resumes without underflows. */
    rtl_reset_audio_delivery();
    for(int i=0;i<5;++i) { produce(534);render(block); }
    for(int i=0;i<120;++i) { produce(534);render(block); }
    assert(settled(block) && stats().output_underflows==underflows);
  }
}
static void starvation_recovery(void) {
  start(32040);
  for(int i=0;i<10;++i) { produce(534);render(534); }
  const uint64_t underflows=stats().output_underflows;
  /* The producer stops (a pause or menu): delivery conceals briefly, then
   * fades to silence and counts the shortage. */
  for(int call=0;call<40;++call) render(534);
  assert(output[533*2]==0 && stats().output_underflows>underflows);
  /* The drained bridge restarts behind a full cushion once frames return. */
  for(int i=0;i<10;++i) { produce(534);render(534); }
  assert(settled(534));
}
static void turbo_keeps_latency_bounded(void) {
  const int rates[]={32040,44100,48000};
  for(unsigned rate=0;rate<3;++rate) {
    start(rates[rate]);
    const int block=rates[rate]/60;
    for(int i=0;i<10;++i) { produce(534);render(block); }
    const uint64_t discarded=stats().fast_forward_discarded;
    RtlAudioSetFastForward(true);
    /* Ten guest frames per device block: only the newest natives that fit
     * the cushion enter the bridge. */
    for(int i=0;i<30;++i) { produce(5340);render(block); }
    assert(queued_natives()<=2136+534 && stats().fast_forward_discarded>discarded);
    RtlAudioSetFastForward(false);
    for(int i=0;i<60;++i) { produce(534);render(block); }
    assert(settled(block));
  }
}
static int player_inits;
static void count_init(SpcPlayer *p) { (void)p; ++player_inits; }
static void console_reset_audio(void) {
  /* create_spc_player is optional: a reset must not touch a NULL player
   * and must still release the APU lock and re-arm delivery priming. */
  start(32040);
  for(int i=0;i<10;++i) { produce(534);render(534); }
  g_spc_player=NULL;
  g_audio_fast_forward=true;
  rtl_reset_audio_state();
  assert(apu_lock_depth==0);
  assert(!g_audio_fast_forward && !s_audio_bridge_primed);
  static SpcPlayer player={.initialize=count_init};
  g_spc_player=&player;
  rtl_reset_audio_state();
  assert(apu_lock_depth==0 && player_inits==1);
  g_spc_player=NULL;
}
static void delivery_report(void) {
  char json[768];
  assert(RtlAudioDeliveryStatsJson(json,sizeof(json))>0 && apu_lock_depth==0);
  assert(strstr(json,"\"core\":\"recomp-audio-core\"") && strstr(json,"\"open\":true"));
}
int main(void) {
  rates_and_reset();starvation_recovery();turbo_keeps_latency_bounded();
  console_reset_audio();delivery_report();
  puts("audio delivery: recomp-audio-core priming, rates, reset, starvation recovery, turbo latency, producer isolation and console reset passed");
  return 0;
}
