/* ROM-free host for exercising the real bridge over TCP. */
#include "lua_bridge.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <windows.h>
#else
#include <time.h>
#endif
static uint8_t ram[0x20000], rom[64];
#if SNESRECOMP_ENABLE_LUA
#include "program_module.h"
/* This ROM-free host registers no compiled program. Any selection hash would
 * be unexpected; the source-selection fixtures exercise that path directly. */
void sha256_compute(const uint8_t *data, size_t size, uint8_t out[32]) { (void)data;(void)size;(void)out;abort(); }
int g_recomp_stack_top;
int cpu_entry_frame(int slot,uint16_t *s,uint8_t *hrv,int *tail) { (void)slot;(void)s;(void)hrv;(void)tail;return 0; }
const SnesProgramModule *snes_program_module_find(const char *id) { (void)id; return NULL; }
void cpu_select_program(const DispatchEntry *p, unsigned n, const RamRoutineGuard *g, unsigned gn) { (void)p;(void)n;(void)g;(void)gn; }
void cpu_select_program_resumes(const AotResumeEntry *p, unsigned n) { (void)p;(void)n; }
static unsigned resets;
static char last_host_request[64] = "none";
static int command(const char *name, const char *args, char *out, size_t size) {
    if (!strcmp(name, "__reset")) { ++resets; return 1; }
    if (!strcmp(name, "test.echo")) { snprintf(out, size, "%s", args); return 1; }
    if (!strcmp(name, "test.resets")) { snprintf(out, size, "%u", resets); return 1; }
    if (!strcmp(name, "test.hostreq")) { snprintf(out, size, "%s", last_host_request); return 1; }
    snprintf(out, size, "unknown test command"); return 0;
}
#endif
int main(int argc, char **argv) {
    int port = argc > 1 ? atoi(argv[1]) : 0;
    if (lua_bridge_init(ram, sizeof(ram), rom, sizeof(rom), port)) return 1;
    if (!port) { lua_bridge_shutdown(); return 0; }
#if SNESRECOMP_ENABLE_LUA
    lua_bridge_set_game_command_handler(command);
#else
    return 0;
#endif
    for (;;) {
        lua_bridge_poll();
#if SNESRECOMP_ENABLE_LUA
        {   /* Host actions are only recorded here; EXIT ends the host. */
            int slot = -1; char path[256] = "";
            int kind = lua_bridge_take_host_request(&slot, path, sizeof(path));
            if (kind == LUA_HOST_EXIT) { lua_bridge_shutdown(); return 0; }
            if (kind != LUA_HOST_NONE)
                snprintf(last_host_request, sizeof(last_host_request), "%d:%d:%s", kind, slot, path);
            if (kind == LUA_HOST_LOAD_PATH && !strcmp(path, "missing"))
                lua_bridge_host_request_failed("savestate.load could not load the file");
        }
#endif
        if (!lua_bridge_paused()) {
            uint32_t inputs = lua_bridge_frame_start(0);
            for (unsigned i = 0; i < 4; ++i) ram[0x100+i] = (uint8_t)(inputs >> (8*i));
            lua_bridge_frame_end();
        }
#ifdef _WIN32
        Sleep(1);
#else
        struct timespec delay = {0, 1000000}; nanosleep(&delay, NULL);
#endif
    }
}
