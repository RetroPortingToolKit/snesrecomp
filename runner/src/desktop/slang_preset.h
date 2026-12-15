/*
 * slang_preset.h -- the GPU-free half of RetroArch slang preset support.
 *
 * slang_shader.c runs a .slangp preset through librashader's OpenGL runtime
 * (loaded at run time; see docs/SLANG_SHADERS.md). Everything in this file
 * is plain C with no GL and no librashader, so the decisions that matter --
 * which path is a slang preset, how a float parameter maps onto the settings
 * menu's integer steps, what a saved override means, what the player is told
 * when something is missing -- are unit-tested without a GPU
 * (tests/host/slang_preset_test.c).
 */
#ifndef SNESRECOMP_DESKTOP_SLANG_PRESET_H_
#define SNESRECOMP_DESKTOP_SLANG_PRESET_H_

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* 1 when `path` names a RetroArch slang preset (ends in .slangp, any case).
 * The path's ending is the only selector: the same config key and the same
 * settings row choose .glslp and .slangp presets. */
int SnesSlang_IsPresetPath(const char *path);

/* Why a slang preset is not running. kSnesSlang_Ok means it is. */
typedef enum {
  kSnesSlang_Ok = 0,
  kSnesSlang_NotBuilt,      /* host built without SNESRECOMP_LIBRASHADER */
  kSnesSlang_LibMissing,    /* no librashader library found */
  kSnesSlang_AbiMismatch,   /* found, but not the C ABI this host speaks */
  kSnesSlang_PresetFailed,  /* parse/preprocess error in the preset */
  kSnesSlang_ChainFailed,   /* shader compile / filter chain creation failed */
  kSnesSlang_FrameFailed,   /* a frame failed; the chain was dropped */
} SnesSlangStatus;

/* Short capitals for the OSD ("SLANG: LIBRASHADER NOT FOUND"). */
const char *SnesSlang_StatusText(SnesSlangStatus status);

/* A live preset parameter (a copy of libra_preset_param_t plus the current
 * value). Names are the shader's #pragma parameter identifiers. */
typedef struct SnesSlangParam {
  char name[64];
  char desc[96];
  float initial, minimum, maximum, step;
  float value;
} SnesSlangParam;

/* Number of menu steps from minimum to maximum (>= 0). A parameter with a
 * zero or negative step, or max <= min, has 0 steps: it is shown but fixed. */
int SnesSlangParam_StepCount(const SnesSlangParam *p);
/* Nearest step index for `value`, clamped to 0..StepCount. */
int SnesSlangParam_ToIndex(const SnesSlangParam *p, float value);
/* The value of step `index` (clamped), exactly minimum + index*step but
 * never past maximum. */
float SnesSlangParam_FromIndex(const SnesSlangParam *p, int index);
/* "0.35" style text for the menu, trimmed of trailing zeros. */
void SnesSlangParam_FormatValue(float value, char *out, size_t cap);

/* Saved per-preset parameter overrides. One line per override:
 *     <preset path> TAB <parameter name> TAB <value>
 * Only values that differ from the preset's own are kept, so a preset
 * update that changes a default still reaches players who never touched
 * that parameter. Blank lines and lines starting with '#' are ignored. */
enum { kSnesSlangMaxOverrides = 512 };
typedef struct SnesSlangOverride {
  char preset[256];
  char name[64];
  float value;
} SnesSlangOverride;
typedef struct SnesSlangOverrides {
  int count;
  SnesSlangOverride item[kSnesSlangMaxOverrides];
} SnesSlangOverrides;

void SnesSlangOverrides_Clear(SnesSlangOverrides *o);
/* Parses `text` (NUL-terminated file contents), appending/replacing. Returns
 * the number of lines accepted. Malformed lines are skipped. */
int SnesSlangOverrides_Parse(SnesSlangOverrides *o, const char *text);
/* 1 and *value when the preset has an override for `name`. */
int SnesSlangOverrides_Get(const SnesSlangOverrides *o, const char *preset,
                           const char *name, float *value);
/* Records `value`; when it equals `initial` the override is removed
 * instead. Returns 0 when the table is full. */
int SnesSlangOverrides_Set(SnesSlangOverrides *o, const char *preset,
                           const char *name, float value, float initial);
/* Serialized file text; returns the length written (truncated to cap-1). */
size_t SnesSlangOverrides_Write(const SnesSlangOverrides *o, char *out, size_t cap);

/* Environment override list, SNESRECOMP_SLANG_PARAMS="name=value;name=value"
 * (commas also separate). Calls `apply` for each well-formed pair; returns
 * how many it applied. Wins over the saved file. */
int SnesSlang_ParseParamList(const char *text,
                             void (*apply)(void *ud, const char *name, float value),
                             void *ud);

#ifdef __cplusplus
}
#endif

#endif  /* SNESRECOMP_DESKTOP_SLANG_PRESET_H_ */
