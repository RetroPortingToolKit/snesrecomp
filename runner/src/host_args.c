/* See host_args.h for why the engine, not each port, owns these flags. */
#include "host_args.h"

#include "host_paths.h"
#include "snes/tier2_capture.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char *absolutize(const char *path, char *buf, size_t size) {
  /* Every path argument is resolved BEFORE the host anchors its cwd to the
   * executable's directory. Without this a relative --script or --framedump
   * meant one directory on an engine-hosted port and another on Zelda or SMW,
   * because only those two absolutized. */
  if (!path) return NULL;
  return snesrecomp_abspath(path, buf, size) ? buf : path;
}

void snesrecomp_host_args_usage(const char *program, const char *extra) {
  fprintf(stderr, "usage: %s [options] [<rom>]\n\n",
          program && program[0] ? program : "<game>");
  fprintf(stderr,
          "  <rom>                 ROM to run. Optional: the launcher or a\n"
          "                        cached rom.cfg supplies one otherwise.\n"
          "  --rom <path>          the same thing under a flag, for callers\n"
          "                        that build a command line programmatically.\n"
          "  --patch <path>        for an executable built for fixed content\n"
          "                        (a ROM hack): the player's patch file. Like\n"
          "                        the ROM it is remembered once the game has\n"
          "                        started.\n"
          "  --no-launcher         boot straight into the game.\n"
          "  --launcher            force the launcher even with a ROM given.\n"
          "  --config <path>       use this config.ini instead of anchoring to\n"
          "                        the executable's directory.\n"
          "  --data-dir <dir>      keep config, keybinds, rom.cfg, saves, mod\n"
          "                        state and logs here, not beside the\n"
          "                        executable (created if missing). Shipped\n"
          "                        files are still read beside it. For\n"
          "                        launchers that replace the install on update.\n"
          "  --expose-coverage-mod show the optional Coverage Capture mod.\n"
          "  --coverage-capture=on|off override capture for this run.\n"
          "  --paused              start paused.\n"
          "  --script <path>       run an input script.\n"
          "  --framedump <dir>     write frames to this directory.\n"
          "  --inspect <dir>       for the program that starts the game: hold it,\n"
          "                        say what is at a point of the picture and try\n"
          "                        a look, over standard input and output only\n"
          "                        (docs/INSPECT.md).\n"
          "  --capture-out <dir>   headless: write presented frames (PNG) here.\n"
          "  --capture-size WxH    drawable size a window would have (default native).\n"
          "  --capture-from/--capture-to N, --capture-every K   frame range.\n"
          "  --capture-wav <file>  headless: mixed audio (16-bit stereo).\n"
          "  --input-script <file> frame-indexed input: '<frame> [P:]BUTTONS'.\n"
          "  --exit-at-frame N     stop after N simulated frames.\n"
          "  --unpaced             run as fast as the host allows: no real-time\n"
          "                        pacing. For tests; same results.\n"
          "  --load-state <path>   load this save state before the first frame (kept).\n"
          "  --resume-state <path> load this save state before the first frame,\n"
          "                        then delete it (the in-game launcher's restart).\n"
          "  --help, -h            this message.\n");
  if (extra && extra[0]) fprintf(stderr, "%s", extra);
}

static int apply_data_dir(const char *dir) {
  if (snesrecomp_set_data_dir(dir)) return 1;
  fprintf(stderr, "--data-dir: cannot create or write to '%s'\n", dir);
  return 0;
}

int snesrecomp_host_args_apply_data_dir(int argc, char **argv) {
  for (int i = 1; i < argc; ++i) {
    if (!argv[i] || strcmp(argv[i], "--data-dir") != 0) continue;
    if (i + 1 >= argc || !argv[i + 1]) return 1;  /* the parser reports it */
    return apply_data_dir(argv[i + 1]);
  }
  return 1;
}

int snesrecomp_host_args_reject_unknown(int argc, char **argv,
                                        const char *program,
                                        const char *extra_usage) {
  for (int i = 1; i < argc; ++i) {
    if (!argv[i] || argv[i][0] != '-' || !argv[i][1]) continue;
    fprintf(stderr, "unknown option: %s\n\n", argv[i]);
    snesrecomp_host_args_usage(program ? program : argv[0], extra_usage);
    return 0;
  }
  return 1;
}

