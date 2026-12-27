/* MSU-1 tracks on a slow disk: with background reads, neither the CPU thread's
 * register writes nor the audio callback may wait for a file. The chip is
 * compiled in here so that its file calls can be slowed down and counted. */
#ifndef _WIN32
#define _POSIX_C_SOURCE 200809L
#define _FILE_OFFSET_BITS 64
#endif
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <windows.h>
static CRITICAL_SECTION apu;
static void sleep_ms(unsigned ms) { Sleep(ms); }
static double now_ms(void) {
    LARGE_INTEGER t, f;
    QueryPerformanceCounter(&t); QueryPerformanceFrequency(&f);
    return 1000.0 * (double)t.QuadPart / (double)f.QuadPart;
}
void RtlApuLock(void) { EnterCriticalSection(&apu); }
void RtlApuUnlock(void) { LeaveCriticalSection(&apu); }
#else
#include <pthread.h>
#include <time.h>
static pthread_mutex_t apu;
static void sleep_ms(unsigned ms) {
    struct timespec t = {ms / 1000, (long)(ms % 1000) * 1000000L};
    nanosleep(&t, NULL);
}
static double now_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return 1000.0 * (double)t.tv_sec + (double)t.tv_nsec / 1e6;
}
void RtlApuLock(void) { pthread_mutex_lock(&apu); }
void RtlApuUnlock(void) { pthread_mutex_unlock(&apu); }
#endif
double RtlAudioOutputRate(void) { return 44100.0; }

static volatile unsigned open_delay, read_delay;
static volatile int fail_open;
static _Thread_local unsigned own_file_calls;   /* made by the calling thread */

static FILE *slow_fopen(const char *path, const char *mode) {
    ++own_file_calls;
    if (open_delay) sleep_ms(open_delay);
    return fail_open ? NULL : fopen(path, mode);
}
static size_t slow_fread(void *p, size_t size, size_t n, FILE *f) {
    ++own_file_calls;
    if (read_delay) sleep_ms(read_delay);
    return fread(p, size, n, f);
}
static int slow_fclose(FILE *f) {
    ++own_file_calls;
    if (open_delay) sleep_ms(open_delay);
    return fclose(f);
}
#define fopen slow_fopen
#define fread slow_fread
#define fclose slow_fclose
#include "../../runner/src/snes/msu1.c"
#undef fopen
#undef fread
#undef fclose

/* Printed, not assert(): a failure must not open a message box on Windows. */
#define CHECK(x) do { if (!(x)) { \
    printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #x); exit(1); } } while (0)

enum { kFrames = 60000, kLoop = 1000, kDelay = 500, kLimit = 200 };

static void pack(unsigned track) {
    char path[64];
    snprintf(path, sizeof path, "slowdisk-%u.pcm", track);
    FILE *f = fopen(path, "wb"); CHECK(f);
    const uint8_t header[8] = {'M','S','U','1', kLoop & 255, kLoop >> 8, 0, 0};
    CHECK(fwrite(header, 8, 1, f) == 1);
    for (unsigned i = 0; i < kFrames; ++i) {   /* left: position + 1, right: track */
        int16_t pair[2] = {(int16_t)(i % 30000 + 1), (int16_t)track};
        CHECK(fwrite(pair, 4, 1, f) == 1);
    }
    CHECK(!fclose(f));
}
static double worst;
static double timed;
#define TIMED(call) do { timed = now_ms(); own_file_calls = 0; call; timed = now_ms() - timed; \
    if (timed > worst) worst = timed; \
    CHECK(own_file_calls == 0); CHECK(timed < kLimit); } while (0)

static void select_track(unsigned n, unsigned control) {
    msu1_write(0x2004, (uint8_t)n); msu1_write(0x2005, (uint8_t)(n >> 8));
    msu1_write(0x2007, (uint8_t)control);
}
static int16_t out[4096 * 2];
static void callback(int frames) {
    memset(out, 0, (size_t)frames * 4);
    RtlApuLock(); msu1_mix(out, frames); RtlApuUnlock();
}
static uint64_t heard(void) {
    uint8_t image[MSU1_PLAYBACK_STATE_SIZE];
    msu1_capture_playback(image);
    return msu_get64(image + 16);
}
/* Call back until sound comes; everything before it must be plain silence. */
static void until_sound(unsigned track, unsigned position) {
    const double start = now_ms();
    for (;;) {
        TIMED(callback(256));
        if (out[1]) break;
        for (int i = 0; i < 512; ++i) CHECK(!out[i]);
        CHECK(now_ms() - start < 20000);
        sleep_ms(2);
    }
    for (unsigned i = 0; i < 256; ++i) {
        CHECK(out[2 * i] == (int16_t)((position + i) % 30000 + 1));
        CHECK(out[2 * i + 1] == (int16_t)track);
    }
}

static volatile int stop;
static void consume(void) {
    static int16_t block[512 * 2];
    while (!stop) {
        memset(block, 0, sizeof block);
        const double t = now_ms();
        RtlApuLock(); msu1_mix(block, 512); RtlApuUnlock();
        CHECK(now_ms() - t < kLimit);
        /* one track's frames at a time, in order, never another's */
        for (unsigned i = 1; i < 512; ++i)
            CHECK(block[2 * i + 1] == block[1] || !block[2 * i + 1]);
        sleep_ms(1);
    }
}
#ifdef _WIN32
static DWORD WINAPI consumer(LPVOID p) { (void)p; consume(); return 0; }
#else
static void *consumer(void *p) { (void)p; consume(); return NULL; }
#endif

