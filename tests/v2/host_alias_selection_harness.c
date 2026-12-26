/* Host-alias selection harness (tests/v2/test_source_selection.py).
 *
 * Links the REAL generated bank/dispatch/source-metadata of an NMI -> callee
 * fixture with the real cpu_state.c, program_module.c and program_sources.c.
 * Only the interpreter tier and host bookkeeping are fakes: the interpreter
 * fake records that it was entered and executes nothing, so any write the
 * fixture's compiled bodies make proves those bodies ran.
 *
 * argv[1] = fixture ROM. Exit status 0 = every assertion held. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cpu_state.h"
#include "common_cpu_infra.h"
#include "program_module.h"
#include "program_sources.h"
#include "sha256.h"
#include "rnet_sha256.h"
#include "snes/cart.h"
#include "snes/snes.h"

#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); exit(1); } } while (0)
#define UNEXPECTED(name) do { fprintf(stderr, "unexpected call: %s\n", name); exit(2); } while (0)

void sha256_compute(const uint8_t *p, size_t n, uint8_t out[32]) { rnet_sha256_compute(p, n, out); }

/* ---- host state the generated code and cpu_state.c link against ---- */
uint8 g_ram[0x20000];
uint8 *g_sram;
int g_sram_size;
uint8_t g_memsel;
Snes *g_snes;
int snes_frame_counter;
uint64_t g_main_cpu_cycles_estimate, g_apu_pace_cycles_estimate;
uint32_t g_interp_wlog_pc24, g_interp816_cur_pc;
const char *g_last_recomp_func = "host_alias_selection_harness";
int g_recomp_stack_top;
uint16_t g_cpu_entry_s[256];

void RecompStackPush(const char *name) { (void)name; ++g_recomp_stack_top; }
void RecompStackPop(void) { --g_recomp_stack_top; }
void RecompStackPopYield(void) { --g_recomp_stack_top; }
void WatchdogCheck(void) {}
void cpu_interrupt_context_enter(void) {}
void cpu_interrupt_context_leave(void) {}
int cpu_take_tailcall_return_context(uint16_t *entry_s, uint8_t *hrv) { (void)entry_s; (void)hrv; return 0; }
int cpu_entry_frame(int slot, uint16_t *entry_s, uint8_t *hrv, int *tail) {
    (void)slot; (void)entry_s; (void)hrv; (void)tail; return 0;
}
int cpu_resolve_ancestor_skip(uint16_t ret_s) { (void)ret_s; return -1; }
void cpu_arm_aot_resume(uint32_t pc24, uint16_t entry_s, uint8_t hrv) {
    (void)pc24; (void)entry_s; (void)hrv; UNEXPECTED("cpu_arm_aot_resume");
}
uint32_t cpu_take_aot_resume(uint16_t *entry_s, uint8_t *hrv) { (void)entry_s; (void)hrv; return 0; }
int interp_bridge_lle_master_deadline_reached(const CpuState *cpu) { (void)cpu; return 0; }
int interp_bridge_has_direct_paired_bounce(void) { return 0; }
void interp_bridge_select_idle_loops(const IdleLoopTable *table) { (void)table; }
int interp_bridge_return_targets_owner(uint16 ret_s, uint16 post_s) { (void)ret_s; (void)post_s; return 0; }
/* RTI of a host-called interrupt alias: the host boundary. */
RecompReturn interp_bridge_aot_rti(CpuState *cpu, uint32 popped_pc24) {
    (void)cpu; (void)popped_pc24; return RECOMP_RETURN_NORMAL;
}
/* The fixture writes no $420B, so no DMA waits for a first fetch. */
void cpu_aot_fetch_dma(CpuState *cpu, uint16 pc) { (void)cpu; (void)pc; UNEXPECTED("cpu_aot_fetch_dma"); }
RecompReturn interp_bridge_lle_yield_unwind(CpuState *cpu, uint32 pc) { (void)cpu; (void)pc; UNEXPECTED("yield"); return 0; }

/* ---- interpreter tier fake: records entry, executes nothing ---- */
static int s_lle_calls, s_lle_interrupt_calls;
static uint32 s_lle_pc;
RecompReturn interp_tier_dispatch(CpuState *cpu, uint32 pc) { (void)cpu; ++s_lle_calls; s_lle_pc = pc; return RECOMP_RETURN_NORMAL; }
RecompReturn interp_tier_dispatch_interrupt(CpuState *cpu, uint32 pc) {
    (void)cpu; ++s_lle_interrupt_calls; s_lle_pc = pc; return RECOMP_RETURN_NORMAL;
}
RecompReturn interp_tier_dispatch_tail(CpuState *cpu, uint32 t, uint32 s, uint16 e, uint8 h) {
    (void)cpu; (void)t; (void)s; (void)e; (void)h; UNEXPECTED("interp_tier_dispatch_tail"); return 0;
}
RecompReturn interp_tier_dispatch_popped_return(CpuState *cpu, uint32 t, uint32 s, uint16 e) {
    (void)cpu; (void)t; (void)s; (void)e; UNEXPECTED("interp_tier_dispatch_popped_return"); return 0;
}
RecompReturn interp_tier_dispatch_rewritten_return(CpuState *cpu, uint32 pc, uint32 site) {
    (void)cpu; (void)pc; (void)site; UNEXPECTED("interp_tier_dispatch_rewritten_return"); return 0;
}
RecompReturn interp_tier_run_call(CpuState *cpu, uint32 t, uint32 s) {
    (void)cpu; (void)t; (void)s; UNEXPECTED("interp_tier_run_call"); return 0;
}
RecompReturn interp_tier_run_call_frame(CpuState *cpu, uint32 t, uint32 s, uint8 f, uint32 *r) {
    (void)cpu; (void)t; (void)s; (void)f; (void)r; UNEXPECTED("interp_tier_run_call_frame"); return 0;
}

