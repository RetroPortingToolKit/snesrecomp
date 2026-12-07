#include "post_mortem.h"

/* Native mobile frontends surface crashes through the operating system.
 * Keep the per-game registration symbol available without compiling the
 * desktop report writer or installing desktop signal/exit handlers. */
void recomp_post_mortem_set_game_section(RecompPostMortemGameSectionFn fn) {
  (void)fn;
}
