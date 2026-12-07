#include "program_sources.h"
#include "sha256.h"
#include "rnet_sha256.h"
#include <assert.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

/* Expected pre-fix failures are ordinary exits, never Windows crash dialogs. */
static void failed(int line,const char *condition) {
 fprintf(stderr,"line %d: %s\n",line,condition);exit(1);
}
#undef assert
#define assert(condition) ((condition)?(void)0:failed(__LINE__,#condition))

#define SIZE 65536
int g_recomp_stack_top;
static int native_frames = 1;
int cpu_entry_frame(int slot,uint16_t *s,uint8_t *hrv,int *tail) { (void)slot;(void)s;(void)hrv;(void)tail;return native_frames; }
void sha256_compute(const uint8_t *p,size_t n,uint8_t out[32]) {rnet_sha256_compute(p,n,out);}
static RecompReturn a(CpuState *c) {(void)c;return 0;}
static RecompReturn b(CpuState *c) {(void)c;return 0;}
static RecompReturn c(CpuState *p) {(void)p;return 0;}
static RecompReturn d(CpuState *p) {(void)p;return 0;}
static const DispatchEntry table[]={
 {0x8000,{0,0,0,a},0},{0x8010,{0,0,0,b},0},
 {0x8020,{0,0,0,c},0},{0x8030,{0,0,0,d},0}};
static SnesProgramModule program={.id="main",.dispatch=table,.dispatch_count=4};
static SnesProgramModule missing={.id="missing",.dispatch=table,.dispatch_count=4};
const SnesProgramModule *snes_program_module_find(const char *id) {return strcmp(id,"main")?&missing:&program;}
static const DispatchEntry *selected;
static unsigned selected_count;
void cpu_select_program(const DispatchEntry *p,unsigned n,const RamRoutineGuard *g,unsigned gn) {(void)g;(void)gn;selected=p;selected_count=n;}
void cpu_select_program_resumes(const AotResumeEntry *p,unsigned n) {(void)p;(void)n;}
static SnesSourceSpan spans[4];
static const uint32_t span_ids[]={0,3,1,3,2,3},dependencies[]={1,4};
#ifdef SNES_PROGRAM_SOURCES_FORMAT
#define INSTRUCTIONS(first,count) .instruction_start=first,.instruction_count=count,
static const SnesSourceInstruction instructions[]={{1,1},{5,1},{9,1},{60,1}};
static const SnesProgramFacts facts={.mapping=0,.mapping_buffer_size=SIZE,
 .vectors={0x8000,0x80d9,0x8601,0,0}};
#else
#define INSTRUCTIONS(first,count)
#endif
static SnesSourceNode nodes[]={
 {.pc24=0x8000,.span_start=0,.span_count=2,.dependency_count=2,INSTRUCTIONS(0,1) .exact_size=UINT32_MAX,.flags=1,.mx=3,.name="a",.function=a},
 {.pc24=0x8010,.span_start=2,.span_count=2,INSTRUCTIONS(1,1) .exact_size=UINT32_MAX,.flags=1,.mx=3,.name="b",.function=b},
 {.pc24=0x8020,.span_start=4,.span_count=2,INSTRUCTIONS(2,1) .exact_size=UINT32_MAX,.flags=3,.mx=3,.name="whole",.function=c},
 {.pc24=0x8030,INSTRUCTIONS(0,0) .exact_size=UINT32_MAX,.flags=3,.mx=3,.name="outside-body",.function=d},
 {.pc24=0x9000,INSTRUCTIONS(3,1) .exact_size=UINT32_MAX,.name="positive helper support"}};
