/* Private, optimized owner-review controls. No listener or diagnostic history.
 * Commands are atomically replaced by the native selector in its own profile. */
#include "review_control.h"
#if SNESRECOMP_PRIVATE_REVIEW
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <process.h>
#define review_pid _getpid
#else
#include <unistd.h>
#define review_pid getpid
#endif
static const char *s_control_path, *s_status_path, *s_picture_path;
static unsigned long long s_nonce;
static unsigned s_until;
static int s_control, s_load = -1, s_save = -1, s_picture, s_dirty, s_injected;
static uint32_t s_inputs;
static double s_next_poll;
static const char *s_result = "ready";

void SnesReviewBegin(void) {
  s_control_path = getenv("SNESRECOMP_REVIEW_CONTROL");
  s_status_path = getenv("SNESRECOMP_REVIEW_STATUS");
  s_picture_path = getenv("SNESRECOMP_REVIEW_PICTURE");
  s_dirty = s_control_path && s_status_path;
}
int SnesReviewStartPaused(void) {
  const char *value = getenv("SNESRECOMP_REVIEW_START_PAUSED");
  return s_control_path && s_status_path && value && atoi(value) != 0;
}
void SnesReviewPoll(double now, unsigned frame, int connected) {
  if (!s_control_path || !s_status_path) return;
  if (s_until && frame >= s_until) {
    s_until = 0; s_control = 1; s_result = "paused at requested frame"; s_dirty = 1;
  }
  if (now < s_next_poll) return;
  s_next_poll = now + 0.1;
  FILE *input = fopen(s_control_path, "r");
  if (!input) return;
  unsigned long long nonce = 0;
  char command[32] = {0}, argument[64] = {0};
  int fields = fscanf(input, "%llu %31s %63s", &nonce, command, argument);
  fclose(input);
  if (fields < 2 || !nonce || nonce == s_nonce) return;
  s_nonce = nonce; s_dirty = 1; s_result = "accepted";
  if (!strcmp(command, "status")) return;
  if (connected) { s_result = "local controls unavailable in netplay"; return; }
  char *end = NULL;
  unsigned long value = fields == 3 ? strtoul(argument, &end, 0) : 0;
  int number = fields == 3 && end != argument && !*end;
  if (!strcmp(command, "pause")) { s_control = 1; s_until = 0; }
  else if (!strcmp(command, "run")) { s_control = 2; s_until = 0; }
  else if (!strcmp(command, "quit")) s_control = 3;
  else if (!strcmp(command, "step")) { s_control = 4; s_until = 0; }
  else if (!strcmp(command, "run-until") && number && value <= UINT32_MAX) {
    s_until = value > frame ? (unsigned)value : 0;
    s_control = s_until ? 2 : 1;
  }
  else if (!strcmp(command, "buttons") && number && value <= 0xffffu) {
    s_inputs = (uint32_t)value; s_injected = 1;
  }
  else if (!strcmp(command, "input-live")) { s_inputs = 0; s_injected = 0; }
  else if (!strcmp(command, "shot") && s_picture_path) s_picture = 1;
  else if (!strcmp(command, "save") && number && value < 10) {
    s_save = (int)value; s_result = "save queued; inspect the existing state operation result";
  }
  else if (!strcmp(command, "load") && number && value < 10) {
    s_load = (int)value; s_result = "load queued; inspect the existing state operation result";
  }
  else s_result = "unsupported command or argument";
}
void SnesReviewPublish(unsigned frame, int paused) {
  if (!s_dirty || !s_status_path) return;
  FILE *output = fopen(s_status_path, "w");
  if (!output) return;
  fprintf(output, "{\"private_review\":true,\"pid\":%ld,\"ack_nonce\":%llu,"
      "\"frame\":%u,\"paused\":%s,\"result\":\"%s\","
      "\"diagnostic_histories\":false}\n",
      (long)review_pid(), s_nonce, frame, paused ? "true" : "false", s_result);
  fclose(output); s_dirty = 0;
}
int SnesReviewConsumeControl(void) { int v = s_control; s_control = 0; return v; }
int SnesReviewConsumeLoad(void) { int v = s_load; s_load = -1; return v; }
int SnesReviewConsumeSave(void) { int v = s_save; s_save = -1; return v; }
uint32_t SnesReviewInputs(void) { return s_inputs; }
void SnesReviewReleaseInput(void) { s_inputs = 0; s_injected = 0; s_until = 0; }
uint32_t SnesReviewActiveMask(void) { return s_injected ? UINT32_C(1) << 30 : 0; }
const char *SnesReviewTakePicture(void) {
  if (!s_picture) return NULL;
  s_picture = 0; return s_picture_path;
}
#endif
