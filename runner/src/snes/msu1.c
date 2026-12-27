/* MSU-1 hardware core. See msu1.h for the model and the threading
 * contract. Self-contained: no SDL dependency — it borrows the APU mutex
 * (RtlApuLock/RtlApuUnlock) to serialise its state against the audio
 * thread, the same lock the S-DSP ports already use. Files are never opened
 * or read under that lock while reads run in the background: see "track
 * reader" below. */
#ifndef _WIN32
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#ifndef _FILE_OFFSET_BITS
#define _FILE_OFFSET_BITS 64
#endif
#endif
#include "msu1.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <math.h>
#include <sys/stat.h>
#ifdef _WIN32
#include <windows.h>   /* FindFirstFileA / FindNextFileA — MSVC has no <dirent.h> */
#else
#include <dirent.h>
#include <pthread.h>
#endif

#ifndef S_ISDIR
#define S_ISDIR(m) (((m) & _S_IFMT) == _S_IFDIR)
#endif
#ifndef S_ISREG
#define S_ISREG(m) (((m) & _S_IFMT) == _S_IFREG)
#endif

/* The audio thread already holds this around RtlRenderAudio; the CPU
 * thread takes it for register accesses. SDL mutexes are recursive, so
 * nesting is safe. Declared here to avoid coupling to common_rtl.h. */
extern void RtlApuLock(void);
extern void RtlApuUnlock(void);
/* The device rate the host actually opened (common_rtl.c RtlSetAudioOutputRate
 * / RtlAudioOutputRate). msu1_mix resamples the fixed 44.1 kHz track rate onto
 * this, the rate recomp-audio-core delivers the S-DSP output at. */
extern double RtlAudioOutputRate(void);

#define MSU1_RATE            44100
#define MSU1_FRAMES_PER_BLK  (MSU1_RATE / 60)   /* 735 = 44100/60; historical unit, no
                                                    longer msu1_mix's per-call quantum
                                                    (see msu1_mix) */
#define MSU1_PCM_HEADER      8                  /* "MSU1" + uint32 loop point */
#define MSU1_REVISION        0x01
#define MSU1_PATH_MAX        1024

/* Status register ($2000 read) bit layout. */
#define MSU1_ST_DATA_BUSY    0x80
#define MSU1_ST_AUDIO_BUSY   0x40
#define MSU1_ST_AUDIO_REPEAT 0x20
#define MSU1_ST_AUDIO_PLAY   0x10
#define MSU1_ST_AUDIO_ERROR  0x08   /* track missing / load failed */

static const char kMsuId[6] = { 'S', '-', 'M', 'S', 'U', '1' };

static struct {
    bool   armed;        /* env said "on" */
    bool   opted_out;    /* env said "off": no auto-detect either */
    bool   auto_base;    /* derive base from ROM path */
    bool   have_base;
    char   base[MSU1_PATH_MAX];
    char   data_path[MSU1_PATH_MAX]; /* exact selected file, including extension case */

    /* Audio channel */
    bool   have_track;   /* its file exists; the reader may still be opening it */
    bool   placed;       /* the reader has it open and `position` is set */
    bool   started;      /* some of it was mixed */
    bool   refilling;    /* ran dry: wait for more than the bare minimum */
    uint64_t position;   /* track frame at the head of the reader's ring */
    bool   playing;
    bool   repeat;
    bool   audio_error;  /* last track select missing/invalid */
    uint8_t volume;      /* 0..255 linear */
    uint16_t track_lo;   /* latched low byte of $2004, committed on $2005 */
    uint16_t selected_track;
    bool selected;
    bool audio_busy;     /* $2000 bit 6; a guest may play at once, so never set today */

    /* Data channel */
    bool   data_busy;    /* $2000 bit 7; likewise never set today */
    FILE  *data;         /* <base>.msu, opened lazily */
    bool   data_tried;   /* attempted to open data file */
    uint8_t seek[4];     /* latched $2000-$2003, committed on $2003 */
} g;

/* Continuous-phase resample state for msu1_mix: 44.1 kHz track rate -> host
 * output rate, carried ACROSS calls the same way rtl_render_native
 * (common_rtl.c) carries its native->device phase. s_mix_buf is a growable
 * scratch buffer sized to each call's need; s_mix_carry holds the handful of
 * frames (always < ~2, since need is sized per-call) not yet fully consumed.
 * Reset in msu_select_track so a stale tail from the previous track can never
 * bleed into the next one. */
static int16_t *s_mix_buf;
static int s_mix_buf_cap;         /* frames capacity of s_mix_buf */
static double s_mix_phase;        /* fractional 44.1kHz position, carried over */
static uint64_t s_mix_consumed;
static int16_t s_mix_carry[8 * 2];
static int s_mix_carry_count;
static Msu1TrackResolver s_track_resolver;
static void *s_track_context;

/* ── track reader ────────────────────────────────────────────────────── */

/* All track file access is here. The mixer takes frames out of a ring and
 * never touches the file; the reader fills the ring. The reader runs on its own
 * thread once msu1_set_background_reads(true) was called, else inline in the
 * caller, which keeps captures and tests repeatable. Same code either way.
 *
 * r.lock is held for bookkeeping only, never across a file call. Lock order:
 * APU lock, then r.lock. */
