/* Where the run report (runner/src/desktop/post_mortem.c) of a refused start
 * lands: main() dumps one from the current folder, as the host's atexit
 * handler does before the settings folder was entered. The report's sources
 * are empty stand-ins. Built and run by tests/v2/test_data_dir.py. */
#include <stdio.h>
#include "cpu_state.h"
#include "desktop/post_mortem.h"

uint8_t g_ram[0x20000];
CpuState g_cpu;
int snes_frame_counter;
uint64_t g_main_cpu_cycles_estimate;
const char *g_recomp_stack[1];
int g_recomp_stack_top;
const char *g_last_recomp_func;

int host_report_has_fatal(void) { return 0; }
void host_report_dump_json(FILE *f) { (void)f; }
const char *host_report_write_minidump(void *info) { (void)info; return NULL; }
const char *host_report_preserve_crash_copy(const char *path) { (void)path; return NULL; }
void InterpExecutionShareDumpJson(FILE *f) { (void)f; }
void ppudma_dump_json(FILE *f) { (void)f; }
void RecompStackBalDumpJson(FILE *f) { (void)f; }
void CpuUnresolvedAbandonDumpJson(FILE *f) { (void)f; }
void CpuDispatchLogDumpJson(FILE *f) { (void)f; }

int main(void) {
    recomp_post_mortem_dump("atexit", NULL);
    return 0;
}
