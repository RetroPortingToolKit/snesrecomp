#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#include "cpu_state.h"
#include "cpu_plain_rom_read.h"
#include "snes/cart.h"
#include "snes/snes.h"
#include "snes/superfx.h"
#include "cart_coprocessor_stubs.h"

uint32_t g_interp_wlog_pc24 = 0;
uint32_t g_interp816_cur_pc = 0;
uint8 g_memsel;
int snes_frame_counter;
const char *g_last_recomp_func = "cart_cpu_bus_latch_test";
uint8 *g_sram;
uint8 g_ram[0x20000];
int g_sram_size;
uint64_t g_main_cpu_cycles_estimate;
uint64_t g_apu_pace_cycles_estimate;
Snes *g_snes;
const RamRoutineGuard g_ram_routine_guards[] = {{0}};
const unsigned g_ram_routine_guard_count = 0;
const DispatchEntry g_dispatch_table[] = {{0}};
const unsigned g_dispatch_table_count = 0;
const AotResumeEntry g_aot_resume_table[] = {{0}};
const unsigned g_aot_resume_count = 0;
/* No generated continuation is present in this isolated bus fixture. */
void cpu_arm_aot_resume(uint32_t pc, uint16_t s, uint8_t hrv) {
    (void)pc; (void)s; (void)hrv; abort();
}
uint32_t cpu_take_aot_resume(uint16_t *s, uint8_t *hrv) {
    (void)s; (void)hrv; abort();
}
/* cpu_dispatch_pc_from's interpreter paths (interp816.c, not linked here);
 * the PE linker keeps their caller. */
RecompReturn interp_tier_dispatch_rewritten_return(CpuState *cpu,
                                                    uint32 target_pc24,
                                                    uint32 site_pc24) {
    (void)cpu; (void)target_pc24; (void)site_pc24; abort();
}
int interp_bridge_has_direct_paired_bounce(void) { abort(); }

