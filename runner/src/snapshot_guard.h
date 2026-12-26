#ifndef SNES_SNAPSHOT_GUARD_H
#define SNES_SNAPSHOT_GUARD_H
#include <stdbool.h>
#include <stddef.h>
#ifdef __cplusplus
extern "C" {
#endif

/* An opt-in envelope around the unchanged RTLS stream. The identity is a
 * versioned game/mode contract (at most 31 bytes), not a filename. */
#define SNES_SNAPSHOT_GUARD_PREFIX 48u
#define SNES_SNAPSHOT_GUARD_OVERHEAD 52u
bool snes_snapshot_guard_identity_valid(const char *identity);
/* Payload has already been written after PREFIX bytes. NULL data counts size. */
size_t snes_snapshot_guard_finish(void *data, size_t capacity,
    size_t payload_size, const char *identity);
bool snes_snapshot_guard_open(const void *data, size_t size,
    const char *expected_identity, const void **payload, size_t *payload_size);
/* The identity a guarded snapshot was saved under (for a refusal message);
 * false, with out = "", for an unguarded or truncated stream. */
bool snes_snapshot_guard_peek_identity(const void *data, size_t size, char out[32]);

/* Local envelopes: the same magic-identity-size checks without the CRC, for
 * a blob that never leaves the process (the rewind ring). The CRC over a
 * whole snapshot cost FFMQ about 3% of its host time at one rewind capture
 * every 6 frames. snes_snapshot_guard_open refuses a local envelope, so one
 * can never arrive from a file or a peer; the local opener also accepts a
 * CRC-checked envelope, and checks its CRC. */
size_t snes_snapshot_guard_finish_local(void *data, size_t capacity,
    size_t payload_size, const char *identity);
bool snes_snapshot_guard_open_local(const void *data, size_t size,
    const char *expected_identity, const void **payload, size_t *payload_size);
#ifdef __cplusplus
}
#endif
#endif
