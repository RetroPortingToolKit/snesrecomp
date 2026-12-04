/* Bootstrap for existing ROM fixtures using the real common RTL/desktop host.
 * No window, audio device, launcher bypass in a shipping game, or host stubs. */
#include "spc_player.h"
#include "host_report.h"
extern SpcPlayer *g_spc_player;
static void initialize(SpcPlayer *p) {(void)p;}
static void upload(SpcPlayer *p,const uint8_t *bytes) {(void)p;(void)bytes;}
void snesrecomp_fixture_initialize(const char *name) {
  static SpcPlayer player={.initialize=initialize,.upload=upload};
  g_spc_player=&player;
  host_report_init(name,"source fixture");
}
