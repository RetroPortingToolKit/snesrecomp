/* The bsnes H/V IRQ rules (#365/#382) are an explicit opt-in
 * (snes_irq_hw_timing, snes.h). Tests of those rules turn them on before the
 * first beam call: the environment is read once. */
#ifndef SNESRECOMP_TEST_IRQ_HW_RULES_H
#define SNESRECOMP_TEST_IRQ_HW_RULES_H
#include <stdlib.h>

static void test_enable_irq_hw_rules(int on) {
#ifdef _WIN32
  _putenv_s("SNESRECOMP_IRQ_HW_RULES", on ? "1" : "0");
#else
  setenv("SNESRECOMP_IRQ_HW_RULES", on ? "1" : "0", 1);
#endif
}
#endif
