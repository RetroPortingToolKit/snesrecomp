#ifndef SNES_DSP1_H
#define SNES_DSP1_H

#include <stdint.h>
#include <stdio.h>

/* Native command handling is the default, including standalone callers.
 * CMake fixes the explicit HLE/LLE selection once per build directory. */
#ifndef SNESRECOMP_DSP1_HLE
#define SNESRECOMP_DSP1_HLE 1
#endif
#if SNESRECOMP_DSP1_HLE != 0 && SNESRECOMP_DSP1_HLE != 1
#error "SNESRECOMP_DSP1_HLE must be 0 (LLE) or 1 (HLE)"
#endif

struct SaveLoadInfo;

typedef struct Dsp1 Dsp1;

Dsp1 *dsp1_create(void);
void dsp1_destroy(Dsp1 *d);
void dsp1_reset(Dsp1 *d);
void dsp1_sync(Dsp1 *d, uint64_t master_clock);

uint8_t dsp1_read(Dsp1 *d, uint16_t addr);
void dsp1_write(Dsp1 *d, uint16_t addr, uint8_t value);

uint8_t dsp1_read_data_ram(Dsp1 *d, uint16_t addr);
void dsp1_write_data_ram(Dsp1 *d, uint16_t addr, uint8_t value);

int dsp1_load_firmware(Dsp1 *d, const char *rom_path);
/* Variant-aware loader. variant is a NecDspVariant (cart.h): 1..4 for
 * DSP-1..DSP-4. DSP-1 searches SNESRECOMP_DSP1_ROM, dsp1b.rom, dsp1.rom,
 * dsp1.bin, firmware/...; DSP-2/3/4 search SNESRECOMP_DSPn_ROM, dspn.rom,
 * dspn.bin, firmware/dspn.rom (then the ROM's directory). Only DSP-1 may be
 * an HLE build; DSP-2/3/4 always run firmware on the low-level core. Missing
 * firmware prints one message naming the file and variable and leaves the
 * chip idle. dsp1_load_firmware is the DSP-1 case. */
int dsp1_load_variant_firmware(Dsp1 *d, int variant, const char *rom_path);
int dsp1_variant(const Dsp1 *d);
/* Identifies the fixed build choice, independent of firmware availability.
 * dsp1_load_firmware returns firmware-loaded, not backend-ready; an HLE build
 * ignores firmware inputs and therefore returns zero, as before. */
const char *dsp1_build_implementation(void);
int dsp1_firmware_loaded(const Dsp1 *d);
int dsp1_hle_active(const Dsp1 *d);
int dsp1_hle_failed(const Dsp1 *d);
uint8_t dsp1_hle_failed_command(const Dsp1 *d);
uint64_t dsp1_instructions_executed(const Dsp1 *d);
uint64_t dsp1_host_reads(const Dsp1 *d);
uint64_t dsp1_host_writes(const Dsp1 *d);
uint64_t dsp1_command_count(const Dsp1 *d, uint8_t command);
/* Process-lifetime diagnostics, excluded from guest snapshots. */
void dsp1_report_unsupported(FILE *stream);

void dsp1_saveload(Dsp1 *d, struct SaveLoadInfo *sli);
/* Execution snapshots also restore the master-clock synchronization origin. */
void dsp1_saveload_clock(Dsp1 *d, struct SaveLoadInfo *sli);

#endif /* SNES_DSP1_H */
