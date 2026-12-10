/* Contract test for dispatch-table row presence versus exact AOT presence.
 * Build cpu_state.c with function sections + linker GC so this harness needs
 * only the dependencies of cpu_dispatch_pc_from. */
#include <stdio.h>
#include <string.h>

#include "cpu_state.h"
#include "snes/cart.h"
#include "snes/snes.h"
#include "snes/superfx.h"
#include "snes/sa1.h"

/* cpu_state.c's optional write-state recorder reads the bridge log PC. The
 * production definition lives in interp_bridge.c, which this focused dispatch
 * harness intentionally does not link. */
uint32_t g_interp_wlog_pc24 = 0;
uint8 g_memsel;

static int g_aot_calls;
static uint8 g_aot_pb;
static uint8 g_aot_hrv;
static RecompReturn g_aot_return;
static int g_lle_calls;
static uint32 g_lle_target;
static uint32 g_lle_site;
static uint16 g_lle_restore_s;
static int g_paired_bridge, g_rewritten_calls;
static uint32 g_rewritten_pc, g_rewritten_site;

int interp_bridge_has_direct_paired_bounce(void) { return g_paired_bridge; }
RecompReturn interp_tier_dispatch_rewritten_return(CpuState *cpu,
        uint32 pc, uint32 site) {
    (void)cpu; ++g_rewritten_calls;
    g_rewritten_pc = pc; g_rewritten_site = site;
    return RECOMP_RETURN_SKIP_1;
}

int snes_frame_counter;
const char *g_last_recomp_func = "known_lle_entry_test";
uint8 *g_sram;
int g_sram_size;
uint64_t g_main_cpu_cycles_estimate;
uint64_t g_apu_pace_cycles_estimate;
Snes *g_snes;
uint8 g_ram[0x20000];
const RamRoutineGuard g_ram_routine_guards[] = {{0}};
const unsigned g_ram_routine_guard_count = 0;

static uint8 g_test_rom[0x400000];

uint8 ReadReg(uint16 reg) { (void)reg; return 0; }
uint16 ReadRegWord(uint16 reg) { (void)reg; return 0; }
uint8 ReadRegOpenBus(uint16 reg, uint8 open_bus) {
    (void)reg;
    return open_bus;
}
void WriteReg(uint16 reg, uint8 value) { (void)reg; (void)value; }
void WriteRegWord(uint16 reg, uint16 value) { (void)reg; (void)value; }
uint8 *RomPtr(uint32 addr) {
    return cart_getRomPtr(g_snes->cart, (uint8)(addr >> 16), (uint16)addr);
}
SuperFx *superfx_create(uint8_t *rom, uint32_t rom_size, uint8_t *ram,
                        uint32_t ram_size) {
    (void)rom; (void)rom_size; (void)ram; (void)ram_size; return NULL;
}
void superfx_destroy(SuperFx *fx) { (void)fx; }
void superfx_reset(SuperFx *fx) { (void)fx; }
/* Cart serialization now consults these, although this LoROM dispatch test
 * never saves a machine and deliberately does not link either subsystem. */
uint32_t snes_saveload_get_version(void) { return 5; }
void superfx_saveload(SuperFx *fx, struct SaveLoadInfo *sli) { (void)fx; (void)sli; }
void superfx_sync(SuperFx *fx, uint64_t master_clock) {
    (void)fx; (void)master_clock;
}
uint8_t superfx_cpu_read_io(SuperFx *fx, uint16_t address) {
    (void)fx; (void)address; return 0;
}
void superfx_cpu_write_io(SuperFx *fx, uint16_t address, uint8_t data) {
    (void)fx; (void)address; (void)data;
}
uint8_t superfx_cpu_read_rom(SuperFx *fx, uint32_t address, uint8_t open_bus) {
    (void)fx; (void)address; return open_bus;
}
uint8_t superfx_cpu_read_ram(SuperFx *fx, uint32_t address, uint8_t open_bus) {
    (void)fx; (void)address; return open_bus;
}
void superfx_cpu_write_ram(SuperFx *fx, uint32_t address, uint8_t data) {
    (void)fx; (void)address; (void)data;
}
void debug_on_wram_write_byte(uint32 addr, uint8 old_value, uint8 new_value) {
    (void)addr; (void)old_value; (void)new_value;
}
void debug_on_wram_write_word(uint32 addr, uint16 old_value, uint16 new_value) {
    (void)addr; (void)old_value; (void)new_value;
}

