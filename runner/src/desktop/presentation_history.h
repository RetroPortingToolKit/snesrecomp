#pragma once
#include <stddef.h>
#include <stdint.h>
/* Diagnostic picture history. Never rewinds simulation or native saves. */
void SnesPresentationHistoryRecord(const uint8_t *pixels, size_t pitch, int width, int height);
void SnesPresentationHistoryClear(void);
void SnesPresentationHistoryToggle(void);
void SnesPresentationHistoryBack(void);
void SnesPresentationHistoryForward(void);
int SnesPresentationHistoryHold(void);
const uint8_t *SnesPresentationHistoryPicture(int *width, int *height);
