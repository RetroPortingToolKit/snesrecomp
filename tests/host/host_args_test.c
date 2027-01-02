/* The engine-owned command line (runner/src/host_args.c), checked in
 * isolation: order independence, absolutized paths, value-less flags as
 * usage errors, and --resume-state, which the in-game launcher's restart
 * depends on. */
#include "host_args.h"
#include "host_paths.h"
#include "snes/tier2_capture.h"

#include <stdio.h>
#include <string.h>
#ifdef _WIN32
#include <direct.h>
#define rmdir _rmdir
#else
#include <unistd.h>
#endif

static int fails;
static void check(int ok, const char *what) {
  if (!ok) {
    fprintf(stderr, "FAIL: %s\n", what);
    fails++;
  }
}

static int is_absolute(const char *p) {
  if (!p) return 0;
  if (p[0] == '/' || p[0] == '\\') return 1;
  return p[0] && p[1] == ':';
}

static int ends_with(const char *s, const char *tail) {
  size_t n = s ? strlen(s) : 0, m = strlen(tail);
  return n >= m && strcmp(s + n - m, tail) == 0;
}

int main(void) {
  SnesrecompHostArgs a;

  {
    char *argv[] = { "game", "--resume-state", "saves/resume.sav", "--no-launcher",
                     "--rom", "game.sfc", "--port-flag", NULL };
    int argc = 7;
    char **av = argv;
    check(snesrecomp_host_args_parse(&argc, &av, &a), "restart command line parses");
    check(a.no_launcher, "--no-launcher");
    check(is_absolute(a.resume_state) && ends_with(a.resume_state, "resume.sav"),
          "--resume-state is absolutized");
    check(is_absolute(a.rom) && ends_with(a.rom, "game.sfc"), "--rom is absolutized");
    check(argc == 2 && strcmp(av[1], "--port-flag") == 0,
          "an unknown flag is left for the port");
  }
  {
    char *argv[] = { "game", "game.sfc", NULL };
    int argc = 2;
    char **av = argv;
    check(snesrecomp_host_args_parse(&argc, &av, &a), "a plain launch parses");
    check(a.resume_state == NULL, "no --resume-state means none");
    check(!a.unpaced, "runs are paced unless --unpaced is given");
  }
  {
    char *argv[] = { "game", "--unpaced", "--exit-at-frame", "300", "game.sfc", NULL };
    int argc = 5;
    char **av = argv;
    check(snesrecomp_host_args_parse(&argc, &av, &a), "an unpaced gate run parses");
    check(a.unpaced && a.exit_at_frame == 300, "--unpaced with --exit-at-frame");
    check(argc == 1, "--unpaced is consumed, not left for the port");
  }
  {
    /* A fixed-content executable's patch. */
    char *argv[] = { "game", "--patch", "hack/the.ips", "--rom", "game.sfc", NULL };
    int argc = 5;
    char **av = argv;
    check(snesrecomp_host_args_parse(&argc, &av, &a), "--patch parses");
    check(is_absolute(a.patch) && ends_with(a.patch, "the.ips"), "--patch is absolutized");
    check(argc == 1, "--patch is consumed");
  }
  {
    char *argv[] = { "game", "game.sfc", NULL };
    int argc = 2;
    char **av = argv;
    check(snesrecomp_host_args_parse(&argc, &av, &a) && a.patch == NULL, "no --patch means none");
  }
  {
    char *argv[] = { "game", "--patch", NULL };
    int argc = 2;
    char **av = argv;
    check(!snesrecomp_host_args_parse(&argc, &av, &a), "--patch without a path is a usage error");
  }
  {
    char *argv[] = { "game", "--resume-state", NULL };
    int argc = 2;
    char **av = argv;
    check(!snesrecomp_host_args_parse(&argc, &av, &a),
          "--resume-state without a path is a usage error");
  }
  {
    char *argv[] = { "game", "--launcher", "--no-launcher", NULL };
    int argc = 3;
    char **av = argv;
    check(!snesrecomp_host_args_parse(&argc, &av, &a),
          "--launcher with --no-launcher is a usage error");
  }
  {
    char *argv[] = { "game", "--expose-coverage-mod", NULL };
    int argc = 2;
    char **av = argv;
    check(snesrecomp_host_args_parse(&argc, &av, &a), "coverage exposure parses");
    check(a.expose_coverage_mod && tier2_capture_exposed(), "coverage mod is exposed");
    check(a.coverage_capture == -1 && !tier2_capture_enabled(),
          "exposing coverage does not enable capture");
  }
  {
    char *argv[] = { "game", "--coverage-capture=on", NULL };
    int argc = 2;
    char **av = argv;
    check(snesrecomp_host_args_parse(&argc, &av, &a), "capture on parses");
    check(a.coverage_capture == 1 && tier2_capture_enabled(), "capture on reaches runtime");
    check(strcmp(tier2_capture_setting_source(), "launch") == 0, "launch override attribution");
  }
  {
    char *argv[] = { "game", "--coverage-capture=off", NULL };
    int argc = 2;
    char **av = argv;
    check(snesrecomp_host_args_parse(&argc, &av, &a), "capture off parses");
    check(a.coverage_capture == 0 && !tier2_capture_enabled(), "capture off reaches runtime");
  }
  {
    char *argv[] = { "game", "--coverage-capture=maybe", NULL };
    int argc = 2;
    char **av = argv;
    check(!snesrecomp_host_args_parse(&argc, &av, &a), "invalid capture value is rejected");
    check(!tier2_capture_enabled(), "invalid capture value preserves runtime state");
  }
  {
    char *argv[] = { "game", "--inspect", "moment", "--rom", "game.sfc", NULL };
    int argc = 5;
    char **av = argv;
    check(snesrecomp_host_args_parse(&argc, &av, &a), "--inspect parses");
    check(a.inspect_dir && strstr(a.inspect_dir, "moment") && argc == 1, "--inspect keeps its folder");
    char *without[] = { "game", "--rom", "game.sfc", NULL };
    argc = 3;
    av = without;
    check(snesrecomp_host_args_parse(&argc, &av, &a) && !a.inspect_dir, "inspecting is off unless asked for");
  }
  /* --data-dir, as an external launcher passes it. The folder is made under
   * the current directory and removed again. */
  {
    char *argv[] = { "game", "--data-dir", "host_args_data", "--rom", "game.sfc", NULL };
    int argc = 5;
    char **av = argv;
    check(snesrecomp_host_args_apply_data_dir(argc, argv),
          "the early --data-dir pass accepts a folder it can create");
    check(snesrecomp_host_args_parse(&argc, &av, &a), "--data-dir parses");
    check(is_absolute(a.data_dir) &&
          (ends_with(a.data_dir, "host_args_data/") || ends_with(a.data_dir, "host_args_data\\")),
          "--data-dir is absolute, with a trailing separator");
    check(snesrecomp_data_dir() && a.data_dir && strcmp(snesrecomp_data_dir(), a.data_dir) == 0,
          "--data-dir is applied to the path helpers by the parser");
    check(argc == 1, "--data-dir and its folder are consumed");
    remove("host_args_data/.snesrecomp_write_probe");
    rmdir("host_args_data");
    snesrecomp_set_data_dir(NULL);
  }
  {
    char *argv[] = { "game", "game.sfc", NULL };
    int argc = 2;
    char **av = argv;
    check(snesrecomp_host_args_parse(&argc, &av, &a) && a.data_dir == NULL &&
          snesrecomp_data_dir() == NULL,
          "no --data-dir leaves files beside the executable");
  }
  {
    char *argv[] = { "game", "--data-dir", NULL };
    int argc = 2;
    char **av = argv;
    check(snesrecomp_host_args_apply_data_dir(argc, argv),
          "the early pass leaves a missing folder to the parser");
    check(!snesrecomp_host_args_parse(&argc, &av, &a),
          "--data-dir without a folder is a usage error");
  }
  {
    /* A folder under a regular file cannot be created: the run must fail,
     * never fall back to writing beside the executable. */
    FILE *f = fopen("host_args_blocker", "wb");
    if (f) fclose(f);
    char *argv[] = { "game", "--data-dir", "host_args_blocker/sub", NULL };
    int argc = 3;
    char **av = argv;
    check(!snesrecomp_host_args_apply_data_dir(argc, argv),
          "the early pass refuses a folder it cannot create");
    check(!snesrecomp_host_args_parse(&argc, &av, &a),
          "the parser refuses a folder it cannot create");
    check(snesrecomp_data_dir() == NULL, "a refused --data-dir changes nothing");
    remove("host_args_blocker");
  }

  if (fails) return 1;
  printf("ok: host_args\n");
  return 0;
}
