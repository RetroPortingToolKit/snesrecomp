#include "sha256.h"
#include <recomp_mod/sha256.h>

void sha256_compute(const uint8_t *data, size_t len, uint8_t out[32]) {
    if (!out || (!data && len))
        return;
    rmod_sha256_compute(data, len, out);
}
