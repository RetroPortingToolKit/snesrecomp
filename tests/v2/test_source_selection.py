"""Exercise the real plan selector and guarded later writes, without a ROM."""
import hashlib
import os
from pathlib import Path
import re
import subprocess
import sys

import pytest

from test_hle_func_seam import _compiler

REPO_ROOT = Path(__file__).resolve().parents[2]
# v2_analyze lives in tools/; make this file runnable on its own (pytest
# test_source_selection.py) rather than relying on another test's import.
if str(REPO_ROOT / 'tools') not in sys.path:
    sys.path.insert(0, str(REPO_ROOT / 'tools'))


SELECTOR_STUBS = r'''
#include "program_sources.h"
#include "sha256.h"
#include "rnet_sha256.h"
#include <assert.h>
#include <string.h>
int g_recomp_stack_top;
int cpu_entry_frame(int slot,uint16_t *s,uint8_t *hrv,int *tail) {(void)slot;(void)s;(void)hrv;(void)tail;return 0;}
void sha256_compute(const uint8_t *p,size_t n,uint8_t out[32]) { rnet_sha256_compute(p,n,out); }
'''


def _build_selector(cc, tmp_path, source):
    cfile, exe = tmp_path / 'selection.c', tmp_path / 'selection.exe'
    cfile.write_text(source)
    runner = REPO_ROOT / 'runner/src'
    auth = REPO_ROOT / 'lib/recomp-net/src/auth'
    subprocess.run([cc, '-std=c11', '-Wall', '-Wextra', '-Werror', '-I', str(runner),
                    '-I', str(auth), str(cfile), str(runner / 'program_sources.c'), str(runner / 'program_source_cover.c'),
                    str(auth / 'rnet_sha256.c'), '-o', str(exe)], check=True)
    return exe


def test_exit_report_is_bounded_unless_asked(tmp_path):
    '''2400 excluded routines cost a session's log a dozen lines: which set, the
    first names and the main causes. The whole list is there when asked for.'''
    cc = _compiler()
    if not cc:
        pytest.skip('C compiler required')
    exe = _build_selector(cc, tmp_path, SELECTOR_STUBS + r'''
#include <stdlib.h>
enum { N = 3000, SPANS = 20 };
static RecompReturn body(CpuState *c) {(void)c;return 0;}
static DispatchEntry table[N];
static SnesProgramModule module={.id="main",.dispatch=table,.dispatch_count=N};
const SnesProgramModule *snes_program_module_find(const char *id) {(void)id;return &module;}
void cpu_select_program(const DispatchEntry *d,unsigned n,const RamRoutineGuard *g,unsigned gn) {(void)d;(void)n;(void)g;(void)gn;}
void cpu_select_program_resumes(const AotResumeEntry *r,unsigned n) {(void)r;(void)n;}
static SnesSourceSpan spans[SPANS];
static SnesSourceNode nodes[N];
static uint32_t ids[N], dependencies[N];
static char names[N][80];
static const SnesProgramFacts facts={.mapping_buffer_size=64};
int main(int argc,char **argv) {
 uint8_t image[64], pinned[32];
 for(unsigned i=0;i<64;++i) image[i]=(uint8_t)i;
 sha256_compute(image,64,pinned);
 for(unsigned i=0;i<SPANS;++i) {spans[i].offset=i;spans[i].length=spans[i].available=1;sha256_compute(image+i,1,spans[i].sha256);}
 /* Span k has 10*k direct readers; every other routine calls its predecessor. */
 for(unsigned i=0,k=0,left=0;i<N;++i) {
  snprintf(names[i],sizeof(names[i]),"Some_Long_Routine_Name_To_Report_%04u_M0X0",i);
  table[i]=(DispatchEntry){0x8000+i,{0,0,0,body},0};
  while(!left && k<SPANS) left=10*++k-10;
  nodes[i]=(SnesSourceNode){.pc24=0x8000+i,.span_start=i,.dependency_start=i,.exact_size=UINT32_MAX,.mx=3,.flags=1,.name=names[i],.function=body};
  if(left) {ids[i]=k-1;nodes[i].span_count=1;--left;}
  else {dependencies[i]=i-1;nodes[i].dependency_count=1;}
 }
 SnesProgramSources p={.program=&module,.nodes=nodes,.node_count=N,.spans=spans,.span_count=SPANS,.node_spans=ids,.dependencies=dependencies,.facts=&facts,.image_size=64};
 memcpy(p.image_sha256,pinned,32);
 assert(snes_program_sources_register(&p));
 if(argc>1) for(unsigned i=(unsigned)atoi(argv[1]);i<SPANS;++i) image[i]^=0x80;
 assert(snes_program_sources_apply(&module,image,64,"test"));
 printf("count %u\n",snes_program_sources_invalidated());
 fflush(stdout);
 snes_program_sources_report(stdout);
 snes_program_sources_begin();return 0;
}
''')
    env = {k: v for k, v in os.environ.items() if k != 'SNESRECOMP_PROGRAM_SOURCES_REPORT'}

    def report(*args, **extra):
        out = subprocess.run([str(exe), *args], check=True, capture_output=True, text=True, env={**env, **extra}).stdout
        lines = out.splitlines()
        at = next(i for i, line in enumerate(lines) if line.startswith('count '))
        return int(lines[at].split()[1]), lines[at + 1:]

    count, lines = report('1')
    assert count > 2000
    assert len(lines) <= 12 and sum(map(len, lines)) < 2048, lines
    assert lines[0].startswith(f'[program-sources] exit excluded={count} fingerprint=')
    summary = re.fullmatch(r'\[program-sources\] invalidated routines=(\d+) set=([0-9a-f]{32}) first: (.*)', lines[2])
    assert summary and int(summary[1]) == count and len(summary[3].split(', ')) == 8, lines
    causes = [re.fullmatch(r'\[program-sources\] invalidated (\d+)x: (.*)', line).groups() for line in lines[3:]]
    # Every routine is counted once, by its own cause and not by its callers.
    assert sum(int(n) for n, _ in causes) == count
    assert [int(n) for n, _ in causes[1:8]] == [180, 170, 160, 150, 140, 130, 120], causes
    assert causes[0][1].startswith('span 0x13+0x1 differs') and ' via ' not in causes[0][1]
    assert causes[8][1] == '11 other causes (SNESRECOMP_PROGRAM_SOURCES_REPORT=full lists every routine)', causes
    # The digest names the set: the same for the same image, another for another.
    assert report('1')[1][2] == lines[2]
    assert report('10')[1][2].split('set=')[1].split()[0] != summary[2]
    # Nothing excluded: no line about it.
    assert len(report()[1]) == 2 and report()[0] == 0
    # Asked for: the summary as before, then every routine.
    full = report('1', SNESRECOMP_PROGRAM_SOURCES_REPORT='full')[1]
    assert full[:len(lines)] == lines and len(full) == len(lines) + count
    assert sum(' via ' in line for line in full[len(lines):]) > 500
    assert report('1', SNESRECOMP_PROGRAM_SOURCES_REPORT='1')[1] == lines


