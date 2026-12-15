#ifndef SNESRECOMP_LUA_BRIDGE_H
#define SNESRECOMP_LUA_BRIDGE_H
#include <stdint.h>
#include <stddef.h>
/* Host actions a script asked for (savestate.*, client.reboot_core, client.exit).
 * A script only records one; the host applies it at its next frame boundary,
 * outside RtlRunFrame, and reports a failure back through status. */
enum {
    LUA_HOST_NONE = 0,
    LUA_HOST_SAVE_SLOT, LUA_HOST_LOAD_SLOT,   /* slot */
    LUA_HOST_SAVE_PATH, LUA_HOST_LOAD_PATH,   /* path */
    LUA_HOST_RESET, LUA_HOST_EXIT
};
#if SNESRECOMP_ENABLE_LUA
typedef int (*LuaBridgeGameCommand)(const char *name, const char *args, char *result, size_t capacity);
void lua_bridge_set_game_command_handler(LuaBridgeGameCommand handler);
/* All calls belong to the host/game thread, outside RtlRunFrame. Port 0 disables.
 * Inputs use the runner layout: B,Y,Select,Start,Up,Down,Left,Right,A,X,L,R.
 * frame_end must be called exactly once for every admitted frame. */
int lua_bridge_init(uint8_t *wram, uint32_t size, uint8_t *rom, uint32_t rom_size, int port);
void lua_bridge_poll(void);
int lua_bridge_paused(void);
uint32_t lua_bridge_frame_start(uint32_t inputs);
void lua_bridge_frame_end(void);
void lua_bridge_shutdown(void);
int lua_bridge_take_host_request(int *slot, char *path, size_t capacity);
void lua_bridge_host_request_failed(const char *message);
#else
static inline int lua_bridge_init(uint8_t *r, uint32_t s, uint8_t *rom, uint32_t rs, int p) { (void)r; (void)s; (void)rom; (void)rs; (void)p; return 0; }
static inline void lua_bridge_poll(void) {}
static inline int lua_bridge_paused(void) { return 0; }
static inline uint32_t lua_bridge_frame_start(uint32_t i) { return i; }
static inline void lua_bridge_frame_end(void) {}
static inline void lua_bridge_shutdown(void) {}
static inline int lua_bridge_take_host_request(int *s, char *p, size_t c) { (void)s; (void)p; (void)c; return 0; }
static inline void lua_bridge_host_request_failed(const char *m) { (void)m; }
#endif
#endif