static RecompReturn fake_aot(CpuState *cpu) {
    g_aot_calls++;
    g_aot_pb = cpu->PB;
    g_aot_hrv = cpu->host_return_valid;
    cpu->A++;
    return g_aot_return;
}

const DispatchEntry g_dispatch_table[] = {
    {0x008100u, {fake_aot, NULL, NULL, NULL}, 0},
    {0x008200u, {NULL, NULL, NULL, NULL}, 0},
};
const unsigned g_dispatch_table_count =
    (unsigned)(sizeof g_dispatch_table / sizeof g_dispatch_table[0]);

/* $00:8100 has a real LoROM mirror at $80:8100; $70:6100 (SRAM) and $F0:6100
 * are a pair that only differs in bit 23 and is not a mirror. */
const AotResumeEntry g_aot_resume_table[] = {{0x008100u, 0, fake_aot},
                                             {0x706100u, 0, fake_aot}};
const unsigned g_aot_resume_count = 2;
/* This dispatch fixture probes resume eligibility, not generated prologues.
 * The actual paired-resume/ledger path is exercised by the bridge/game gates. */
void cpu_arm_aot_resume(uint32_t pc, uint16_t s, uint8_t hrv) {
    (void)pc; (void)s; (void)hrv;
}
uint32_t cpu_take_aot_resume(uint16_t *s, uint8_t *hrv) {
    (void)s; (void)hrv; return 0;
}

RecompReturn interp_tier_dispatch_popped_return(
    CpuState *cpu, uint32 target_pc24, uint32 site_pc24,
    uint16 miss_restore_s) {
    g_lle_calls++;
    g_lle_target = target_pc24;
    g_lle_site = site_pc24;
    g_lle_restore_s = miss_restore_s;
    cpu->A += 0x100;
    cpu->S += 2;  /* model the interpreted target consuming its RTS frame */
    return RECOMP_RETURN_NORMAL;
}

RecompReturn interp_tier_run_call(CpuState *cpu, uint32 target_pc24,
                                  uint32 source_pc24) {
    (void)cpu; (void)target_pc24; (void)source_pc24;
    return RECOMP_RETURN_NORMAL;
}
RecompReturn interp_tier_run_call_frame(CpuState *cpu, uint32 target_pc24,
                                        uint32 source_pc24, uint8 frame_size,
                                        uint32 *return_pc24) {
    (void)cpu; (void)target_pc24; (void)source_pc24;
    (void)frame_size; (void)return_pc24;
    return RECOMP_RETURN_NORMAL;
}

static int check(int cond, const char *what) {
    if (!cond) fprintf(stderr, "FAIL: %s\n", what);
    return cond ? 0 : 1;
}