int snesrecomp_host_args_parse(int *argc_io, char ***argv_io,
                               SnesrecompHostArgs *out) {
  if (!argc_io || !argv_io || !out) return 0;
  memset(out, 0, sizeof(*out));
  out->capture_from = out->capture_to = out->exit_at_frame = -1;
  out->capture_every = 1;
  out->coverage_capture = -1;

  int argc = *argc_io;
  char **argv = *argv_io;
  const char *program = (argc > 0 && argv[0]) ? argv[0] : "<game>";

  const char *rom_flag = NULL;   /* --rom */
  const char *patch_raw = NULL;  /* --patch */
  const char *rom_pos = NULL;    /* first bare positional */
  const char *config_raw = NULL;
  const char *script_raw = NULL;
  const char *framedump_raw = NULL, *inspect_raw = NULL, *load_raw = NULL;
  const char *capture_out_raw = NULL, *capture_wav_raw = NULL, *input_script_raw = NULL;
  const char *resume_raw = NULL;
  const char *data_dir_raw = NULL;

  /* Single order-independent pass. argv[0] is kept; everything this function
   * does not claim is compacted back into argv in its original order. */
  int w = 1;
  for (int i = 1; i < argc; ++i) {
    char *a = argv[i];
    if (!a) continue;

    if (strcmp(a, "--help") == 0 || strcmp(a, "-h") == 0) {
      out->help = 1;
      continue;
    }
    if (strcmp(a, "--no-launcher") == 0) { out->no_launcher = 1; continue; }
    if (strcmp(a, "--launcher") == 0) { out->force_launcher = 1; continue; }
    if (strcmp(a, "--paused") == 0) { out->start_paused = 1; continue; }
    if (strcmp(a, "--unpaced") == 0) { out->unpaced = 1; continue; }

    if (!strcmp(a, "--expose-coverage-mod")) {
      out->expose_coverage_mod = 1; continue;
    }
    if (!strncmp(a, "--coverage-capture=", 19)) {
      const char *value = a + 19;
      if (!strcmp(value, "on")) out->coverage_capture = 1;
      else if (!strcmp(value, "off")) out->coverage_capture = 0;
      else { fprintf(stderr, "--coverage-capture requires on or off\n"); return 0; }
      continue;
    }

    /* Headless capture contract (desktop/headless_capture.h). */
    if (!strcmp(a, "--capture-out") || !strcmp(a, "--capture-wav") ||
        !strcmp(a, "--input-script") || !strcmp(a, "--capture-size") ||
        !strcmp(a, "--capture-from") || !strcmp(a, "--capture-to") ||
        !strcmp(a, "--capture-every") || !strcmp(a, "--exit-at-frame")) {
      if (i + 1 >= argc || !argv[i + 1]) {
        fprintf(stderr, "%s requires a value\n\n", a);
        snesrecomp_host_args_usage(program, NULL);
        return 0;
      }
      const char *v = argv[++i];
      if (!strcmp(a, "--capture-out")) capture_out_raw = v;
      else if (!strcmp(a, "--capture-wav")) capture_wav_raw = v;
      else if (!strcmp(a, "--input-script")) input_script_raw = v;
      else if (!strcmp(a, "--capture-size")) {
        int cw = 0, ch = 0;
        if (sscanf(v, "%dx%d", &cw, &ch) != 2 || cw < 16 || ch < 16 ||
            cw > 16384 || ch > 16384) {
          fprintf(stderr, "--capture-size expects WxH, got '%s'\n", v);
          return 0;
        }
        out->capture_width = cw; out->capture_height = ch;
      }
      else if (!strcmp(a, "--capture-from")) out->capture_from = atol(v);
      else if (!strcmp(a, "--capture-to")) out->capture_to = atol(v);
      else if (!strcmp(a, "--capture-every")) {
        out->capture_every = atoi(v);
        if (out->capture_every < 1) out->capture_every = 1;
      }
      else out->exit_at_frame = atol(v);
      continue;
    }

    /* Flags taking a value. A missing value is a usage error rather than a
     * silently dropped flag, which is how `--script` with nothing after it
     * used to behave. */
    if (strcmp(a, "--rom") == 0 || strcmp(a, "--config") == 0 || strcmp(a, "--patch") == 0 ||
        strcmp(a, "--script") == 0 || strcmp(a, "--framedump") == 0 ||
        strcmp(a, "--inspect") == 0 ||
        strcmp(a, "--resume-state") == 0 || strcmp(a, "--load-state") == 0 ||
        strcmp(a, "--data-dir") == 0) {
      if (i + 1 >= argc || !argv[i + 1]) {
        fprintf(stderr, "%s requires a path\n\n", a);
        snesrecomp_host_args_usage(program, NULL);
        return 0;
      }
      const char *v = argv[++i];
      if (strcmp(a, "--rom") == 0) rom_flag = v;
      else if (strcmp(a, "--patch") == 0) patch_raw = v;
      else if (strcmp(a, "--config") == 0) config_raw = v;
      else if (strcmp(a, "--data-dir") == 0) data_dir_raw = v;
      else if (strcmp(a, "--script") == 0) script_raw = v;
      else if (strcmp(a, "--resume-state") == 0) resume_raw = v;
      else if (strcmp(a, "--load-state") == 0) load_raw = v;
      else if (strcmp(a, "--inspect") == 0) inspect_raw = v;
      else framedump_raw = v;
      continue;
    }

    /* First bare word is the ROM; later ones stay for the port. */
    if (a[0] != '-' && a[0] != '\0' && !rom_pos) { rom_pos = a; continue; }

    argv[w++] = a;
  }
  argv[w] = NULL;
  *argc_io = w;
  *argv_io = argv;

  if (out->help) return 1;  /* the port prints usage and exits */

  if (out->force_launcher && out->no_launcher) {
    fprintf(stderr, "--launcher and --no-launcher are mutually exclusive\n\n");
    snesrecomp_host_args_usage(program, NULL);
    return 0;
  }

  /* An explicit flag beats a positional. Warn rather than fail: harnesses do
   * pass both, and refusing to start is worse than picking the explicit one. */
  const char *rom_raw = rom_flag ? rom_flag : rom_pos;
  if (rom_flag && rom_pos && strcmp(rom_flag, rom_pos) != 0)
    fprintf(stderr, "note: --rom %s overrides the positional ROM %s\n",
            rom_flag, rom_pos);

  out->rom = absolutize(rom_raw, out->rom_buf, sizeof(out->rom_buf));
  out->patch = absolutize(patch_raw, out->patch_buf, sizeof(out->patch_buf));
  out->config_file = absolutize(config_raw, out->config_buf,
                                sizeof(out->config_buf));
  out->script_file = absolutize(script_raw, out->script_buf,
                                sizeof(out->script_buf));
  out->framedump_dir = absolutize(framedump_raw, out->framedump_buf,
                                  sizeof(out->framedump_buf));
  out->inspect_dir = absolutize(inspect_raw, out->inspect_buf,
                                sizeof(out->inspect_buf));
  out->load_state = absolutize(load_raw, out->load_state_buf,
                               sizeof(out->load_state_buf));
  out->resume_state = absolutize(resume_raw, out->resume_buf,
                                 sizeof(out->resume_buf));
  out->capture_out = absolutize(capture_out_raw, out->capture_out_buf,
                                sizeof(out->capture_out_buf));
  out->capture_wav = absolutize(capture_wav_raw, out->capture_wav_buf,
                                sizeof(out->capture_wav_buf));
  out->input_script = absolutize(input_script_raw, out->input_script_buf,
                                 sizeof(out->input_script_buf));
  /* Applied here, not left to each port: every path helper (rom.cfg, logs,
   * the cwd anchor) must agree on the folder from the start. A folder that
   * cannot be created is an error, never a quiet fall back to the install. */
  if (data_dir_raw) {
    if (!apply_data_dir(data_dir_raw)) return 0;
    snprintf(out->data_dir_buf, sizeof(out->data_dir_buf), "%s",
             snesrecomp_data_dir());
    out->data_dir = out->data_dir_buf;
  }
  tier2_capture_configure(out->expose_coverage_mod, -1, out->coverage_capture);
  return 1;
}