/* ---- bus pieces the fixture never reaches (WRAM-only accesses) ---- */
uint8 ReadRegOpenBus(uint16 reg, uint8 open_bus) { (void)reg; (void)open_bus; UNEXPECTED("ReadRegOpenBus"); return 0; }
uint16 ReadRegWord(uint16 reg) { (void)reg; UNEXPECTED("ReadRegWord"); return 0; }
void WriteReg(uint16 reg, uint8 value) { (void)reg; (void)value; UNEXPECTED("WriteReg"); }
void WriteRegWord(uint16 reg, uint16 value) { (void)reg; (void)value; UNEXPECTED("WriteRegWord"); }
uint8 *RomPtr(uint32 addr) { (void)addr; UNEXPECTED("RomPtr"); return NULL; }
uint8_t *cart_getRomPtr(Cart *cart, uint8_t bank, uint16_t adr) { (void)cart; (void)bank; (void)adr; return NULL; }
void cart_note_cpu_bus(Cart *cart, uint8_t bank, uint16_t address) { (void)cart; (void)bank; (void)address; }
uint8_t cart_read(Cart *cart, uint8_t bank, uint16_t adr) { (void)cart; (void)bank; (void)adr; UNEXPECTED("cart_read"); return 0; }
void cart_write(Cart *cart, uint8_t bank, uint16_t adr, uint8_t val) {
    (void)cart; (void)bank; (void)adr; (void)val; UNEXPECTED("cart_write");
}

void Interrupt_NMI(CpuState *cpu);
void Callee(CpuState *cpu);

static void fresh_cpu(CpuState *cpu) {
    memset(cpu, 0, sizeof(*cpu));
    cpu->ram = g_ram;
    cpu->m_flag = 1; cpu->x_flag = 1;
    cpu->S = 0x1FF;
}

int main(int argc, char **argv) {
    CHECK(argc == 2);
    static uint8_t image[0x8000];
    FILE *f = fopen(argv[1], "rb");
    CHECK(f && fread(image, 1, sizeof(image), f) == sizeof(image));
    fclose(f);
    const SnesProgramModule *main_module = snes_program_module_find("main");
    CHECK(main_module);
    snes_program_sources_apply(main_module, image, sizeof(image), "fixture");
    CHECK(snes_program_sources_invalidated() == 0);

    static CpuState cpu;
    /* 1. Unchanged image: the alias runs the selected compiled NMI, whose
     *    compiled callee stores LDA #$01 to $40. */
    unsigned refreshes = cpu_selected_variant_refreshes();
    fresh_cpu(&cpu); g_ram[0x40] = 0;
    Interrupt_NMI(&cpu);
    CHECK(g_ram[0x40] == 1);
    CHECK(s_lle_calls == 0 && s_lle_interrupt_calls == 0);
    CHECK(cpu_selected_variant_refreshes() == refreshes + 1);
    /* Repeated calls under the same selection are a cached compare only. */
    for (int i = 0; i < 100; ++i) { fresh_cpu(&cpu); Interrupt_NMI(&cpu); }
    CHECK(cpu_selected_variant_refreshes() == refreshes + 1);
    CHECK(s_lle_interrupt_calls == 0);

    /* 2. Mutate one byte of the NMI-chain CALLEE (its LDA operand). Source
     *    selection excludes the callee and, through the direct-call
     *    dependency, the NMI root. The host alias must not run the stale
     *    compiled NMI (which would still store 1): it enters the interrupt
     *    LLE tier at the vector PC and no compiled store happens. */
    SnesImageEdit edit;
    CHECK(snes_image_edit_begin(&edit, image, sizeof(image), "hack: callee operand"));
    CHECK(edit.data[0x1001] == 0x01);
    edit.data[0x1001] = 0x02;
    CHECK(snes_image_edit_commit(&edit));
    CHECK(snes_program_sources_invalidated() == 8);
    fresh_cpu(&cpu); g_ram[0x40] = 0;
    Interrupt_NMI(&cpu);
    CHECK(g_ram[0x40] == 0);
    CHECK(s_lle_interrupt_calls == 1 && s_lle_pc == 0x008000u);
    CHECK(cpu_selected_variant_refreshes() == refreshes + 2);
    /* A plain (non-interrupt) alias of the changed callee also tiers down. */
    fresh_cpu(&cpu); Callee(&cpu);
    CHECK(g_ram[0x40] == 0 && s_lle_calls == 1 && s_lle_pc == 0x009000u);

    /* 3. Restoring the byte restores the compiled selection. */
    CHECK(snes_image_edit_begin(&edit, image, sizeof(image), "restore"));
    edit.data[0x1001] = 0x01;
    CHECK(snes_image_edit_commit(&edit));
    CHECK(snes_program_sources_invalidated() == 0);
    fresh_cpu(&cpu); g_ram[0x40] = 0;
    Interrupt_NMI(&cpu);
    CHECK(g_ram[0x40] == 1 && s_lle_interrupt_calls == 1);

    /* 4. An interpreter-only selection also reaches host aliases. */
    snes_program_sources_interpreter_only("harness: interpreter-only");
    fresh_cpu(&cpu); g_ram[0x40] = 0;
    Interrupt_NMI(&cpu);
    CHECK(g_ram[0x40] == 0 && s_lle_interrupt_calls == 2);
    puts("host alias selection: ok");
    return 0;
}