#ifdef _WIN32
typedef SRWLOCK MsuLock;
typedef CONDITION_VARIABLE MsuCond;
#define MSU_LOCK_INIT SRWLOCK_INIT
#define MSU_COND_INIT CONDITION_VARIABLE_INIT
static void msu_lock(MsuLock *l) { AcquireSRWLockExclusive(l); }
static void msu_unlock(MsuLock *l) { ReleaseSRWLockExclusive(l); }
static void msu_wait(MsuCond *c, MsuLock *l) { SleepConditionVariableSRW(c, l, INFINITE, 0); }
static void msu_wake(MsuCond *c) { WakeAllConditionVariable(c); }
#else
typedef pthread_mutex_t MsuLock;
typedef pthread_cond_t MsuCond;
#define MSU_LOCK_INIT PTHREAD_MUTEX_INITIALIZER
#define MSU_COND_INIT PTHREAD_COND_INITIALIZER
static void msu_lock(MsuLock *l) { pthread_mutex_lock(l); }
static void msu_unlock(MsuLock *l) { pthread_mutex_unlock(l); }
static void msu_wait(MsuCond *c, MsuLock *l) { pthread_cond_wait(c, l); }
static void msu_wake(MsuCond *c) { pthread_cond_broadcast(c); }
#endif

/* The data channel (g.data, g.data_tried, g.seek) has its own lock. A guest read
 * of $2001 needs its byte now, so the CPU thread waits for the disk there, but
 * the audio thread must not. Taken after the APU lock when both are held. */
static MsuLock s_data_lock = MSU_LOCK_INIT;
static void msu_open_data(void) {
    if (g.data || g.data_tried) return;
    g.data_tried = true;
    char dn[MSU1_PATH_MAX + 8];
    if (g.data_path[0]) snprintf(dn, sizeof(dn), "%s", g.data_path);
    else snprintf(dn, sizeof(dn), "%s.msu", g.base);
    g.data = fopen(dn, "rb");
}

#define MSU_RING_FRAMES   131072u   /* 2.97 s */
#define MSU_CHUNK_FRAMES  8192u     /* largest single read; also the refill step */
#define MSU_FIRST_FRAMES  2048u     /* read into an empty ring, so sound starts soon */

static struct {
    MsuLock lock;
    MsuCond work;        /* something for the reader */
    MsuCond rest;        /* `busy` ended */
    bool background;     /* the thread reads; false: the caller does */
    bool have_thread;
    bool busy;           /* a file call is running, outside the lock */

    /* Request: the newest one wins. */
    uint32_t wanted;
    bool     want_open;  /* false: just let go of the file */
    char     path[MSU1_PATH_MAX + 32];
    uint64_t elapsed;    /* source frames already played */
    bool     repeat;

    /* Answer, valid while opened == wanted. */
    uint32_t opened;
    bool     failed;     /* could not open it, or it holds no sample */
    bool     cut;        /* the file ended or failed before its size said */
    uint32_t loop_point; /* in sample-frames from the first sample */
    uint64_t frames;
    uint64_t start;      /* track position of the first frame put in the ring */

    /* The ring always continues at the loop point after the last frame, so the
     * repeat bit can change at any time: the mixer stops there without it. */
    unsigned head, count;

    /* The reader's own. */
    FILE    *file;
    long     data_start; /* byte offset of frame 0 (8 for MSU1 header, 0 if raw) */
    uint64_t file_pos;
    bool     seek;       /* file cursor is not at file_pos */
} r = { .lock = MSU_LOCK_INIT, .work = MSU_COND_INIT, .rest = MSU_COND_INIT };
static int16_t s_ring[MSU_RING_FRAMES * 2];

static bool msu_seek64(FILE *file, int64_t offset, int origin) {
#ifdef _WIN32
    return _fseeki64(file,offset,origin)==0;
#else
    return fseeko(file,(off_t)offset,origin)==0;
#endif
}
static int64_t msu_tell64(FILE *file) {
#ifdef _WIN32
    return _ftelli64(file);
#else
    return (int64_t)ftello(file);
#endif
}

/* Open a track and read its header. Standard MSU files carry an 8-byte "MSU1" +
 * loop-point header; permissively, a file lacking the magic is treated as raw
 * 44.1 kHz stereo PCM from byte 0 (loop to start). NULL when there is no
 * complete sample frame in it. */
static FILE *msu_open_track(const char *path, uint32_t *loop_point, long *data_start,
                            uint64_t *frames) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    uint8_t hdr[MSU1_PCM_HEADER];
    *loop_point = 0;
    *data_start = 0;
    if (fread(hdr, 1, MSU1_PCM_HEADER, f) == MSU1_PCM_HEADER &&
        hdr[0] == 'M' && hdr[1] == 'S' && hdr[2] == 'U' && hdr[3] == '1') {
        *loop_point = (uint32_t)hdr[4] | ((uint32_t)hdr[5] << 8) |
                      ((uint32_t)hdr[6] << 16) | ((uint32_t)hdr[7] << 24);
        *data_start = MSU1_PCM_HEADER;
    }
    int64_t end = msu_seek64(f, 0, SEEK_END) ? msu_tell64(f) : 0;
    if (end < *data_start + 4) { fclose(f); return NULL; }
    *frames = (uint64_t)(end - *data_start) / 4;
    return f;
}

