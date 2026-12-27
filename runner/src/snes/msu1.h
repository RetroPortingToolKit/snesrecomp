/* MSU-1 — SNES streaming-audio + data coprocessor (near's spec).
 *
 * Two channels:
 *   - Data:  a byte-addressable file (<base>.msu) read through a seek
 *            pointer ($2000-$2003 write) + auto-incrementing read port
 *            ($2001 read).
 *   - Audio: 44.1 kHz signed-16 stereo PCM tracks (<base>-<N>.pcm),
 *            selected via $2004-$2005, played/looped via $2007, mixed on
 *            top of the S-DSP output at the host rate.
 *
 * The register window ($2000-$2007) already routes through the
 * framework's ReadReg/WriteReg dispatch (is_hw_reg covers $2000-$5FFF),
 * so wiring is just a branch there plus the audio mix in RtlRenderAudio.
 *
 * Default-OFF: with no pack present (env SNESRECOMP_MSU1 unset) every
 * entry point is inert and the registers read back as open bus (0),
 * exactly as before — output stays byte-identical.
 */
#ifndef SNESRECOMP_MSU1_H
#define SNESRECOMP_MSU1_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

/* Optional host PCM routing. Called when selecting a track, under the APU
 * lock; do not call MSU APIs from the callback, and do not read files in it.
 * Write the full PCM filename and return true, or return false for
 * missing-track/SPC fallback. A NULL callback restores ordinary
 * <base>-<N>.pcm lookup. Registration survives chip resets; it does not
 * change the .msu data channel or enable the chip. */
typedef bool (*Msu1TrackResolver)(void *context, const char *base, uint16_t track,
                                  char *path, size_t capacity);
void msu1_set_track_resolver(Msu1TrackResolver resolver, void *context);

/* Opt-in host playback bookmark, not guest/canonical simulation state.
 * Fixed little-endian image: no pointers, paths or PCM samples. Restore the
 * host resolver context first. Reopens through the current resolver, retaining
 * local music preferences; false means invalid image, disabled MSU or missing
 * audio. Invalid images are rejected before modifying playback. The data
 * channel is independent. Calls acquire the APU lock; do not use in rollback.
 * Image v1: magic MSUP[4], version[1], flags[1] (selected=1, playing=2,
 * repeat=4, error=8), volume[1], pending track low byte[1], track LE16,
 * reserved zero[6], consumed source frames LE64, fractional phase IEEE64 LE.
 * Callers may inspect flags after validating the image. */
enum { MSU1_PLAYBACK_STATE_SIZE = 32 };
void msu1_capture_playback(uint8_t out[MSU1_PLAYBACK_STATE_SIZE]);
bool msu1_playback_state_valid(const uint8_t state[MSU1_PLAYBACK_STATE_SIZE]);
bool msu1_restore_playback(const uint8_t state[MSU1_PLAYBACK_STATE_SIZE]);
/* Reposition the selected local recording by elapsed 44.1kHz source frames.
 * Useful when a shared state came from a peer using native music. */
bool msu1_seek_playback(uint64_t source_frames);

/* Whole-chip save-state image, written by the save-state code only when MSU-1
 * is enabled, and only to user save files (never rollback, replay or rewind
 * blobs). Fixed little-endian, 64 bytes, no pointers or paths:
 *   "MSUS"[4], version[1]=1, busy bits[1] ($2000 bit7 data, bit6 audio),
 *   data file open[1], reserved zero[1], data seek latch[4], reserved zero[4],
 *   data read position LE64, reserved zero[8], then the 32-byte playback
 *   image below (track, flags, volume, repeat, source-frame position).
 * Loading reopens the data file and track through the current path and
 * resolver. A missing track leaves the error status the hardware shows. */
enum { MSU1_STATE_SIZE = 64 };
void msu1_save_state(uint8_t out[MSU1_STATE_SIZE]);
bool msu1_state_valid(const uint8_t *state, size_t size);
bool msu1_load_state(const uint8_t *state, size_t size);
/* The loaded state carries no MSU-1 chunk: stop playback. */
void msu1_state_absent(void);

/* Read the SNESRECOMP_MSU1 environment variable and arm the chip.
 *
 *   SNESRECOMP_MSU1 unset/empty  -> disabled unless a pack is selected.
 *   SNESRECOMP_MSU1=0|off|false|no|none -> disabled, no auto-detect.
 *   SNESRECOMP_MSU1=<file.msu> -> explicit pack file; tracks resolve beside it
 *                               as <file>-<N>.pcm. The data port reads that file.
 *   SNESRECOMP_MSU1=<path-prefix> -> pack base; tracks resolve as
 *                                    "<prefix>-<N>.pcm", data as
 *                                    "<prefix>.msu". e.g. C:/msu/alttp
 *   SNESRECOMP_MSU1=1 | on | auto -> enabled, base derived later from the
 *                                    ROM path via msu1_set_rom_path().
 *
 * Safe to call once at startup, before any register access. Idempotent. */
void msu1_init(void);

/* True once msu1_init armed the chip AND a usable base path is known.
 * When false, msu1_read returns 0 and msu1_write / msu1_mix are no-ops. */
bool msu1_enabled(void);

/* Whether track files are opened and read on a thread of their own (default
 * false: in the caller, which keeps captures and tests repeatable). With true,
 * neither the CPU thread nor the audio callback waits for a slow disk: the ring
 * holds about 3 seconds, and what is not read yet plays as silence without
 * moving the playback position. The shared desktop host turns it on when it
 * opens a sound device; a title with its own host should do the same.
 * $2005 still answers at once: the error bit says whether the file exists. A file
 * that exists but cannot be opened sets the bit a moment later. Survives
 * msu1_init. Returns whether reads are in the background now. */
bool msu1_set_background_reads(bool on);

/* Supply the loaded ROM's path so an "auto" base can be derived (strips
 * the directory-preserving extension: foo/game.sfc -> foo/game).
 * Ignored when an explicit base path was given to the env var, or on opt-out. Optional —
 * lets a game's main.c enable MSU with zero per-pack configuration. */
void msu1_set_rom_path(const char *rom_path);

/* $2000-$2007 register interface, dispatched from common_rtl ReadReg /
 * WriteReg. `reg` is the full 16-bit address ($2000-$2007). These take
 * the APU lock internally to serialise against the audio thread. */
uint8_t msu1_read(uint16_t reg);
void    msu1_write(uint16_t reg, uint8_t val);

/* Mix MSU PCM into `out` (int16 interleaved L/R, `out_frames` sample-pairs,
 * already filled with the S-DSP block). `out_frames` is whatever the host
 * device requested THIS call, at whatever rate it opened (see
 * RtlSetAudioOutputRate) -- callers are not required to call once per
 * emulated 60 Hz frame, nor with a fixed chunk size. msu1_mix continuously
 * resamples the fixed 44.1 kHz track rate onto that rate proportionally to
 * out_frames, carrying the fractional resample phase across calls (the same
 * way recomp-audio-core carries its phase for the S-DSP output), so
 * playback speed and pitch are correct regardless of call frequency/size and
 * there is no seam at chunk boundaries.
 *
 * MUST be called with the APU lock already held — it is invoked only from
 * inside RtlRenderAudio's locked region. No-op when disabled / not
 * playing. */
void msu1_mix(int16_t *out, int out_frames);

#endif /* SNESRECOMP_MSU1_H */
