#ifndef SNESRECOMP_REVIEW_CONTROL_H
#define SNESRECOMP_REVIEW_CONTROL_H
#include <stdint.h>
#ifndef SNESRECOMP_PRIVATE_REVIEW
#define SNESRECOMP_PRIVATE_REVIEW 0
#endif
#if SNESRECOMP_PRIVATE_REVIEW
void SnesReviewBegin(void);
int SnesReviewStartPaused(void);
void SnesReviewPoll(double now, unsigned frame, int connected);
void SnesReviewPublish(unsigned frame, int paused);
int SnesReviewConsumeControl(void);
int SnesReviewConsumeLoad(void);
int SnesReviewConsumeSave(void);
uint32_t SnesReviewInputs(void);
void SnesReviewReleaseInput(void);
uint32_t SnesReviewActiveMask(void);
const char *SnesReviewTakePicture(void);
#else
static inline void SnesReviewBegin(void) {}
static inline int SnesReviewStartPaused(void) { return 0; }
static inline void SnesReviewPoll(double now, unsigned frame, int connected) { (void)now; (void)frame; (void)connected; }
static inline void SnesReviewPublish(unsigned frame, int paused) { (void)frame; (void)paused; }
static inline int SnesReviewConsumeControl(void) { return 0; }
static inline int SnesReviewConsumeLoad(void) { return -1; }
static inline int SnesReviewConsumeSave(void) { return -1; }
static inline uint32_t SnesReviewInputs(void) { return 0; }
static inline void SnesReviewReleaseInput(void) {}
static inline uint32_t SnesReviewActiveMask(void) { return 0; }
static inline const char *SnesReviewTakePicture(void) { return 0; }
#endif
#endif
