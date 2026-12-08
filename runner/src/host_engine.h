#pragma once
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
struct RtlGameInfo;
typedef struct Snes Snes;
Snes *snesrecomp_host_engine_boot(const struct RtlGameInfo *, const char *, uint8_t *, uint32_t);
int snesrecomp_host_engine_run_frame(uint32_t input_word);
#ifdef __cplusplus
}
#endif
