/* SPC700 differential fuzzer: case table shared by harness.c and the
 * generated case files (fuzz/spcfuzz/run.py). */
#ifndef SPCFUZZ_H
#define SPCFUZZ_H
#include <stdint.h>
#include "snes/spc_recomp.h"

typedef struct SpcFuzzCase {
  unsigned index;
  uint16_t pc;
  uint8_t bytes[3];
  uint32_t seed;
  int (*run)(Spc *s);
  int (*probe)(const Spc *s);
} SpcFuzzCase;

extern const SpcFuzzCase spcfuzz_cases[];
extern const unsigned spcfuzz_case_count;
void spcfuzz_hook_write(uint16_t adr, uint8_t val, uint8_t cyc);
#endif