int main(void) {
    CpuState cpu;
    Snes snes;
    Cart cart;
    uint8 ram[0x20000];
    uint8 sram[0x8000];
    int fails = 0;

    memset(&snes, 0, sizeof snes);
    memset(&cart, 0, sizeof cart);
    memset(ram, 0, sizeof ram);
    memset(sram, 0, sizeof sram);
    snes.cart = &cart;
    cart.rom = g_test_rom;
    cart.romSize = (int)sizeof g_test_rom;
    cart.ram = sram;
    cart.ramSize = (int)sizeof sram;
    g_snes = &snes;
    g_sram = sram;
    g_sram_size = (int)sizeof sram;
    cpu_state_init(&cpu, ram);

    cart.type = CART_SA1;
    cart.sa1 = sa1_create(g_test_rom, sizeof g_test_rom, sram, sizeof sram);
    sa1_reset(cart.sa1);
    fails += check(cpu_aot_rom_mapping_matches(0xc00000, 0, 4),
                   "default SA-1 code fetch matches compiled ROM");
    fails += check(!cpu_aot_rom_mapping_matches(0x808000, 0, 3),
                   "SA-1 upper bank is not a LoROM mirror");
    sa1_cpu_write(cart.sa1, 0, 0x2220, 1);
    fails += check(!cpu_aot_rom_mapping_matches(0xc00000, 0, 4),
                   "MMC remapping rejects stale compiled code");
    fails += check(cpu_aot_rom_mapping_matches(0xc00000, 0x100000, 4),
                   "mapping probe follows the selected page without bus reads");
    sa1_destroy(cart.sa1);
    cart.sa1 = NULL;
    cart.type = CART_LOROM;

    fails += check(cpu_dispatch_pc_matches(0x008100u, 0x808100u) &&
                       cpu_dispatch_pc_matches(0x808100u, 0x008100u),
                   "resume identity admits actual LoROM mirrored code");
    fails += check(cpu_dispatch_pc_matches(0x7E8100u, 0x7E8100u),
                   "exact WRAM PC retains identity");
    fails += check(!cpu_dispatch_pc_matches(0x7E8100u, 0xFE8100u),
                   "resume identity never aliases WRAM and cartridge code");
    fails += check(!cpu_dispatch_pc_matches(0x706100u, 0xF06100u),
                   "resume identity does not infer SRAM bank equivalence");
    fails += check(!cpu_dispatch_pc_matches(0x002100u, 0x802100u),
                   "resume identity does not infer MMIO bank equivalence");

    /* SMK indexes $7F:5000 by $FA78, carrying into unmapped $80:4A78.
     * Its final operand byte leaves $7F on the data bus. */
    cpu.open_bus = 0x7f;
    fails += check(cpu_read16(&cpu, 0x80, 0x4a78) == 0x7f7f,
                   "unmapped word read retains the CPU data bus");
    fails += check(cpu.open_bus == 0x7f,
                   "unmapped word read leaves its high byte on the bus");
    cpu_write8(&cpu, 0x7e, 0x1234, 0xa5);
    fails += check(cpu.open_bus == 0xa5,
                   "byte write drives the CPU data bus");
    cpu_write16(&cpu, 0x7e, 0x1234, 0x5aa5);
    fails += check(cpu.open_bus == 0x5a,
                   "word write leaves its high byte on the CPU data bus");

    /* $F0:0000-$7FFF is LoROM SRAM but full-address HiROM ROM. The runtime
     * must select only the active cartridge's SRAM window. */
    g_test_rom[0x3009fe] = 0x1c;
    g_test_rom[0x3009ff] = 0x00;
    sram[0x09fe] = 0x34;
    sram[0x09ff] = 0x12;
    cart.type = CART_HIROM;
    fails += check(cpu_read16(&cpu, 0xf0, 0x09fe) == 0x001c,
                   "HiROM low address reads ROM, not LoROM SRAM");
    cart.type = CART_LOROM;
    fails += check(cpu_read16(&cpu, 0xf0, 0x09fe) == 0x1234,
                   "LoROM low address still reads SRAM");
    fails += check(cart_getRomPtr(&cart, 0xf0, 0x09fe) == NULL,
                   "LoROM direct ROM pointer rejects active SRAM window");

    cart.type = CART_HIROM;
    fails += check(cart_getRomPtr(&cart, 0xc1, 0x1234) ==
                       g_test_rom + 0x11234,
                   "HiROM full-bank pointer uses 64 KiB bank stride");
    fails += check(cart_getRomPtr(&cart, 0x00, 0x2000) == NULL,
                   "HiROM pointer rejects low-bank I/O window");
    cart.type = CART_LOROM;
    fails += check(cart_getRomPtr(&cart, 0x00, 0x8000) == g_test_rom,
                   "LoROM pointer preserves historical half-bank mapping");

    /* LoROM DSP board: battery RAM in the usual $70-$7D window; the DSP port
     * is $20-$3F/$A0-$BF:$8000-$FFFF up to 1 MB of ROM and
     * $60-$6F/$E0-$EF:$0000-$7FFF above it, with A14 selecting DR/SR. */
    cart.type = CART_DSP1;
    cart.ramSize = 0x800;
    g_sram_size = 0x800;
    sram[0x0123] = 0x78;
    sram[0x0124] = 0x56;
    fails += check(cpu_read16(&cpu, 0x70, 0x0123) == 0x5678,
                   "LoROM DSP SRAM uses the $70-$7D window");
    fails += check(cpu_read16(&cpu, 0xf0, 0x0923) == 0x5678,
                   "LoROM DSP SRAM mirrors by address and bank");
    cart_write(&cart, 0x7d, 0x07ff, 0xa5);
    fails += check(cart_read(&cart, 0xf0, 0x7fff) == 0xa5,
                   "cart bus mirrors LoROM DSP SRAM");
    fails += check(!cart_is_dsp1_sram_window(&cart, 0x20, 0x6000),
                   "LoROM DSP has no $20-$3F:$6000 SRAM window");
    fails += check(cart_getRomPtr(&cart, 0x70, 0x0000) == NULL,
                   "LoROM DSP SRAM window is not a ROM pointer");

    cart.romSize = 0x100000;
    fails += check(cart_is_dsp1_window(&cart, 0x20, 0x8000) &&
                       cart_is_dsp1_window(&cart, 0xbf, 0xffff),
                   "1 MB LoROM DSP port at $20-$3F/$A0-$BF:$8000-$FFFF");
    fails += check(!cart_is_dsp1_window(&cart, 0x00, 0x6000) &&
                       !cart_is_dsp1_window(&cart, 0x1f, 0x8000) &&
                       !cart_is_dsp1_window(&cart, 0x60, 0x0000),
                   "1 MB LoROM DSP port is nowhere else");
    fails += check(cart_getRomPtr(&cart, 0x20, 0x8000) == NULL,
                   "1 MB LoROM DSP port is not a ROM pointer");
    fails += check(cart_getRomPtr(&cart, 0x1f, 0x8000) ==
                       g_test_rom + 0xf8000,
                   "1 MB LoROM DSP keeps ROM below the port");
    fails += check(cart_dsp1_register(&cart, 0x8000) == 0 &&
                       cart_dsp1_register(&cart, 0xbfff) == 0,
                   "LoROM DSP $8000-$BFFF selects the data register");
    fails += check(cart_dsp1_register(&cart, 0xc000) == 1 &&
                       cart_dsp1_register(&cart, 0xffff) == 1,
                   "LoROM DSP $C000-$FFFF selects the status register");

    cart.romSize = 0x200000;
    fails += check(cart_is_dsp1_window(&cart, 0x60, 0x0000) &&
                       cart_is_dsp1_window(&cart, 0xef, 0x7fff),
                   "2 MB LoROM DSP port at $60-$6F/$E0-$EF:$0000-$7FFF");
    fails += check(!cart_is_dsp1_window(&cart, 0x20, 0x8000) &&
                       !cart_is_dsp1_window(&cart, 0x60, 0x8000),
                   "2 MB LoROM DSP keeps ROM at $20-$3F and $60:$8000");
    fails += check(cart_dsp1_register(&cart, 0x0000) == 0 &&
                       cart_dsp1_register(&cart, 0x4000) == 1,
                   "2 MB LoROM DSP selects registers by A14");
    cart.romSize = (int)sizeof g_test_rom;

    cart.type = CART_DSP1_HIROM;
    fails += check(cart_getRomPtr(&cart, 0xc0, 0x1234) ==
                       g_test_rom + 0x1234,
                   "HiROM DSP cart uses HiROM ROM translation");
    fails += check(cart_getRomPtr(&cart, 0x00, 0x6000) == NULL,
                   "HiROM DSP port is not a ROM pointer");
    fails += check(cart_getRomPtr(&cart, 0x20, 0x6000) == NULL,
                   "HiROM DSP SRAM window is not a ROM pointer");
    fails += check(cart_is_dsp1_window(&cart, 0x00, 0x6000) &&
                       cart_is_dsp1_window(&cart, 0x9f, 0x7fff) &&
                       !cart_is_dsp1_window(&cart, 0x20, 0x6000),
                   "HiROM DSP port at $00-$1F/$80-$9F:$6000-$7FFF");
    fails += check(cart_dsp1_register(&cart, 0x6fff) == 0 &&
                       cart_dsp1_register(&cart, 0x7000) == 1,
                   "HiROM DSP selects registers by A12");
    fails += check(cart_is_dsp1_sram_window(&cart, 0xa0, 0x6000),
                   "HiROM DSP SRAM at $20-$3F/$A0-$BF:$6000-$7FFF");

    /* ROM mirroring wraps by the image size: power-of-two images by mask,
     * others (3 MiB, 1.5 MiB) by the remainder, as before. */
    cart.type = CART_HIROM;
    cart.romSize = 0x200000;
    fails += check(cart_getRomPtr(&cart, 0xe0, 0x1234) == g_test_rom + 0x1234,
                   "2 MiB HiROM mirrors bank $E0 onto $C0");
    cart.romSize = 0x300000;
    fails += check(cart_getRomPtr(&cart, 0xf0, 0x1234) == g_test_rom + 0x1234,
                   "3 MiB HiROM wraps by remainder, not by mask");
    fails += check(cart_getRomPtr(&cart, 0xef, 0xffff) == g_test_rom + 0x2fffff,
                   "3 MiB HiROM last byte stays in place");
    cart.type = CART_LOROM;
    cart.romSize = 0x180000;
    fails += check(cart_getRomPtr(&cart, 0xb0, 0x8000) == g_test_rom,
                   "1.5 MiB LoROM wraps by remainder");
    cart.romSize = (int)sizeof g_test_rom;

    cpu_state_init(&cpu, ram);
    cpu.S = 0x01f0;
    cpu.emulation = false;
    cpu.P = 0x34;
    cpu_p_to_mirrors(&cpu);
    cpu_push_interrupt_frame_at(&cpu, 0xabcdef);
    fails += check(cpu.S == 0x01ec, "native interrupt frame consumes four bytes");
    fails += check(ram[0x01f0] == 0xab && ram[0x01ef] == 0xcd &&
                       ram[0x01ee] == 0xef,
                   "interrupt frame preserves supplied 24-bit return PC");
    fails += check(ram[0x01ed] == 0x34,
                   "interrupt frame materializes processor status");

    memset(&cpu, 0, sizeof cpu);
    cpu.S = 0x1F0;
    fails += check(cpu_dispatch_pc_from(&cpu, 0x008100u, 0x1F2, 0x008000u)
                   == RECOMP_RETURN_NORMAL, "AOT return");
    fails += check(g_aot_calls == 1 && g_lle_calls == 0, "exact AOT selected");
    fails += check(cpu.PB == 0x00 && cpu.A == 1, "AOT architectural state");

    memset(&cpu, 0, sizeof cpu);
    cpu.S = 0x1E0;
    fails += check(cpu_dispatch_pc_from(&cpu, 0x008200u, 0x1E5, 0x008010u)
                   == RECOMP_RETURN_NORMAL, "LLE return");
    fails += check(g_lle_calls == 1, "known NULL row selected LLE");
    fails += check(g_lle_target == 0x008200u && g_lle_site == 0x008010u,
                   "LLE target and source");
    fails += check(g_lle_restore_s == 0x1E5, "LLE receives safe bail restore");
    fails += check(cpu.S == 0x1E2 && cpu.A == 0x100, "LLE effects preserved");

    memset(&cpu, 0, sizeof cpu);
    cpu.S = 0x1D0;
    fails += check(cpu_dispatch_pc_from(&cpu, 0x008300u, 0x1D7, 0x008020u)
                   == RECOMP_RETURN_NORMAL, "unknown return");
    fails += check(g_lle_calls == 1, "unknown continuation does not run LLE");
    fails += check(cpu.S == 0x1D7, "unknown continuation restores stack");
    /* PHK; JSR; JML; RTL: the bridge owns the actual popped continuation.
     * Its original two-byte call contract must not replace this PC or S. */
    g_paired_bridge = 1;
    cpu.S = 0x1FC; cpu.PB = 3;
    fails += check(cpu_dispatch_pc_from(&cpu, 0x0080BCu, 0x1FB, 0x039805u)
                   == RECOMP_RETURN_SKIP_1, "paired continuation propagates bridge result");
    fails += check(g_rewritten_calls == 1 && g_rewritten_pc == 0x0080BCu &&
                   g_rewritten_site == 0x039805u, "paired continuation keeps popped PC");
    fails += check(cpu.S == 0x1FC && cpu.PB == 0,
                   "paired continuation keeps actual post-RTL stack and bank");
    g_paired_bridge = 0;

    memset(&cpu, 0, sizeof cpu);
    cpu.S = 0x1C0;
    fails += check(cpu_dispatch_pc_from(&cpu, 0x808100u, 0x1C2, 0x808000u)
                   == RECOMP_RETURN_NORMAL, "mirror return");
    fails += check(g_aot_calls == 2, "LoROM mirror finds exact AOT");
    fails += check(cpu.PB == 0x80, "requested mirror bank remains architectural PB");

    /* Phantoon's PHK/PEA/JML crosses A0 -> A7. Its handler has a JMP
     * ($0012), so a stale caller PB executes unrelated ROM and crashes. */
    const DispatchEntry pushed[] = {{0x27808au, {fake_aot, NULL, NULL, NULL}, 0}};
    cpu_select_program(pushed, 1, NULL, 0);
    cpu.PB = 0xa0;
    uint32 continuation = 0xa0c284u;
    fails += check(cpu_dispatch_call_pc_pushed(&cpu, 0xa7808au, 0xa0c292u,
                                               3, &continuation) == RECOMP_RETURN_NORMAL,
                   "pushed long call returns normally");
    fails += check(g_aot_pb == 0xa7 && g_aot_hrv == 3 && cpu.PB == 0xa0,
                   "long call uses requested mirror PB and restores caller");
    fails += check(continuation == 0xa0c284u,
                   "normal AOT return keeps compiled continuation");
    g_aot_return = (RecompReturn)RECOMP_RETURN_LLE_UNWIND_BASE;
    fails += check(cpu_dispatch_call_pc_pushed(&cpu, 0x27808au, 0xa0c292u,
                                               3, &continuation) == g_aot_return,
                   "long call propagates LLE yield");
    fails += check(g_aot_pb == 0x27 && cpu.PB == 0xa0,
                   "yield uses requested low bank and restores host caller");
    g_aot_return = RECOMP_RETURN_NORMAL;
    cpu.PB = 0xa7;
    cpu_dispatch_call_pc_pushed(&cpu, 0xa7808au, 0xa78000u, 2, &continuation);
    fails += check(g_aot_pb == 0xa7 && g_aot_hrv == 2 && cpu.PB == 0xa7,
                   "pushed near call retains caller PB");
    /* Full HiROM pairs share the entire ROM bank. Low/full aliases only
     * share bytes: a short jump below $8000 has different meaning. */
    const DispatchEntry hirom_entries[] = {
        {0xC01000u, {fake_aot, NULL, NULL, NULL}, 0},
        {0xC09000u, {fake_aot, NULL, NULL, NULL}, 0},
        {0xFE9000u, {fake_aot, NULL, NULL, NULL}, 0},
    };
    int previous_cart_type = cart.type;
    cart.type = CART_HIROM;
    cpu_select_program(hirom_entries, 3, NULL, 0);
    fails += check(cpu_dispatch_pc_matches(0x401000u, 0xC01000u) &&
                       cpu_dispatch_pc_matches(0xC01000u, 0x401000u),
                   "resume identity admits actual full HiROM bank mirrors");
    fails += check(!cpu_dispatch_pc_matches(0x009000u, 0xC09000u),
                   "shared bytes do not equate low and full HiROM banks");
    fails += check(cpu_dispatch_has_entry(&cpu, 0x401000u),
                   "full HiROM lower-half mirror finds compiled entry");
    fails += check(cpu_dispatch_has_entry(&cpu, 0x409000u),
                   "full HiROM upper-half mirror finds compiled entry");
    fails += check(!cpu_dispatch_has_entry(&cpu, 0x009000u) &&
                       !cpu_dispatch_has_entry(&cpu, 0x809000u),
                   "low HiROM banks cannot reuse a full-bank compiled body");
    fails += check(!cpu_dispatch_has_entry(&cpu, 0x7E9000u),
                   "WRAM never aliases bank FE code");
    memset(&cpu, 0, sizeof cpu);
    cpu.S = 0x1C0;
    fails += check(cpu_dispatch_pc_from(&cpu, 0x401000u, 0x1C2, 0x409000u)
                   == RECOMP_RETURN_NORMAL && cpu.PB == 0x40 && cpu.A == 1,
                   "full HiROM mirror executes with requested architectural PB");
    --g_aot_calls;
    cart.type = previous_cart_type;
    cpu_select_program(NULL, 0, NULL, 0);

    const DispatchEntry alternate[] = {{0x008300u, {NULL, NULL, NULL, NULL}, 3}};
    cpu_select_program(alternate, 1, NULL, 0);
    fails += check(!cpu_aot_resume_fn(&cpu, 0x008100u),
                   "alternate content cannot resume stock compiled code");
    fails += check(!cpu_aot_resume_maybe(0x008100u),
                   "frameless filter follows the alternate program, not the stock table");
    const AotResumeEntry alternate_resumes[] = {{0x008300u, 0, fake_aot}};
    cpu_select_program_resumes(alternate_resumes, 1);
    fails += check(cpu_aot_resume_maybe(0x008300u) && !cpu_aot_resume_maybe(0x008100u),
                   "frameless filter is rebuilt for the program's own resume entries");
    cpu_select_program_resumes(NULL, 0);
    fails += check(!cpu_dispatch_has_entry(&cpu, 0x008100u),
                   "alternate program cannot reach stock AOT table");
    fails += check(cpu_dispatch_inline_arg_bytes(0x008300u) == 3,
                   "inline arguments use active program metadata");
    cpu_select_interpreted_program();
    fails += check(!cpu_aot_resume_fn(&cpu, 0x008100u),
                   "interpreted content cannot resume stock compiled code");
    fails += check(!cpu_dispatch_has_entry(&cpu, 0x008100u) &&
                   !cpu_dispatch_has_entry(&cpu, 0x008300u),
                   "uncompiled content reaches neither stock nor alternate AOT");
    fails += check(cpu_dispatch_inline_arg_bytes(0x008300u) == 0,
                   "uncompiled content inherits no native inline metadata");
    cpu_select_program(NULL, 0, NULL, 0);
    cpu.emulation = 0; cpu.m_flag = cpu.x_flag = 0;
    fails += check(cpu_aot_resume_fn(&cpu, 0x008100u) == fake_aot,
                   "default program restores its exact resume entry");
    fails += check(cpu_aot_resume_fn(&cpu, 0x808100u) == fake_aot,
                   "resume lookup agrees with actual LoROM dispatch mirror");
    fails += check(cpu_dispatch_has_entry(&cpu, 0x008100u),
                   "default program restores stock dispatch");
    fails += check(cpu_aot_resume_maybe(0x008100u) && cpu_aot_resume_maybe(0x808100u),
                   "frameless filter admits both LoROM halves");
    fails += check(!cpu_aot_resume_maybe(0x008101u) && !cpu_aot_resume_maybe(0x018100u),
                   "frameless filter rejects PCs no variant resumes at");
    fails += check(cpu_aot_resume_fn(&cpu, 0x706100u) == fake_aot,
                   "non-mirrored resume entry resumes at its exact PC");
    fails += check(cpu_aot_resume_maybe(0xF06100u) &&
                       !cpu_aot_resume_fn(&cpu, 0xF06100u),
                   "frameless filter is a superset; the lookup keeps the mirror rule");

    cpu_state_init(&cpu, ram);
    cart.type = CART_LOROM;
    cpu.open_bus = 0xa5;
    fails += check(cpu_read8(&cpu, 0x1e, 0x7f99) == 0xa5,
                   "unmapped LoROM byte preserves open bus");
    fails += check(cpu_read16(&cpu, 0x9e, 0x7f99) == 0xa5a5,
                   "unmapped mirrored LoROM word preserves latch");
    g_test_rom[0xf0000] = 0x3c;
    fails += check(cpu_read16(&cpu, 0x1e, 0x7fff) == 0x3ca5,
                   "LoROM open bus to ROM word crosses mapping boundary");
    fails += check(cpu.open_bus == 0x3c, "word high byte updates latch");

    if (fails) return 1;
    puts("known_lle_entry_test: PASS");
    return 0;
}