def test_plan_selection_and_guarded_later_writes(tmp_path):
    cc = _compiler()
    if not cc:
        pytest.skip('C compiler required')
    image = bytes(range(64))
    array = lambda data: '{' + ','.join(str(b) for b in data) + '}'
    source = SELECTOR_STUBS + r'''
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
    subprocess.run([str(_build_selector(cc, tmp_path, source))], check=True)


# beads-8wg.2.289: unsuffixed host aliases (I_NMI, I_RESET, ...) used to call
# `{name}_M{m}X{x}` directly, so a body excluded by source selection still ran
# when the host entered it. The fixture is a native NMI that JSRs a callee
# storing an immediate; mutating that immediate must stop the alias from ever
# executing the stale compiled NMI.
def _generate_with_host_aliases(image, cfg_text, funcs_h, directory):
    from v2_analyze import _load_cfgs, build_manifest_native
    from v2.program_emit import emit_program
    directory.mkdir()
    cfg = directory / 'cfg'
    cfg.mkdir()
    (cfg / 'bank00.cfg').write_text('bank = 00\n' + cfg_text, encoding='utf-8')
    (cfg / 'funcs.h').write_text(funcs_h, encoding='utf-8')
    rom = directory / 'fixture.sfc'
    rom.write_bytes(image)
    manifest, helpers, inline, _ = build_manifest_native(
        rom_path=rom, cfg_dir=cfg, all_cfg_roots=True,
        collect_source_reads=True, max_insns=256)
    out = directory / 'generated'
    emit_program(
        rom=image, parsed=_load_cfgs(cfg), manifest=manifest,
        dispatch_helpers=helpers, inline_arg_map=inline,
        out_dir=out, manifest_text=manifest.to_json(),
        generator_digest='fixture', config_digest='fixture',
        analysis_input_digest='fixture', instruction_blocks=True,
        region_paced=False, aot_resume=False,
        callee_exit_mx={(k.pc24, k.m, k.x): v for k, v in manifest.exit_modes.items()},
        callee_exit_mx_modes={(k.pc24, k.m, k.x): v for k, v in manifest.exit_mode_sets.items()})
    return rom, cfg, out


def test_host_interrupt_alias_honours_source_selection(tmp_path, monkeypatch):
    from copy import deepcopy
    from _helpers import make_lorom_bank0
    from v2 import codegen
    for name in ('_NAME_RESOLVER', '_UNRESOLVED_CALL_TARGETS', '_ROM_SIZE',
                 '_REJECTED_CALL_TARGETS', '_FORCE_VARIANT_AT', '_CURRENT_SOURCE_PC24',
                 '_TRAMPOLINE_RETURNS', '_VALID_VARIANTS',
                 '_VALID_VARIANTS_AUTHORITATIVE', '_EMITTED_NAMES'):
        monkeypatch.setattr(codegen, name, deepcopy(getattr(codegen, name)))
    cc = _compiler()
    if not cc:
        pytest.skip('C compiler required')
    image = bytearray(make_lorom_bank0({
        0x8000: bytes.fromhex('20 00 90 40'),     # NMI: JSR $9000; RTI
        0x9000: bytes.fromhex('A9 01 85 40 60'),  # LDA #$01; STA $40; RTS
    }))
    image[0x7FEA:0x7FEC] = bytes([0x00, 0x80])   # native NMI vector
    image[0x7FFC:0x7FFE] = bytes([0x00, 0x80])   # reset vector
    rom, cfg, out = _generate_with_host_aliases(
        bytes(image),
        'func Interrupt_NMI 8000 entry_mx:1,1\nfunc Callee 9000 entry_mx:1,1\n',
        'void Interrupt_NMI(CpuState *cpu);  /* $00:8000 alias */\n',
        tmp_path / 'project')
    bank = (out / 'bank00_v2.c').read_text(encoding='utf-8')
    alias = bank[bank.index('void Interrupt_NMI(CpuState *cpu) {'):]
    alias = alias[:alias.index('\n}\n')]
    # The alias consults the selection (cached by generation) and never
    # binds a compiled variant directly.
    assert 'cpu_selected_variants(0x008000u, _sel)' in alias
    assert '_sel_generation != g_cpu_program_generation' in alias
    assert 'interp_tier_dispatch_interrupt(cpu, 0x008000u)' in alias
    assert '_M1X1(cpu)' not in alias
    # The mutation proof below relies on the generated dependency edge.
    graph = __import__('json').loads((out / 'source_reads.json').read_text())
    assert '009000:M1X1' in graph['nodes']['008000:M1X1']['dependencies']

    runner = REPO_ROOT / 'runner/src'
    auth = REPO_ROOT / 'lib/recomp-net/src/auth'
    exe = tmp_path / 'alias_selection.exe'
    flags = ['-std=c11', '-O1', '-Wall', '-Wno-unused-function',
             '-ffunction-sections', '-fdata-sections',
             '-I', str(runner), '-I', str(runner / 'snes'), '-I', str(auth),
             '-I', str(cfg)]
    import sys
    flags += ['-Wl,-dead_strip'] if sys.platform == 'darwin' else ['-Wl,--gc-sections']
    sources = [REPO_ROOT / 'tests/v2/host_alias_selection_harness.c',
               out / 'bank00_v2.c', out / 'dispatch_v2.c', out / 'module_v2.c',
               out / 'source_reads_v2.c', runner / 'cpu_state.c',
               runner / 'program_module.c', runner / 'program_sources.c', runner / 'program_source_cover.c',
               auth / 'rnet_sha256.c']
    built = subprocess.run([cc, *flags, *map(str, sources), '-o', str(exe)],
                           capture_output=True, text=True, timeout=300)
    assert built.returncode == 0, built.stdout + built.stderr
    ran = subprocess.run([str(exe), str(rom)], capture_output=True, text=True, timeout=60)
    assert ran.returncode == 0, ran.stdout + ran.stderr
    assert 'host alias selection: ok' in ran.stdout


def test_wram_host_alias_resolves_through_ram_guard_per_call():
    from v2.emit_bank import emit_host_alias
    alias = emit_host_alias('RamRoutine', 0x7F8000, False)
    assert 'cpu_selected_variant_guarded(cpu, 0x7f8000u)' in alias
    assert '_sel_generation' not in alias
    rom_alias = emit_host_alias('I_RESET', 0x008000, False)
    assert 'cpu_selected_variant_guarded' not in rom_alias