int main(void) {
#ifdef _WIN32
    InitializeCriticalSection(&apu);
    _putenv_s("SNESRECOMP_MSU1", "slowdisk");
#else
    pthread_mutexattr_t recursive;
    pthread_mutexattr_init(&recursive);
    pthread_mutexattr_settype(&recursive, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&apu, &recursive);
    setenv("SNESRECOMP_MSU1", "slowdisk", 1);
#endif
    for (unsigned t = 1; t <= 4; ++t) pack(t);
    CHECK(msu1_set_background_reads(true));
    msu1_init();
    CHECK(msu1_enabled());

    /* Which tracks exist, asked for all of them at once as a game does at start. */
    open_delay = read_delay = kDelay;
    for (unsigned t = 1; t <= 47; ++t) {
        uint8_t status = 0;
        TIMED(msu1_write(0x2004, (uint8_t)t));
        TIMED(msu1_write(0x2005, 0));
        TIMED(status = msu1_read(0x2000));
        CHECK(!(status & 8) == (t <= 4));
    }

    /* Start a track: the play bit shows at once, silence until it is read, then
     * the track from its first frame. */
    TIMED(select_track(1, 3));
    CHECK((msu1_read(0x2000) & 0x58) == 0x10);
    TIMED(callback(256));
    CHECK(!out[1] && heard() == 0);
    until_sound(1, 0);
    CHECK(heard() == 256);

    /* Change track before the first one is open: the newest wins. */
    TIMED(select_track(2, 3));
    TIMED(select_track(3, 3));
    until_sound(3, 0);

    /* Bookmarks: what was heard, not what was read ahead. */
    uint8_t mark[MSU1_PLAYBACK_STATE_SIZE], same[MSU1_PLAYBACK_STATE_SIZE];
    TIMED(callback(100));
    TIMED(msu1_capture_playback(mark));
    CHECK(heard() == 356);
    TIMED(select_track(4, 3));
    until_sound(4, 0);
    bool ok = false;
    TIMED(ok = msu1_restore_playback(mark));
    CHECK(ok);
    TIMED(msu1_capture_playback(same));       /* still opening: same bookmark */
    CHECK(!memcmp(mark, same, sizeof mark));
    until_sound(3, 356);

    /* A disk slower than the music: gaps, but no frame lost or played twice.
     * Crosses the end of the track and its loop point. */
    open_delay = 0; read_delay = 60;
    select_track(1, 3);
    unsigned at = 0, gaps = 0, sound = 0;
    while (sound < 3 * kFrames / 2) {
        TIMED(callback(2048));
        if (!out[1]) { ++gaps; sleep_ms(5); continue; }
        for (unsigned i = 0; i < 2048; ++i) {
            CHECK(out[2 * i] == (int16_t)(at % 30000 + 1) && out[2 * i + 1] == 1);
            if (++at == kFrames) at = kLoop;
        }
        sound += 2048;
        CHECK(heard() == sound);
    }
    CHECK(gaps > 0);

    /* No repeat: the last frame is heard and the play bit goes out, although the
     * reader had already gone on to the loop. Repeat turned off late counts. */
    read_delay = 0;
    select_track(2, 3);
    for (sound = 0; sound < kFrames - 50; ) {
        TIMED(callback(1000));
        if (!out[1]) { sleep_ms(1); continue; }
        sound += 1000;
        if (sound == kFrames - 1000) { msu1_write(0x2007, 1); break; }
    }
    TIMED(callback(998));      /* the mixer reads one or two frames ahead */
    CHECK(out[1] && (msu1_read(0x2000) & 0x10));
    TIMED(callback(64));
    CHECK(out[2] == (int16_t)((kFrames - 1) % 30000 + 1) && !out[2 * 2 + 1] && !out[2 * 63]);
    CHECK(!(msu1_read(0x2000) & 0x10));

    /* There, but it cannot be opened: the error bit follows. */
    fail_open = 1;
    select_track(3, 3);
    for (double t = now_ms(); !(msu1_read(0x2000) & 8); sleep_ms(1)) CHECK(now_ms() - t < 5000);
    CHECK(!(msu1_read(0x2000) & 0x10));
    fail_open = 0;

    /* The callback on a thread of its own while tracks change all the time. */
#ifdef _WIN32
    HANDLE thread = CreateThread(NULL, 0, consumer, NULL, 0, NULL); CHECK(thread);
#else
    pthread_t thread; CHECK(!pthread_create(&thread, NULL, consumer, NULL));
#endif
    open_delay = 1; read_delay = 1;
    for (unsigned i = 0; i < 400; ++i) {
        TIMED(select_track(1 + i % 4, 3));
        if (i % 5 == 0) TIMED(msu1_seek_playback(i * 997u));
        if (i % 7 == 0) sleep_ms(6);
    }
    stop = 1;
#ifdef _WIN32
    WaitForSingleObject(thread, INFINITE);
#else
    pthread_join(thread, NULL);
#endif

    /* Back to reads in the caller: samples are there on the first call. */
    open_delay = read_delay = 0;
    CHECK(!msu1_set_background_reads(false));
    select_track(4, 3);
    callback(256);
    CHECK(out[0] == 1 && out[1] == 4);

    select_track(99, 0);   /* let go of the file */
    for (unsigned t = 1; t <= 4; ++t) {
        char path[64];
        snprintf(path, sizeof path, "slowdisk-%u.pcm", t);
        CHECK(!remove(path));
    }
    printf("MSU-1 on a slow disk passed: %d ms per file call, longest wait %.1f ms\n",
           kDelay, worst);
    return 0;
}
