/* A save state that cannot be written (disk full) leaves the slot's old one. */
#include <stdio.h>
#include <stdlib.h>

static size_t room = (size_t)-1;   /* bytes the disk still takes */
static size_t limited_fwrite(const void *data, size_t size, size_t count, FILE *f) {
  size_t n = size * count;
  if (n > room) n = room;
  room -= n;
  return fwrite(data, 1, n, f) / (size ? size : 1);
}
#define fwrite limited_fwrite
#include "../external/shared-cores/recomp-persistence-core/src/atomic_file.c"
#include "../runner/src/common_rtl.c"
#undef fwrite

const RtlGameInfo *g_rtl_game_info;
Snes *g_snes;
static uint8 machine[600000];
void snes_saveload(Snes *snes, SaveLoadInfo *sli) { (void)snes; sli->func(sli, machine, sizeof machine); }
void snes_saveload_set_version(uint32_t version) { (void)version; }
void RtlApuLock(void) {}
void RtlApuUnlock(void) {}
bool msu1_enabled(void) { return false; }
void msu1_save_state(uint8_t out[MSU1_STATE_SIZE]) { memset(out, 0, MSU1_STATE_SIZE); }

#define CHECK(ok) do { if (!(ok)) { \
  fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #ok); exit(1); } } while (0)

static const char kSlot[] = "state_file_replace_test.sav";
/* The size of the slot's file; `whole` says whether it is all of machine `fill`. */
static long slot_file(int fill, bool *whole) {
  static uint8 bytes[700000];
  FILE *f = fopen(kSlot, "rb");
  const size_t n = f ? fread(bytes, 1, sizeof bytes, f) : 0;
  if (f) fclose(f);
  *whole = n >= 8 + sizeof machine;
  for (size_t i = 8; *whole && i < 8 + sizeof machine; ++i) *whole = bytes[i] == fill;
  return (long)n;
}

int main(void) {
  static const RtlGameInfo game = {.title = "t"};
  static Snes snes;
  static Cpu cpu;
  snes.cpu = &cpu;
  g_snes = &snes;
  g_rtl_game_info = &game;
  remove(kSlot);
  bool whole;
  memset(machine, 1, sizeof machine);
  CHECK(RtlSaveSnapshot(kSlot));
  const long size = slot_file(1, &whole);
  CHECK(whole);

  memset(machine, 2, sizeof machine);
  room = 100000;                    /* the disk fills up in the middle */
  CHECK(!RtlSaveSnapshot(kSlot));
  room = (size_t)-1;
  const long left = slot_file(1, &whole);
  if (!whole || left != size) {
    fprintf(stderr, "the save failed and the slot's old state is gone: "
                    "expected its %ld bytes, found a broken file of %ld\n", size, left);
    return 1;
  }

  CHECK(RtlSaveSnapshot(kSlot));   /* room again: the new one replaces it */
  CHECK(slot_file(2, &whole) == size && whole);
  remove(kSlot);
  puts("state_file_replace_test: ok");
  return 0;
}
