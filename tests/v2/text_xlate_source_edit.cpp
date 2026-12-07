#include "../../runner/src/snes_text_xlate.cpp"
#include "program_sources.h"
#include "sha256.h"
extern "C" {
#include "rnet_sha256.h"
Snes *g_snes;
Ppu *g_ppu;
int g_recomp_stack_top;
int cpu_entry_frame(int slot,uint16_t *s,uint8_t *hrv,int *tail) {(void)slot;(void)s;(void)hrv;(void)tail;return 0;}
void sha256_compute(const uint8_t *p,size_t n,uint8_t out[32]) {rnet_sha256_compute(p,n,out);}
}
static RecompReturn body(CpuState *) {return RECOMP_RETURN_NORMAL;}
static const DispatchEntry dispatch[]={{0x8000,{nullptr,nullptr,nullptr,body},0}};
static SnesProgramModule module={.id="main",.dispatch=dispatch,.dispatch_count=1};
static const DispatchEntry *selected;
extern "C" const SnesProgramModule *snes_program_module_find(const char *) {return &module;}
extern "C" void cpu_select_program(const DispatchEntry *p,unsigned n,const RamRoutineGuard *,unsigned) {selected=n?p:nullptr;}
extern "C" void cpu_select_program_resumes(const AotResumeEntry *,unsigned) {}
int main() {
 uint8_t image[64]={0};image[1]=0x11;
 Cart cart={};cart.rom=image;cart.romSize=cart.romImageSize=64;
 Snes machine={};machine.cart=&cart;g_snes=&machine;
 SnesSourceSpan span={.offset=1,.length=1,.available=1};sha256_compute(image+1,1,span.sha256);
 const uint32_t ids[]={0};const SnesSourceInstruction instructions[]={{1,1}};
 const SnesProgramFacts facts={.mapping_buffer_size=64};
 const SnesSourceNode nodes[]={ {.pc24=0x8000,.span_count=1,.instruction_count=1,
  .exact_size=UINT32_MAX,.mx=3,.flags=SNES_SOURCE_COMPILED,.name="body",.function=body} };
 SnesProgramSources sources={.program=&module,.nodes=nodes,.node_count=1,.spans=&span,
  .span_count=1,.node_spans=ids,.instructions=instructions,.facts=&facts,.image_size=64};
 sha256_compute(image,64,sources.image_sha256);snes_program_sources_register(&sources);
 snes_program_sources_apply(&module,image,64,"translation fixture");
 if(selected!=dispatch)return 2;
 state().language="fr";state().default_lang="en";
 Patch patch;patch.kind="rom";patch.address=1;patch.source={0x11};patch.target["fr"]={0x22};
 apply_rom_patch(patch);
 if(image[1]!=0x22 || (selected && selected[0].variant[3])) {
  fprintf(stderr,"translation write did not invalidate native source\n");return 1;
 }
 snes_program_sources_begin();return 0;
}