/* Do one piece of file work. r.lock is held on entry and exit and released
 * around the file calls. False: nothing to do now. */
static bool msu_reader_step(void) {
    static char path[sizeof(r.path)];   /* one reader at a time: see r.busy */
    const uint32_t id = r.wanted;

    if (r.opened != id) {
        FILE *old = r.file, *f = NULL;
        const bool open = r.want_open, repeat = r.repeat;
        const uint64_t elapsed = r.elapsed;
        uint32_t loop_point = 0;
        long data_start = 0;
        uint64_t frames = 0;
        if (open) memcpy(path, r.path, sizeof(path));
        r.file = NULL;
        r.busy = true;
        msu_unlock(&r.lock);
        if (old) fclose(old);
        if (open) f = msu_open_track(path, &loop_point, &data_start, &frames);
        msu_lock(&r.lock);
        r.busy = false;
        msu_wake(&r.rest);
        r.file = f;
        if (r.wanted != id) return true;   /* replaced meanwhile: the next step closes it */
        uint64_t position = elapsed;
        if (f && position >= frames)
            position = repeat && loop_point < frames
                ? loop_point + (position - frames) % (frames - loop_point) : frames;
        r.failed = open && !f;
        r.cut = false;
        r.loop_point = loop_point;
        r.data_start = data_start;
        r.frames = frames;
        r.start = r.file_pos = position;
        r.seek = true;
        r.head = r.count = 0;
        r.opened = id;
        return true;
    }

    if (!r.file || r.cut || MSU_RING_FRAMES - r.count < MSU_CHUNK_FRAMES) return false;
    if (r.file_pos >= r.frames) {
        if (r.loop_point >= r.frames) return false;   /* nothing to loop to */
        r.file_pos = r.loop_point;
        r.seek = true;
    }
    const unsigned at = (r.head + r.count) % MSU_RING_FRAMES;
    uint64_t n = r.count ? MSU_CHUNK_FRAMES : MSU_FIRST_FRAMES;
    if (n > MSU_RING_FRAMES - at) n = MSU_RING_FRAMES - at;
    if (n > r.frames - r.file_pos) n = r.frames - r.file_pos;
    FILE *f = r.file;
    const bool seek = r.seek;
    const int64_t offset = r.data_start + (int64_t)r.file_pos * 4;
    r.busy = true;
    msu_unlock(&r.lock);
    /* The mixer reads only the `count` frames from `head`, so this part of the
     * ring is the reader's until count grows. */
    size_t got = 0;
    if (!seek || msu_seek64(f, offset, SEEK_SET))
        got = fread(s_ring + (size_t)at * 2, 4, (size_t)n, f);
    msu_lock(&r.lock);
    r.busy = false;
    msu_wake(&r.rest);
    if (r.wanted != id) return true;
    r.seek = got != n;
    r.file_pos += got;
    r.count += (unsigned)got;
    if (!got) r.cut = true;
    return true;
}

