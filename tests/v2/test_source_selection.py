"""Exercise the real plan selector and guarded later writes, without a ROM."""
import hashlib
from pathlib import Path
import subprocess

import pytest

from test_hle_func_seam import _compiler

REPO_ROOT = Path(__file__).resolve().parents[2]


def test_plan_selection_and_guarded_later_writes(tmp_path):
    cc = _compiler()
    if not cc:
        pytest.skip('C compiler required')
    image = bytes(range(64))
    array = lambda data: '{' + ','.join(str(b) for b in data) + '}'
    source = r'''
#include "program_sources.h"
#include "sha256.h"
#include "rnet_sha256.h"
#include <assert.h>
#include <string.h>
int g_recomp_stack_top;
int cpu_entry_frame(int slot,uint16_t *s,uint8_t *hrv,int *tail) {(void)slot;(void)s;(void)hrv;(void)tail;return 0;}
void sha256_compute(const uint8_t *p,size_t n,uint8_t out[32]) { rnet_sha256_compute(p,n,out); }
static RecompReturn a(CpuState *c) {(void)c;return 0;}
static RecompReturn b(CpuState *c) {(void)c;return 0;}
static RecompReturn c(CpuState *p) {(void)p;return 0;}
static const DispatchEntry table[]={{0x8000,{0,0,0,a},0},{0x8010,{0,0,0,b},0},{0x8020,{0,0,0,c},0}};
static const AotResumeEntry resumes[]={{0x8001,3,a},{0x8011,3,b},{0x8021,3,c}};
static SnesProgramModule plain={.id="main",.dispatch=table,.dispatch_count=3,.resumes=resumes,.resume_count=3};
static const DispatchEntry whole_table[]={{0x8030,{0,0,0,a},0}};
static SnesProgramModule whole={.id="whole",.dispatch=whole_table,.dispatch_count=1};
const SnesProgramModule *snes_program_module_find(const char *id) {return strcmp(id,"main")?0:&plain;}
static const DispatchEntry *selected;
static unsigned resume_count;
void cpu_select_program(const DispatchEntry *d,unsigned n,const RamRoutineGuard *g,unsigned gn) {(void)n;(void)g;(void)gn;selected=d;}
void cpu_select_program_resumes(const AotResumeEntry *r,unsigned n) {(void)r;resume_count=n;}
static SnesSourceSpan spans[3];
static const uint32_t ids[]={0,1,2}, dependencies[]={1};
static const SnesSourceInstruction instructions[]={ {1,1},{5,1},{9,1} };
static const SnesProgramFacts facts={.mapping_buffer_size=64};
static const SnesSourceNode nodes[]={
 {.pc24=0x8000,.span_start=0,.span_count=1,.dependency_count=1,.instruction_start=0,.instruction_count=1,.exact_size=UINT32_MAX,.mx=3,.flags=1,.name="a",.function=a},
 {.pc24=0x8010,.span_start=1,.span_count=1,.instruction_start=1,.instruction_count=1,.exact_size=UINT32_MAX,.mx=3,.flags=1,.name="b",.function=b},
 {.pc24=0x8020,.span_start=2,.span_count=1,.instruction_start=2,.instruction_count=1,.exact_size=UINT32_MAX,.mx=3,.flags=1,.name="c",.function=c}};
static const SnesSourceBound virtual_bound[]={ {1000,1} };
static const SnesSourceNode virtual_node[]={ {.pc24=0x8030,.bound_count=1,.exact_size=1000,.flags=3,.mx=3,.name="virtual",.function=a} };
int main(void) {
 uint8_t image[64]=IMAGE, original[64]=IMAGE;
 for(unsigned i=0;i<3;++i) {spans[i].offset=1+4*i;spans[i].length=spans[i].available=1;sha256_compute(image+1+4*i,1,spans[i].sha256);}
 SnesProgramSources p={.program=&plain,.nodes=nodes,.node_count=3,.spans=spans,.span_count=3,.node_spans=ids,.dependencies=dependencies,.instructions=instructions,.facts=&facts,.image_size=64,.image_sha256=HASH};
 SnesProgramSources v={.program=&whole,.nodes=virtual_node,.node_count=1,.bounds=virtual_bound,.facts=&facts,.image_size=64,.image_sha256=HASH};
 assert(snes_program_sources_register(&p));assert(snes_program_sources_register(&v));
 for(unsigned i=0;i<2048;++i) assert(snes_program_sources_describe_range(5,1,"external plan entry"));
 assert(snes_program_sources_apply(&plain,image,64,"unchanged"));
 assert(selected==table && resume_count==3 && snes_program_sources_invalidated()==0);
 char fingerprint[65];memcpy(fingerprint,snes_program_sources_fingerprint(),65);
 SnesImageEdit edit;
 assert(snes_image_edit_begin(&edit,image,64,"arbitrary external patch range"));edit.data[5]^=1;
 assert(snes_image_edit_commit(&edit));
 assert(!selected[0].variant[3] && !selected[1].variant[3] && selected[2].variant[3]==c);
 assert(resume_count==1 && snes_program_sources_invalidated()==2 && snes_program_sources_last_span_checks()==1);
 assert(strcmp(fingerprint,snes_program_sources_fingerprint()));
 assert(snes_image_edit_begin(&edit,image,64,"restore"));edit.data[5]=original[5];assert(snes_image_edit_commit(&edit));
 assert(selected==table && resume_count==3 && !strcmp(fingerprint,snes_program_sources_fingerprint()));
 assert(snes_image_edit_begin(&edit,image,64,"unread data"));edit.data[63]^=1;assert(snes_image_edit_commit(&edit));
 assert(selected==table && !snes_program_sources_invalidated() && !snes_program_sources_last_span_checks());
 assert(snes_image_edit_begin(&edit,image,64,"conflict"));edit.expected[0]^=1;edit.data[1]^=1;
 uint8_t before[64];memcpy(before,image,64);assert(!snes_image_edit_commit(&edit));assert(!memcmp(before,image,64));
 assert(snes_program_sources_require_interpreter(5,"stateful interpreter callback"));
 assert(snes_program_sources_invalidated()==2 && resume_count==1);
 snes_program_sources_begin();memcpy(image,original,64);
 assert(snes_program_sources_apply(&whole,image,64,"unchanged virtual analysis buffer"));
 assert(selected==whole_table && !snes_program_sources_invalidated());
 assert(snes_image_edit_begin(&edit,image,64,"changed image"));edit.data[63]^=1;assert(snes_image_edit_commit(&edit));
 assert(!selected[0].variant[3] && snes_program_sources_invalidated()==1);
 snes_program_sources_begin();return 0;
}
'''.replace('IMAGE', array(image)).replace('HASH', array(hashlib.sha256(image).digest()))
    cfile = tmp_path / 'selection.c'
    cfile.write_text(source)
    exe = tmp_path / 'selection.exe'
    runner = REPO_ROOT / 'runner/src'
    auth = REPO_ROOT / 'lib/recomp-net/src/auth'
    subprocess.run([cc, '-std=c11', '-Wall', '-Wextra', '-Werror', '-I', str(runner),
                    '-I', str(auth), str(cfile), str(runner / 'program_sources.c'),
                    str(auth / 'rnet_sha256.c'), '-o', str(exe)], check=True)
    subprocess.run([str(exe)], check=True)
