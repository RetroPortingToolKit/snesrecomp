/* hle_func PCs a generated program registers (hle_funcs_v2.c), so the
 * interpreter runs the replacement on any arrival at one of them -- a jump, a
 * branch or a fall-through as well as a call. See docs/HLE_FUNC.md. */
#ifndef SNESRECOMP_HLE_FUNC_H
#define SNESRECOMP_HLE_FUNC_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

bool snes_hle_func_register_pcs(const uint32_t *pcs, unsigned count);

#ifdef __cplusplus
}
#endif

#endif