static SnesProgramSources source={.program=&program,.nodes=nodes,.node_count=5,
 .spans=spans,.span_count=4,.node_spans=span_ids,.dependencies=dependencies,.image_size=SIZE,
#ifdef SNES_PROGRAM_SOURCES_FORMAT
 .instructions=instructions,.facts=&facts,
#endif
};
static void all_interpreted(void) {
 for(unsigned i=0;i<selected_count;++i)for(unsigned mx=0;mx<4;++mx)assert(!selected[i].variant[mx]);
 assert(snes_program_sources_fingerprint()[0]);
}
static void edit_byte(uint8_t *image,unsigned offset,uint8_t value) {
 SnesImageEdit edit;assert(snes_image_edit_begin(&edit,image,SIZE,"test edit"));
 edit.data[offset]=value;assert(snes_image_edit_commit(&edit));
}
int main(int argc,char **argv) {
 assert(argc==2);const char *which=argv[1];
 uint8_t *image=calloc(SIZE,1);assert(image);
 for(unsigned i=0;i<64;++i)image[i]=(uint8_t)i;
 image[0x7fd5]=0x20;image[0x7fdc]=0xff;image[0x7fdd]=0xff;
 image[0x7ffc]=0;image[0x7ffd]=0x80;
 image[0x7fea]=0xd9;image[0x7feb]=0x80;image[0x7fee]=1;image[0x7fef]=0x86;
 for(unsigned i=0;i<4;++i){spans[i].offset=i<3?1+4*i:40;spans[i].length=spans[i].available=1;sha256_compute(image+spans[i].offset,1,spans[i].sha256);}
 sha256_compute(image,SIZE,source.image_sha256);assert(snes_program_sources_register(&source));
 assert(snes_program_sources_apply(&program,image,SIZE,"initial"));assert(selected==table);
 if(!strcmp(which,"D3_instruction_sites")) {
  assert(snes_program_sources_require_interpreter(40,"probe-only site"));
  assert(snes_program_sources_last_image_hashes()==0);
  assert(selected[0].variant[3]==a && selected[1].variant[3]==b && selected[2].variant[3]==c);
  assert(!selected[3].variant[3]); /* Unknown postprocessed instructions stay conservative. */
  assert(snes_program_sources_require_interpreter(5,"callee instruction"));
  assert(!selected[0].variant[3] && !selected[1].variant[3]);
  assert(selected[2].variant[3]==c);
 } else if(!strcmp(which,"D3_support_callback")) {
  assert(snes_program_sources_require_interpreter(60,"positive helper instruction"));
  assert(!selected[0].variant[3] && selected[1].variant[3]==b && selected[2].variant[3]==c);
 } else if(!strcmp(which,"D4_checksum_mapping")) {
  nodes[2].flags=nodes[3].flags=1;
  edit_byte(image,0x7fde,1); /* Same mapping, different checksum: no byte consumer. */
  assert(selected==table);
  SnesImageEdit edit;assert(snes_image_edit_begin(&edit,image,SIZE,"new mapping"));
  edit.data[0xffd5]=0x21;edit.data[0xfffc]=0;edit.data[0xfffd]=0x90;
  edit.data[0xffdc]=0xff;edit.data[0xffdd]=0xff;
  assert(snes_image_edit_commit(&edit));all_interpreted();
 } else if(!strcmp(which,"D4_roots")) {
  nodes[2].flags=nodes[3].flags=1;
  edit_byte(image,0x7fea,0xd8);all_interpreted();
 } else if(!strcmp(which,"D8_labels")) {
  for(unsigned i=0;i<2048;++i)assert(snes_program_sources_describe_range(1000+i,1,"label"));
  assert(selected==table);
 } else if(!strcmp(which,"D8_requirements")) {
  for(unsigned i=0;i<257;++i)assert(snes_program_sources_require_interpreter(1000+i,"callback"));
  all_interpreted();
 } else if(!strcmp(which,"D8_pointer")) {
  uint8_t *other=malloc(SIZE);assert(other);memcpy(other,image,SIZE);
  assert(snes_program_sources_apply(&program,other,SIZE,"replacement image"));all_interpreted();
  snes_program_sources_begin();free(other);
 } else if(!strcmp(which,"D8_size")) {
  assert(snes_program_sources_apply(&program,image,SIZE-1,"changed size"));all_interpreted();
 } else if(!strcmp(which,"D8_metadata")) {
  assert(snes_program_sources_apply(&missing,image,SIZE,"missing metadata"));all_interpreted();
 } else if(!strcmp(which,"D8_edit_size")) {
  SnesImageEdit edit;assert(snes_image_edit_begin(&edit,image,SIZE,"mismatched edit"));
  edit.data[1]^=1;edit.size=SIZE/2;assert(snes_image_edit_commit(&edit));
  assert(image[1]==0);all_interpreted();
 } else if(!strcmp(which,"D6_data_only")) {
  /* Whole/unknown bodies make immediate edits unsafe until already excluded. */
  nodes[2].flags=1;nodes[3].flags=0;
  SnesImageEdit edit;assert(snes_image_edit_begin(&edit,image,SIZE,"immediate data"));
  edit.data[100]^=1;assert(snes_image_edit_is_data_only(&edit));
  edit.data[5]^=1;assert(!snes_image_edit_is_data_only(&edit));edit.data[5]^=1;
  edit.data[60]^=1;assert(!snes_image_edit_is_data_only(&edit));edit.data[60]^=1;
  edit.data[40]^=1;assert(!snes_image_edit_is_data_only(&edit));edit.data[40]^=1;
  edit.data[0x7fdc]^=1;assert(!snes_image_edit_is_data_only(&edit));
  snes_image_edit_cancel(&edit);
 } else if(!strcmp(which,"D6_interpreter_depth")) {
  g_recomp_stack_top=2;native_frames=0;edit_byte(image,5,0xff);g_recomp_stack_top=0;
  assert(snes_program_sources_unsafe_commits()==0);
 } else if(!strcmp(which,"D6_native_depth")) {
  g_recomp_stack_top=2;edit_byte(image,5,0xff);g_recomp_stack_top=0;
#ifdef SNES_PROGRAM_SOURCES_FORMAT
  assert(snes_program_sources_unsafe_commits()==1);
#else
  assert(!"selection-flipping native-depth commits were not counted");
#endif
 } else abort();
 snes_program_sources_begin();free(image);return 0;
}