uint8 ReadReg(uint16 reg) { (void)reg; return 0; }
uint16 ReadRegWord(uint16 reg) { (void)reg; return 0; }
uint8 ReadRegOpenBus(uint16 reg, uint8 open_bus) { (void)reg; return open_bus; }
void WriteReg(uint16 reg, uint8 value) { (void)reg; (void)value; }
void WriteRegWord(uint16 reg, uint16 value) { (void)reg; (void)value; }
uint8 *RomPtr(uint32 addr) {
    return cart_getRomPtr(g_snes->cart, (uint8)(addr >> 16), (uint16)addr);
}
uint32_t snes_saveload_get_version(void) { return 0; }
void superfx_saveload(SuperFx *fx, struct SaveLoadInfo *sli) { (void)fx; (void)sli; }
void cx4_saveload(Cx4 *c, struct SaveLoadInfo *sli) { (void)c; (void)sli; }
void dsp1_saveload(Dsp1 *d, struct SaveLoadInfo *sli) { (void)d; (void)sli; }
void sdd1_saveload(Sdd1 *s, struct SaveLoadInfo *sli) { (void)s; (void)sli; }
void sa1_saveload(Sa1 *s, struct SaveLoadInfo *sli) { (void)s; (void)sli; }
void sa1_reset(Sa1 *s) { (void)s; }
void cx4_reset(Cx4 *c) { (void)c; }
void dsp1_reset(Dsp1 *d) { (void)d; }
void sdd1_reset(Sdd1 *s) { (void)s; }
void superfx_reset(SuperFx *f) { (void)f; }
void cpu_trace_offrails(const char *what, uint32_t addr) { (void)what; (void)addr; }
void debug_on_wram_write_byte(uint32 addr, uint8 old_value, uint8 new_value) {
    (void)addr; (void)old_value; (void)new_value;
}
void debug_on_wram_write_word(uint32 addr, uint16 old_value, uint16 new_value) {
    (void)addr; (void)old_value; (void)new_value;
}
void cpu_trace_wram_write_check(CpuState *cpu, uint8 bank, uint16 addr,
                                int off, uint16 old_value, uint16 new_value,
                                int width) {
    (void)cpu; (void)bank; (void)addr; (void)off;
    (void)old_value; (void)new_value; (void)width;
}
RecompReturn interp_tier_dispatch_popped_return(
    CpuState *cpu, uint32 target_pc24, uint32 site_pc24,
    uint16 miss_restore_s) {
    (void)cpu; (void)target_pc24; (void)site_pc24; (void)miss_restore_s;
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

static int g_failures;

static void reset_cpu(CpuState *cpu, uint8 *ram) {
    memset(cpu, 0, sizeof(*cpu));
    memset(ram, 0, 0x20000);
    cpu->ram = ram;
}

static void check_int(const char *what, int got, int want) {
    if (got != want) {
        fprintf(stderr, "FAIL: %s got 0x%02x want 0x%02x\n", what, got, want);
        g_failures++;
    }
}

/* A word spanning the end of MMIO must select SRAM for its high byte. */
static void check_mmio_to_sram(CpuState *cpu, uint8 bank) {
    cpu_write8(cpu, bank, 0x6000, 0x47);
    cpu->open_bus = 0x33;
    check_int("MMIO to SRAM word", cpu_read16(cpu, bank, 0x5fff), 0x4733);
    check_int("word read leaves SRAM byte on bus", cpu->open_bus, 0x47);
    cpu_write16(cpu, bank, 0x5fff, 0x9c25);
    check_int("word write leaves high byte on bus", cpu->open_bus, 0x9c);
    check_int("MMIO to SRAM write", cpu_read8(cpu, bank, 0x6000), 0x9c);
}

static void exercise(uint8 type, const char *name, uint32_t ram_size) {
    static uint8 rom[0x10000];
    static Snes snes;
    static Cart cart;
    static CpuState cpu;
    static uint8 ram[0x20000];
    char what[96];

    memset(&snes, 0, sizeof snes);
    memset(&cart, 0, sizeof cart);
    reset_cpu(&cpu, ram);
    memset(rom, 0x11, sizeof rom);
    g_snes = &snes;
    snes.cart = &cart;
    cart.snes = &snes;
    cart_load(&cart, type, rom, sizeof rom, (int)ram_size);
    g_sram = cart.ram;
    g_sram_size = (int)ram_size;

    /* ROM read puts a known value on the bus. */
    snprintf(what, sizeof what, "%s ROM byte", name);
    check_int(what, cpu_read8(&cpu, 0x00, 0x8000), 0x11);

    if (ram_size == 0) {
        /* Unmapped window: the read returns the last bus value, and the
         * bus value is unchanged afterwards. */
        cpu.open_bus = 0x5a;
        snprintf(what, sizeof what, "%s $00:6000 open bus", name);
        check_int(what, cpu_read8(&cpu, 0x00, 0x6000), 0x5a);
        snprintf(what, sizeof what, "%s $3F:7FFF open bus", name);
        check_int(what, cpu_read8(&cpu, 0x3f, 0x7fff), 0x5a);
        snprintf(what, sizeof what, "%s $80:6000 open bus", name);
        check_int(what, cpu_read8(&cpu, 0x80, 0x6000), 0x5a);
        snprintf(what, sizeof what, "%s $BF:7FFF open bus", name);
        check_int(what, cpu_read8(&cpu, 0xbf, 0x7fff), 0x5a);
        snprintf(what, sizeof what, "%s latch after unmapped read", name);
        check_int(what, cpu.open_bus, 0x5a);
        cpu.open_bus = 0xc3;
        check_int("MMIO to unmapped word", cpu_read16(&cpu, 0x00, 0x5fff), 0xc3c3);
        snprintf(what, sizeof what, "%s word read open bus", name);
        check_int(what, cpu_read16(&cpu, 0x00, 0x6000), 0xc3c3);
        /* Reading ROM afterwards moves the bus to the ROM byte. */
        cpu_read8(&cpu, 0x00, 0x8000);
        snprintf(what, sizeof what, "%s bus follows ROM read", name);
        check_int(what, cpu_read8(&cpu, 0x00, 0x6001), 0x11);
        /* The cartridge itself does not assert on the unmapped address. */
        snprintf(what, sizeof what, "%s cart_read unmapped", name);
        check_int(what, cart_read(&cart, 0x00, 0x6000), 0x00);
    } else {
        /* With RAM mapped the same window reads RAM, not the bus. */
        check_mmio_to_sram(&cpu, 0x00);
        cart.ram[0] = 0x42;
        cpu.open_bus = 0x5a;
        snprintf(what, sizeof what, "%s mapped RAM wins over open bus", name);
        check_int(what, cpu_read8(&cpu, 0x00, 0x6000), 0x42);
    }
}

static void exercise_exhirom(int prefix) {
    const int size = 0x600000;
    uint8 *file = calloc(1, prefix + size);
    if (!file) abort();
    uint8 *image = file + prefix;
    image[0x408000] = 0x78;
    image[0x008000] = 0x21;
    image[0x400000] = 0x42;
    image[0x400000 + 0xffff] = 0x77;
    image[0x40ffd5] = 0x35;
    image[0x40ffd6] = 2;
    image[0x40ffd8] = 3;
    image[0x40fffd] = 0x80;
    /* Plausible but different first-chip header. */
    image[0xffd5] = 0x31;
    image[0xfffd] = 0x90;

    Cart cart = {0};
    Snes snes = {0};
    CpuState cpu = {0};
    cpu.ram = g_ram;
    snes.cart = &cart;
    g_snes = &snes;
    check_int("load ExHiROM", snes_loadRom(&snes, file, size + prefix), 1);
    check_int("cart type", cart.type, CART_EXHIROM);
    check_int("image size", cart.romImageSize, size);
    g_sram = cart.ram;
    g_sram_size = cart.ramSize;
    check_int("SRAM size", cart.ramSize, 8192);
    check_int("low bank second chip", cpu_read8(&cpu, 0, 0x8000), 0x78);
    check_int("high bank first chip", cpu_read8(&cpu, 0x80, 0x8000), 0x21);
    check_int("physical tail mirror", cart_getRomPtr(&cart, 0x60, 0) == cart.rom + 0x400000, 1);
    cpu.ram[0] = 0xff;
    uint8 rom_byte = cpu_read8(&cpu, 0x00, 0xffff);
    cpu_write16(&cpu, 0x00, 0xffff, 0x7241);
    check_int("wrapped high byte reaches WRAM", cpu.ram[0], 0x72);
    check_int("low byte remains ROM", cpu_read8(&cpu, 0x00, 0xffff), rom_byte);
    check_int("full bank wraps word", cpu_read16(&cpu, 0x40, 0xffff), 0x4277);
    check_int("preserve WRAM window", cart_getRomPtr(&cart, 0x7e, 0x8000) == NULL, 1);
    check_int("distinct dispatch banks", cpu_dispatch_pc_matches(0x008000, 0x808000), 0);
    cpu_write8(&cpu, 0x20, 0x6000, 0x47);
    check_int("SRAM CPU mirror", cpu_read8(&cpu, 0xa0, 0x6000), 0x47);
    check_int("SRAM cart mirror", cart_read(&cart, 0x20, 0x6000), 0x47);
    cpu.open_bus = 0x33;
    check_int("system open bus", cpu_read8(&cpu, 0x00, 0x6000), 0x33);
    cart.rom[0x405fff] = 0x12;
    cart.rom[0x406000] = 0x34;
    check_int("full bank stays in ROM", cpu_read16(&cpu, 0x40, 0x5fff), 0x3412);
    check_mmio_to_sram(&cpu, 0xa0);
    cart.exhiromBoard = EXHIROM_BOARD_LJ3M_01;
    cart_write(&cart, 0x80, 0x6000, 0x91);
    check_int("LJ3M upper bank", cpu_read8(&cpu, 0x80, 0x6000), 0x91);
    cart_write(&cart, 0x20, 0x6000, 0x22);
    cpu_write8(&cpu, 0x20, 0x6000, 0x23);
    check_int("LJ3M low bank undriven", cpu_read8(&cpu, 0x20, 0x6000), 0x23);
    check_int("LJ3M rejected both low bank writes", cart_read(&cart, 0xa0, 0x6000), 0x91);
    free(cart.rom);
    free(cart.ram);
    free(file);
}

int main(void) {
    exercise_exhirom(0);
    exercise_exhirom(512);
    exercise(CART_HIROM, "HiROM", 0);
    exercise(CART_LOROM, "LoROM", 0);
    exercise(CART_HIROM, "HiROM+RAM", 0x2000);
    if (g_failures) return 1;
    puts("cart_unmapped_read_test: PASS");
    return 0;
}