#ifdef _WIN32
static DWORD WINAPI msu_reader_main(LPVOID unused) {
#else
static void *msu_reader_main(void *unused) {
#endif
    (void)unused;
    msu_lock(&r.lock);
    for (;;)
        if (!r.background || r.busy || !msu_reader_step()) msu_wait(&r.work, &r.lock);
}

/* Reads done by the caller. r.lock held. */
static bool msu_read_inline(void) {
    while (r.busy) msu_wait(&r.rest, &r.lock);
    return msu_reader_step();
}

bool msu1_set_background_reads(bool on) {
    msu_lock(&r.lock);
    if (on && !r.have_thread) {
#ifdef _WIN32
        HANDLE t = CreateThread(NULL, 0, msu_reader_main, NULL, 0, NULL);
        r.have_thread = t != NULL;
        if (t) CloseHandle(t);
#else
        pthread_t t;
        r.have_thread = pthread_create(&t, NULL, msu_reader_main, NULL) == 0;
        if (r.have_thread) pthread_detach(t);
#endif
    }
    r.background = on && r.have_thread;
    on = r.background;
    msu_wake(&r.work);
    msu_unlock(&r.lock);
    return on;
}

/* Ask for a track (path) or let go of the current one (NULL). */
static void msu_request_track(const char *path, uint64_t elapsed, bool repeat) {
    msu_lock(&r.lock);
    r.wanted++;
    r.want_open = path != NULL;
    if (path) snprintf(r.path, sizeof(r.path), "%s", path);
    r.elapsed = elapsed;
    r.repeat = repeat;
    if (r.background) msu_wake(&r.work);
    else while (r.opened != r.wanted) msu_read_inline();
    msu_unlock(&r.lock);
}

/* Whether a track file is there and long enough to hold a sample. Answered from
 * the directory, without opening the file: a guest probing its tracks must get
 * its error bit at once, and opening is what a sleeping disk or a virus scanner
 * makes slow. */
static bool msu_track_file_ok(const char *path) {
#ifdef _WIN32
    WIN32_FILE_ATTRIBUTE_DATA a;
    if (!GetFileAttributesExA(path, GetFileExInfoStandard, &a) ||
        (a.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) return false;
    if (a.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) return true;  /* a link's own size is 0 */
    const uint64_t size = (uint64_t)a.nFileSizeHigh << 32 | a.nFileSizeLow;
#else
    struct stat st;
    if (stat(path, &st) != 0 || !S_ISREG(st.st_mode)) return false;
    const uint64_t size = (uint64_t)st.st_size;
#endif
    return size >= MSU1_PCM_HEADER + 4;
}

/* Take over the reader's answer once it is there. APU lock held. */
static void msu_poll_track(void) {
    if (!g.have_track || g.placed) return;
    msu_lock(&r.lock);
    if (r.opened == r.wanted) {
        if (r.failed) {
            g.have_track = false;
            g.playing = false;
            g.audio_error = true;
        } else {
            g.placed = true;
            g.position = r.start;
            if (r.start >= r.frames && !(g.repeat && r.loop_point < r.frames))
                g.playing = false;   /* a bookmark at the end of the track */
        }
    }
    msu_unlock(&r.lock);
}

/* ── audio track loading ─────────────────────────────────────────────── */

static void msu_close_track(void) {
    g.have_track = g.placed = g.started = g.refilling = false;
    msu_request_track(NULL, 0, false);
}

/* Select a track, `elapsed` source frames in. Selecting stops playback (spec);
 * the caller starts it again. Not called with the APU lock held: the lock is
 * free while the file is looked up, so the sound never waits for that. */
static void msu_select_track(uint16_t track, uint64_t elapsed, bool repeat) {
    char fn[MSU1_PATH_MAX + 32] = {0};
    bool ok = true;
    RtlApuLock();
    g.playing = false;
    g.audio_error = false;
    g.selected = true; g.selected_track = track;
    /* A new track starts its own 44.1 kHz stream; don't let a leftover
     * resample tail or phase from the previous track bleed into it. */
    s_mix_phase = 0.0;
    s_mix_consumed = elapsed;
    s_mix_carry_count = 0;
    if (s_track_resolver)
        ok = s_track_resolver(s_track_context, g.base, track, fn, sizeof(fn)) &&
             fn[0] && memchr(fn, 0, sizeof(fn));
    else
        snprintf(fn, sizeof(fn), "%s-%u.pcm", g.base, (unsigned)track);
    RtlApuUnlock();

    ok = ok && msu_track_file_ok(fn);

    RtlApuLock();
    if (ok) {
        g.have_track = true;
        g.placed = g.started = g.refilling = false;
        msu_request_track(fn, elapsed, repeat);
        msu_poll_track();
    } else {
        msu_close_track();
        g.audio_error = true;
    }
    RtlApuUnlock();
}

void msu1_set_track_resolver(Msu1TrackResolver resolver, void *context) {
    RtlApuLock();
    s_track_resolver = resolver;
    s_track_context = context;
    RtlApuUnlock();
}

/* ── lifecycle ───────────────────────────────────────────────────────── */

static int ci_eq(const char *a, const char *b) {
    for (; *a && *b; a++, b++) {
        char ca = (*a >= 'A' && *a <= 'Z') ? (char)(*a + 32) : *a;
        char cb = (*b >= 'A' && *b <= 'Z') ? (char)(*b + 32) : *b;
        if (ca != cb) return 0;
    }
    return *a == *b;
}

/* True if `name` matches "<base>-<N>.pcm" (case-insensitive .pcm) with N a
 * run of digits. On success copies the "<base>" part into `out`. The base
 * itself may contain '-' (e.g. "...the_-_A_Link...") since we only strip the
 * FINAL "-<digits>.pcm". */
static int msu_match_track_name(const char *name, char *out, size_t out_sz) {
    size_t L = strlen(name);
    if (L < 7) return 0;                                   /* "x-1.pcm" min */
    if (!(  (name[L-4] == '.') &&
            (name[L-3]=='p'||name[L-3]=='P') &&
            (name[L-2]=='c'||name[L-2]=='C') &&
            (name[L-1]=='m'||name[L-1]=='M') )) return 0;
    size_t i = L - 4;                                      /* index of '.' */
    if (i == 0 || !isdigit((unsigned char)name[i-1])) return 0;
    while (i > 0 && isdigit((unsigned char)name[i-1])) i--; /* skip digits */
    if (i == 0 || name[i-1] != '-') return 0;             /* need the '-' */
    size_t base_len = i - 1;
    if (base_len == 0 || base_len >= out_sz) return 0;
    memcpy(out, name, base_len);
    out[base_len] = '\0';
    return 1;
}

/* Permissive base resolution: if g.base names a directory, scan it and adopt
 * the pack base ("<dir>/<name>") shared by the most "<name>-<N>.pcm" files —
 * so SNESRECOMP_MSU1 can point at a folder regardless of the pack's exact
 * name. No-op when g.base is already a file prefix. */
static void msu_resolve_base_if_dir(void) {
    struct stat st;
    if (stat(g.base, &st) != 0 || !S_ISDIR(st.st_mode)) return;

    char dir[MSU1_PATH_MAX];
    strncpy(dir, g.base, sizeof(dir) - 1);
    dir[sizeof(dir) - 1] = '\0';
    size_t dlen = strlen(dir);
    while (dlen && (dir[dlen-1] == '/' || dir[dlen-1] == '\\')) dir[--dlen] = '\0';

    /* Tally candidate bases; keep the one backing the most tracks. The
     * directory enumeration is the only platform-specific part — MSVC has no
     * <dirent.h>, so Windows uses FindFirstFileA/FindNextFileA. The per-entry
     * tally below is shared. */
    struct { char base[MSU1_PATH_MAX]; int count; } cand[16];
    int ncand = 0;
    char nb[MSU1_PATH_MAX];

#ifdef _WIN32
    char pat[MSU1_PATH_MAX];
    snprintf(pat, sizeof(pat), "%s\\*", dir);
    WIN32_FIND_DATAA fd;
    HANDLE h = FindFirstFileA(pat, &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        const char *name = fd.cFileName;
#else
    DIR *d = opendir(dir);
    if (!d) return;
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        const char *name = ent->d_name;
#endif
        if (msu_match_track_name(name, nb, sizeof(nb))) {
            int found = 0;
            for (int k = 0; k < ncand; k++) {
                if (strcmp(cand[k].base, nb) == 0) { cand[k].count++; found = 1; break; }
            }
            if (!found && ncand < 16) {
                strcpy(cand[ncand].base, nb);
                cand[ncand].count = 1;
                ncand++;
            }
        }
#ifdef _WIN32
    } while (FindNextFileA(h, &fd));
    FindClose(h);
#else
    }
    closedir(d);
#endif

    int best = -1;
    for (int k = 0; k < ncand; k++)
        if (best < 0 || cand[k].count > cand[best].count) best = k;
    if (best < 0) return;   /* no "<name>-<N>.pcm" here — leave base as-is */

    snprintf(g.base, sizeof(g.base), "%s/%s", dir, cand[best].base);
    printf("[MSU-1] pack base auto-detected: %s (%d tracks)\n",
           g.base, cand[best].count);
    fflush(stdout);
}

void msu1_init(void) {
    /* Cold game/profile changes may initialize again in the same process. No APU
     * lock: the first call comes before the host has created it. */
    msu_close_track();
    msu_lock(&s_data_lock);
    if (g.data) fclose(g.data);
    memset(&g, 0, sizeof(g));
    msu_unlock(&s_data_lock);
    s_mix_phase = 0; s_mix_consumed = 0; s_mix_carry_count = 0;
    g.volume = 255;  /* full unless the game says otherwise */
    const char *e = getenv("SNESRECOMP_MSU1");
    if (!e || !*e) return;                 /* unset: msu1_set_rom_path may still auto-detect */
    if (ci_eq(e, "0") || ci_eq(e, "off") || ci_eq(e, "false") || ci_eq(e, "none") ||
        ci_eq(e, "no")) {
        g.opted_out = true;                /* explicit opt-out: never auto-detect */
        return;
    }
    g.armed = true;
    if (ci_eq(e, "1") || ci_eq(e, "on") || ci_eq(e, "auto") || ci_eq(e, "true")) {
        g.auto_base = true;                /* base supplied later via ROM path */
    } else {
        strncpy(g.base, e, sizeof(g.base) - 1);
        g.have_base = true;
        struct stat st;
        const size_t length = strlen(g.base);
        if (length > 4 && ci_eq(g.base + length - 4, ".msu") &&
            stat(g.base, &st) == 0 && S_ISREG(st.st_mode)) {
            memcpy(g.data_path, g.base, length + 1);
            g.base[length - 4] = '\0';
        } else {
            msu_resolve_base_if_dir();     /* retain existing folder/prefix choices */
        }
    }
    printf("[MSU-1] enabled: base='%s'\n",
           g.have_base ? g.base : "(awaiting ROM path)");
    fflush(stdout);
}

void msu1_set_rom_path(const char *rom_path) {
    if (!g.armed || g.opted_out || !g.auto_base || g.have_base || !rom_path || !*rom_path) return;
    char base[MSU1_PATH_MAX];
    strncpy(base, rom_path, sizeof(base) - 1);
    base[sizeof(base) - 1] = '\0';
    /* Strip the extension, but only if the dot follows the last path
     * separator (don't chop "my.dir/rom"). */
    char *dot = strrchr(base, '.');
    char *sep = strrchr(base, '/');
    char *bsl = strrchr(base, '\\');
    if (bsl > sep) sep = bsl;
    if (dot && (!sep || dot > sep)) *dot = '\0';
    snprintf(g.base, sizeof(g.base), "%s", base);
    g.have_base = true;
}

bool msu1_enabled(void) {
    return g.armed && g.have_base;
}

static void msu_put64(uint8_t *out, uint64_t value) {
    for (unsigned i=0; i<8; ++i) out[i]=(uint8_t)(value>>(i*8));
}
static uint64_t msu_get64(const uint8_t *in) {
    uint64_t value=0;
    for (unsigned i=0; i<8; ++i) value|=(uint64_t)in[i]<<(i*8);
    return value;
}
_Static_assert(sizeof(double)==sizeof(uint64_t), "MSU bookmark requires a 64-bit double");
void msu1_capture_playback(uint8_t out[MSU1_PLAYBACK_STATE_SIZE]) {
    RtlApuLock();
    msu_poll_track();
    memset(out,0,MSU1_PLAYBACK_STATE_SIZE);memcpy(out,"MSUP",4);out[4]=1;
    out[5]=(uint8_t)(g.selected | g.playing<<1 | g.repeat<<2 | g.audio_error<<3);
    out[6]=g.volume;out[7]=(uint8_t)g.track_lo;
    out[8]=(uint8_t)g.selected_track;out[9]=(uint8_t)(g.selected_track>>8);
    uint64_t phase=0;memcpy(&phase,&s_mix_phase,sizeof(phase));
    msu_put64(out+16,s_mix_consumed);msu_put64(out+24,phase);
    RtlApuUnlock();
}
bool msu1_playback_state_valid(const uint8_t in[MSU1_PLAYBACK_STATE_SIZE]) {
    if (!in || memcmp(in,"MSUP",4) || in[4]!=1 || (in[5]&~15)) return false;
    for (unsigned i=10; i<16; ++i) if (in[i]) return false;
    if ((in[5]&2) && (!(in[5]&1) || (in[5]&8))) return false;
    if ((in[5]&8) && !(in[5]&1)) return false;
    uint64_t bits=msu_get64(in+24);double phase;
    memcpy(&phase,&bits,sizeof(phase));
    return isfinite(phase) && phase>=0 && phase<1;
}
bool msu1_restore_playback(const uint8_t in[MSU1_PLAYBACK_STATE_SIZE]) {
    if (!msu1_playback_state_valid(in) || !msu1_enabled()) return false;
    const uint16_t track=(uint16_t)(in[8]|(unsigned)in[9]<<8);
    const bool open=(in[5]&9)==1;   /* selected, and not as a missing track */
    if (open) msu_select_track(track,msu_get64(in+16),(in[5]&4)!=0);
    RtlApuLock();
    if (!open) {
        msu_close_track();
        g.selected=(in[5]&1)!=0;g.selected_track=g.selected?track:0;
        g.playing=false;g.audio_error=(in[5]&8)!=0;
        s_mix_carry_count=0;s_mix_phase=0;s_mix_consumed=0;
    }
    g.repeat=(in[5]&4)!=0;g.volume=in[6];g.track_lo=in[7];
    const bool ok=!open || g.have_track;
    if (open && ok) {
        uint64_t bits=msu_get64(in+24);memcpy(&s_mix_phase,&bits,sizeof(bits));
        g.playing=(in[5]&2)!=0;
        /* Already open (reads in the caller): a bookmark at the end stops now. */
        if (g.placed) {g.placed=false;msu_poll_track();}
    }
    RtlApuUnlock();return ok;
}

/* ── whole-chip save state ───────────────────────────────────────────── */

void msu1_save_state(uint8_t out[MSU1_STATE_SIZE]) {
    RtlApuLock();
    memset(out, 0, MSU1_STATE_SIZE);
    memcpy(out, "MSUS", 4);
    out[4] = 1;
    out[5] = (uint8_t)((g.data_busy ? MSU1_ST_DATA_BUSY : 0) |
                       (g.audio_busy ? MSU1_ST_AUDIO_BUSY : 0));
    msu_lock(&s_data_lock);
    const int64_t data_pos = g.data ? msu_tell64(g.data) : 0;
    out[6] = g.data != NULL;
    memcpy(out + 8, g.seek, 4);
    msu_unlock(&s_data_lock);
    msu_put64(out + 16, data_pos < 0 ? 0 : (uint64_t)data_pos);
    msu1_capture_playback(out + 32);
    RtlApuUnlock();
}

bool msu1_state_valid(const uint8_t *in, size_t size) {
    if (!in || size < MSU1_STATE_SIZE || memcmp(in, "MSUS", 4) || in[4] != 1 ||
        (in[5] & ~0xc0) || in[6] > 1 || in[7])
        return false;
    for (unsigned i = 12; i < 16; ++i) if (in[i]) return false;
    return msu1_playback_state_valid(in + 32);
}

/* A state from before this chunk existed, or one saved with MSU-1 off: the
 * chip's guest-visible playback is unknown, so stop it rather than keep
 * playing whatever the live run had selected. Registers are left alone. */
void msu1_state_absent(void) {
    RtlApuLock();
    if (msu1_enabled()) {
        msu_close_track();
        g.selected = false; g.selected_track = 0;
        g.playing = false; g.audio_error = false;
        g.audio_busy = g.data_busy = false;
        s_mix_carry_count = 0; s_mix_phase = 0; s_mix_consumed = 0;
    }
    RtlApuUnlock();
}

bool msu1_load_state(const uint8_t *in, size_t size) {
    if (!msu1_state_valid(in, size) || !msu1_enabled()) return false;
    RtlApuLock();
    g.data_busy = (in[5] & MSU1_ST_DATA_BUSY) != 0;
    g.audio_busy = (in[5] & MSU1_ST_AUDIO_BUSY) != 0;
    RtlApuUnlock();
    msu_lock(&s_data_lock);
    memcpy(g.seek, in + 8, 4);
    if (g.data) { fclose(g.data); g.data = NULL; }
    g.data_tried = false;
    if (in[6]) {
        msu_open_data();   /* missing file: reads return 0, as before */
        uint64_t pos = msu_get64(in + 16);
        if (g.data && (pos > (uint64_t)INT64_MAX || !msu_seek64(g.data, (int64_t)pos, SEEK_SET))) {
            fclose(g.data); g.data = NULL;
        }
    }
    msu_unlock(&s_data_lock);
    /* A missing or short track leaves the error status the hardware shows
     * and playback stopped; the rest of the chip still restores. */
    msu1_restore_playback(in + 32);
    return true;
}

/* ── register interface (CPU thread) ─────────────────────────────────── */

bool msu1_seek_playback(uint64_t source_frames) {
    uint8_t state[MSU1_PLAYBACK_STATE_SIZE];
    msu1_capture_playback(state);
    msu_put64(state+16,source_frames);msu_put64(state+24,0);
    return (state[5]&1) && msu1_restore_playback(state);
}

uint8_t msu1_read(uint16_t reg) {
    if (!msu1_enabled()) return 0;
    uint8_t out = 0;
    switch (reg & 0x7) {
        case 0x0: /* $2000 status */
            RtlApuLock();
            msu_poll_track();
            out = (uint8_t)((g.data_busy   ? MSU1_ST_DATA_BUSY    : 0) |
                            (g.audio_busy  ? MSU1_ST_AUDIO_BUSY   : 0) |
                            (g.repeat      ? MSU1_ST_AUDIO_REPEAT : 0) |
                            (g.playing     ? MSU1_ST_AUDIO_PLAY   : 0) |
                            (g.audio_error ? MSU1_ST_AUDIO_ERROR  : 0) |
                            (MSU1_REVISION & 0x07));
            RtlApuUnlock();
            break;
        case 0x1: /* $2001 data read port (auto-increment via file pos) */
            msu_lock(&s_data_lock);
            msu_open_data();
            if (g.data) {
                int c = fgetc(g.data);
                out = (c == EOF) ? 0 : (uint8_t)c;
            }
            msu_unlock(&s_data_lock);
            break;
        default:  /* $2002-$2007 identification "S-MSU1" */
            out = (uint8_t)kMsuId[(reg & 0x7) - 0x2];
            break;
    }
    return out;
}

void msu1_write(uint16_t reg, uint8_t val) {
    if (!msu1_enabled()) return;
    if ((reg & 0x7) < 0x4) { /* data channel */
        msu_lock(&s_data_lock);
        g.seek[reg & 0x7] = val;       /* $2000-$2002 latch */
        if ((reg & 0x7) == 0x3) {      /* $2003 commits the 32-bit data seek */
            uint32_t off = (uint32_t)g.seek[0] | ((uint32_t)g.seek[1] << 8) |
                           ((uint32_t)g.seek[2] << 16) | ((uint32_t)g.seek[3] << 24);
            msu_open_data();
            if (g.data) msu_seek64(g.data, off, SEEK_SET);
        }
        msu_unlock(&s_data_lock);
        return;
    }
    if ((reg & 0x7) == 0x5) { /* $2005 commits the 16-bit track select + loads it */
        msu_select_track((uint16_t)(g.track_lo | ((uint16_t)val << 8)), 0, g.repeat);
        return;
    }
    RtlApuLock();
    switch (reg & 0x7) {
        case 0x4: /* $2004 track number low byte (latch) */
            g.track_lo = val;
            break;
        case 0x6: /* $2006 volume */
            g.volume = val;
            break;
        case 0x7: /* $2007 control: bit0 play, bit1 repeat */
            g.repeat = (val & 0x2) != 0;
            if (val & 0x1) {
                /* Resume from the current cursor; only a valid track plays. */
                msu_poll_track();
                g.playing = (g.have_track && !g.audio_error);
            } else {
                g.playing = false;  /* pause, cursor retained */
            }
            break;
    }
    RtlApuUnlock();
}

/* ── audio mix (audio thread, APU lock already held) ─────────────────── */

/* True when the ring holds what this call needs: `frames`, or all that is left
 * of a track that stops at its end. After running dry it waits for a little
 * more, so a slow disk gives one gap instead of a stutter. */
static bool msu_frames_ready(int frames) {
    bool ready = true;
    msu_lock(&r.lock);
    if (r.background && !r.cut) {
        uint64_t want = (uint64_t)frames;
        if (g.refilling && want < MSU_CHUNK_FRAMES) want = MSU_CHUNK_FRAMES;
        if (want > MSU_RING_FRAMES - MSU_CHUNK_FRAMES) want = MSU_RING_FRAMES - MSU_CHUNK_FRAMES;
        if (!(g.repeat && r.loop_point < r.frames) && want > r.frames - g.position)
            want = r.frames - g.position;
        ready = r.count >= want;
        if (!ready) msu_wake(&r.work);
    }
    msu_unlock(&r.lock);
    if (ready) g.started = true;
    g.refilling = !ready && g.started;
    return ready;
}

/* Fill `frames` stereo frames from the ring, looping or stopping at the end of
 * the track. Returns the count actually backed by audio; the remainder is
 * zeroed. Never touches the file, except when reads are not in the background. */
static int msu_read_frames(int16_t *dst, int frames) {
    int filled = 0;
    msu_lock(&r.lock);
    while (filled < frames) {
        if (g.position >= r.frames) {
            if (!g.repeat || r.loop_point >= r.frames) {
                g.playing = false;   /* no repeat (or empty loop region): stop */
                break;
            }
            g.position = r.loop_point;
        }
        if (!r.count) {
            if (!r.background && msu_read_inline()) continue;
            if (r.cut) g.playing = false;
            break;
        }
        uint64_t n = (uint64_t)(frames - filled);
        if (n > r.count) n = r.count;
        if (n > MSU_RING_FRAMES - r.head) n = MSU_RING_FRAMES - r.head;
        if (n > r.frames - g.position) n = r.frames - g.position;
        memcpy(dst + (size_t)filled * 2, s_ring + (size_t)r.head * 2, (size_t)n * 4);
        r.head = (r.head + (unsigned)n) % MSU_RING_FRAMES;
        r.count -= (unsigned)n;
        g.position += n;
        filled += (int)n;
    }
    if (r.background && MSU_RING_FRAMES - r.count >= MSU_RING_FRAMES / 4) msu_wake(&r.work);
    msu_unlock(&r.lock);
    if (filled < frames)
        memset(dst + (size_t)filled * 2, 0, (size_t)(frames - filled) * 4);
    return filled;
}

static inline int16_t clamp_s16(int v) {
    return (int16_t)(v < -32768 ? -32768 : (v > 32767 ? 32767 : v));
}

void msu1_mix(int16_t *out, int out_frames) {
    if (!msu1_enabled() || !g.playing || out_frames <= 0)
        return;
    msu_poll_track();
    if (!g.playing || !g.placed) return;   /* still opening: silence, nothing moves */

    /* Continuous-phase resample from the fixed 44.1 kHz track rate onto
     * whatever the host asks for THIS call (out_frames, at s_render_output_rate
     * -- see RtlAudioOutputRate), with the fractional phase carried in a
     * static across calls. Mirrors rtl_render_native's native->device
     * conversion in common_rtl.c exactly (span/need/retire math below is the
     * same shape).
     *
     * Previously this consumed exactly one fixed MSU1_FRAMES_PER_BLK (735 =
     * 44100/60) block per call and stretched it onto out_frames with the
     * phase reset every call -- correct only when the host called once per
     * emulated 60 Hz frame. Hosts that instead pull fixed-size device chunks
     * (Super Mario Kart / Super Mario RPG: ~320 frames, ~100 calls/s) got
     * exactly one 735-frame block's worth of track audio per call regardless
     * of how much output time out_frames actually spanned -- roughly 1.7x
     * too fast, and warped at every chunk boundary. */
    double output_rate = RtlAudioOutputRate();
    if (output_rate < 1.0) output_rate = MSU1_RATE;
    const double ratio = (double)MSU1_RATE / output_rate;

    double span = s_mix_phase + (double)(out_frames - 1) * ratio;
    int need = (int)span + 2;
    if (need < 2) need = 2;

    if (need > s_mix_buf_cap) {
        int16_t *nb = (int16_t *)realloc(s_mix_buf,
                                          (size_t)need * 2 * sizeof(int16_t));
        if (!nb) return;   /* OOM: skip this call, carried state unchanged */
        s_mix_buf = nb;
        s_mix_buf_cap = need;
    }

    int have = s_mix_carry_count < need ? s_mix_carry_count : need;
    if (have > 0)
        memcpy(s_mix_buf, s_mix_carry, (size_t)have * 2 * sizeof(int16_t));
    if (need > have && !msu_frames_ready(need - have))
        return;   /* the disk is behind: silence, and the position stays put */
    if (need > have)
        /* msu_read_frames always fills its full request (zero-padding past
         * EOF when not looping), so s_mix_buf[0..need) is fully populated
         * after this -- it also advances the file cursor / handles looping,
         * which is why it still runs even when volume is 0 below. */
        msu_read_frames(s_mix_buf + (size_t)have * 2, need - have);

    if (g.volume != 0) {
        const int vol = g.volume;  /* 0..255, linear */
        for (int i = 0; i < out_frames; i++) {
            double pos = s_mix_phase + (double)i * ratio;
            int idx = (int)pos;
            double frac = pos - idx;
            int idx1 = idx + 1;
            if (idx  > need - 1) idx  = need - 1;
            if (idx1 > need - 1) idx1 = need - 1;

            for (int ch = 0; ch < 2; ch++) {
                int s0 = s_mix_buf[idx * 2 + ch];
                int s1 = s_mix_buf[idx1 * 2 + ch];
                int s  = (int)(s0 + (s1 - s0) * frac);  /* linear interpolation */
                s = (s * vol) / 255;
                int o = out[i * 2 + ch] + s;
                out[i * 2 + ch] = clamp_s16(o);
            }
        }
    }
    /* else: still advance the cursor above; just don't mix (matches prior
     * behaviour -- the track position moves whether or not it's audible). */

    double consumed_span = s_mix_phase + (double)out_frames * ratio;
    int retire = (int)consumed_span;
    if (retire > need) retire = need;
    int remain = need - retire;
    int carry_cap = (int)(sizeof(s_mix_carry) / (2 * sizeof(int16_t)));
    if (remain > carry_cap) remain = carry_cap;  /* defensive; math above keeps this tiny */
    if (remain > 0)
        memmove(s_mix_carry, s_mix_buf + (size_t)retire * 2,
                (size_t)remain * 2 * sizeof(int16_t));
    s_mix_carry_count = remain;
    s_mix_phase = consumed_span - (double)retire;
    s_mix_consumed += (unsigned)retire;
}
