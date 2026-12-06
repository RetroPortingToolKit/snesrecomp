/* MSU-1 auto-detection beside the ROM, and the whole-chip save-state image. */
#include "snes/msu1.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void RtlApuLock(void) {}
void RtlApuUnlock(void) {}
double RtlAudioOutputRate(void) { return 44100.0; }

static void set_env(const char *value) {
#ifdef _WIN32
    _putenv_s("SNESRECOMP_MSU1", value ? value : "");
#else
    if (value) setenv("SNESRECOMP_MSU1", value, 1); else unsetenv("SNESRECOMP_MSU1");
#endif
}
static void write_file(const char *path, const void *bytes, size_t n) {
    FILE *f = fopen(path, "wb"); assert(f);
    assert(fwrite(bytes, 1, n, f) == n);
    assert(!fclose(f));
}
/* Left channel carries the frame index so a position is identifiable. */
static void ramp_pack(const char *path, unsigned frames) {
    FILE *f = fopen(path, "wb"); assert(f);
    const uint8_t header[8] = {'M','S','U','1',2,0,0,0};   /* loop at frame 2 */
    assert(fwrite(header, 1, 8, f) == 8);
    for (unsigned i = 0; i < frames; ++i) {
        int16_t pair[2] = {(int16_t)(i + 1), (int16_t)-(int)(i + 1)};
        assert(fwrite(pair, sizeof(pair), 1, f) == 1);
    }
    assert(!fclose(f));
}
static void select_track(unsigned n, unsigned control) {
    msu1_write(0x2004, n & 255); msu1_write(0x2005, n >> 8);
    msu1_write(0x2007, control);
}
static void seek_data(uint32_t pos) {
    for (unsigned i = 0; i < 4; ++i) msu1_write(0x2000 + i, (uint8_t)(pos >> (8 * i)));
}
static int16_t next_left(void) {
    int16_t out[2] = {0, 0};
    msu1_mix(out, 1);
    return out[0];
}

static void test_auto_detect(void) {
    write_file("msu-auto-game.sfc", "rom", 3);
    remove("msu-auto-game.msu");

    /* No .msu, nothing asked for: stays off, registers are open bus. */
    set_env(NULL); msu1_init(); msu1_set_rom_path("msu-auto-game.sfc");
    assert(!msu1_enabled() && msu1_read(0x2002) == 0);

    /* A .msu beside the ROM turns it on with that base and serves its data. */
    write_file("msu-auto-game.msu", "S-MSU1 data", 11);
    msu1_init(); assert(!msu1_enabled());
    msu1_set_rom_path("msu-auto-game.sfc");
    assert(msu1_enabled() && msu1_read(0x2002) == 'S');
    seek_data(2); assert(msu1_read(0x2001) == 'M');

    /* A ROM path with no extension works too. */
    msu1_init(); msu1_set_rom_path("./msu-auto-game");
    assert(msu1_enabled());

    /* SNESRECOMP_MSU1=1 alone also derives the base from the ROM. */
    set_env("1"); msu1_init(); assert(!msu1_enabled());
    msu1_set_rom_path("msu-auto-game.sfc"); assert(msu1_enabled());
    remove("msu-auto-game.msu");
    msu1_init(); msu1_set_rom_path("msu-auto-game.sfc");
    assert(msu1_enabled());   /* explicitly asked for: no .msu needed */

    /* Explicit opt-out wins over a present .msu. */
    write_file("msu-auto-game.msu", "S-MSU1 data", 11);
    const char *off[] = {"0", "off", "false", "none", "NO"};
    for (unsigned i = 0; i < sizeof(off) / sizeof(off[0]); ++i) {
        set_env(off[i]); msu1_init(); msu1_set_rom_path("msu-auto-game.sfc");
        assert(!msu1_enabled() && msu1_read(0x2002) == 0);
    }

    /* A selected pack (explicit base) takes precedence over the ROM's own. */
    write_file("msu-auto-pack.msu", "PACK", 4);
    set_env("msu-auto-pack"); msu1_init(); assert(msu1_enabled());
    msu1_set_rom_path("msu-auto-game.sfc");
    assert(msu1_read(0x2001) == 'P');
    set_env("msu-auto-pack.msu"); msu1_init();
    msu1_set_rom_path("msu-auto-game.sfc");
    assert(msu1_enabled() && msu1_read(0x2001) == 'P');

    remove("msu-auto-game.sfc"); remove("msu-auto-game.msu"); remove("msu-auto-pack.msu");
    set_env(NULL);
}

