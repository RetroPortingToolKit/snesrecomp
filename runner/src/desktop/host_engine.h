#pragma once
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
struct RtlGameInfo;
typedef struct Snes Snes;
Snes *snesrecomp_host_engine_boot(const struct RtlGameInfo *game_info,
                                  const char *rom_path,
                                  uint8_t *rom,
                                  uint32_t rom_size);
/* Returns nonzero only when RtlRunFrame admitted and executed the frame. */
int snesrecomp_host_engine_run_frame(uint32_t input_word);
#ifdef __cplusplus
}
#endif