static void test_state(void) {
    ramp_pack("msu-state-7.pcm", 400);
    ramp_pack("msu-state-9.pcm", 400);
    write_file("msu-state.msu", "0123456789ABCDEF", 16);
    set_env("msu-state"); msu1_init(); assert(msu1_enabled());

    /* Play track 7 with repeat, a volume, and a data pointer mid-file. */
    seek_data(5);
    assert(msu1_read(0x2001) == '5' && msu1_read(0x2001) == '6');
    msu1_write(0x2006, 255);
    select_track(7, 3);
    for (int i = 0; i < 10; ++i) assert(next_left() == i + 1);
    uint8_t image[MSU1_STATE_SIZE];
    msu1_save_state(image);
    assert(msu1_state_valid(image, sizeof image));
    const uint8_t status = msu1_read(0x2000);
    assert((status & 0x30) == 0x30);   /* playing + repeat */

    /* Wander off: other track, other data position, paused, quiet. */
    select_track(9, 0); msu1_write(0x2006, 0); seek_data(12);
    assert(!(msu1_read(0x2000) & 0x10));
    assert(msu1_read(0x2001) == 'C');

    /* Loading restores track, position, flags, volume and data pointer. */
    assert(msu1_load_state(image, sizeof image));
    assert(msu1_read(0x2000) == status);
    assert(msu1_read(0x2001) == '7' && msu1_read(0x2001) == '8');
    for (int i = 10; i < 14; ++i) assert(next_left() == i + 1);

    /* The track resumes at the same sample and then loops (loop point 2). */
    msu1_save_state(image);
    for (int i = 14; i < 400; ++i) assert(next_left() == i + 1);
    assert(next_left() == 3);

    /* Missing track file: the error status shows, nothing plays. Switch tracks
     * first so the chip lets go of track 7: Windows cannot remove an open file. */
    select_track(9, 0);
    assert(remove("msu-state-7.pcm") == 0);
    assert(msu1_load_state(image, sizeof image));
    assert((msu1_read(0x2000) & 0x38) == 0x28);   /* error + repeat, not playing */
    assert(next_left() == 0);
    assert(msu1_read(0x2001) == '9');   /* data pointer still restored */

    /* Corrupt or truncated images are refused without touching the chip. */
    uint8_t bad[MSU1_STATE_SIZE]; memcpy(bad, image, sizeof bad);
    bad[4] = 2; assert(!msu1_state_valid(bad, sizeof bad));
    assert(!msu1_state_valid(image, sizeof image - 1));
    memcpy(bad, image, sizeof bad); bad[33] = 9; assert(!msu1_state_valid(bad, sizeof bad));

    /* No chunk (an older state): playback stops, registers stay readable. */
    ramp_pack("msu-state-7.pcm", 400);
    select_track(7, 3); assert(msu1_read(0x2000) & 0x10);
    msu1_state_absent();
    assert(!(msu1_read(0x2000) & 0x18)); assert(next_left() == 0);

    /* A disabled chip neither saves nor loads. */
    set_env(NULL); msu1_init(); assert(!msu1_enabled());
    assert(!msu1_load_state(image, sizeof image));

    remove("msu-state-7.pcm"); remove("msu-state-9.pcm"); remove("msu-state.msu");
}

int main(void) {
    test_auto_detect();
    test_state();
    puts("MSU-1 auto-detect and save-state image passed");
    return 0;
}
