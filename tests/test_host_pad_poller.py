"""The controller poller's snapshot hand-off and the host's warm-up switches.

runner/src/desktop/pad_poller.h is the only state the controller polling
thread shares with the emulation thread; shader_warmup.h decides whether the
presenter builds GPU programs up front. Both are plain C with no SDL or GL, so
they are tested here without a GPU or a controller.
"""
import os
import pathlib
import shutil
import subprocess

import pytest

ROOT = pathlib.Path(__file__).resolve().parents[1]
DESKTOP = ROOT / 'runner/src/desktop'


def _compiler():
    cc = os.environ.get('CC') or shutil.which('cc') or shutil.which('gcc') or shutil.which('clang')
    if not cc:
        pytest.skip('C compiler required')
    return cc


def _run(tmp_path, source, env=None, threads=False):
    cfile = tmp_path / 't.c'
    cfile.write_text(source, encoding='utf-8')
    exe = tmp_path / ('t.exe' if os.name == 'nt' else 't')
    cmd = [_compiler(), '-std=c11', '-O2', '-I', str(DESKTOP), str(cfile), '-o', str(exe)]
    if threads:
        cmd.append('-pthread')
    build = subprocess.run(cmd, capture_output=True, text=True)
    assert build.returncode == 0, build.stdout + build.stderr
    run_env = dict(os.environ)
    for key in ('SNESRECOMP_SHADER_WARMUP', 'SNESRECOMP_SHADER_CACHE_BUST'):
        run_env.pop(key, None)
    run_env.update(env or {})
    run = subprocess.run([str(exe)], capture_output=True, text=True, env=run_env, timeout=120)
    assert run.returncode == 0, run.stdout + run.stderr
    return run.stdout


def test_exchange_hands_over_the_newest_complete_snapshot(tmp_path):
    _run(tmp_path, r'''
#include <assert.h>
#include "pad_poller.h"
static SnesPadPollExchange x;
static void put(int32_t id, uint32_t buttons) {
  SnesPadPollSnapshot *s = SnesPadPollExchange_Back(&x);
  s->count = 1; s->device[0].id = id; s->device[0].gamepad = 1;
  s->device[0].buttons = buttons; s->device[0].axes[0] = (int16_t)buttons;
  SnesPadPollExchange_Publish(&x);
}
int main(void) {
  SnesPadPollExchange_Init(&x);
  /* Nothing published: an empty snapshot, every seat neutral. */
  const SnesPadPollSnapshot *s = SnesPadPollExchange_Latest(&x);
  assert(s->serial == 0 && s->count == 0 && !SnesPadPollSnapshot_Find(s, 7));
  put(7, 1);
  s = SnesPadPollExchange_Latest(&x);
  assert(s->serial == 1 && SnesPadPollSnapshot_Find(s, 7)->buttons == 1);
  /* No new publish: the reader keeps what it has (a latch is stable). */
  assert(SnesPadPollExchange_Latest(&x) == s && s->serial == 1);
  /* Several publishes between reads: only the newest is seen. */
  put(7, 2); put(7, 3); put(7, 4);
  s = SnesPadPollExchange_Latest(&x);
  assert(s->serial == 4 && SnesPadPollSnapshot_Find(s, 7)->buttons == 4);
  assert(!SnesPadPollSnapshot_Find(s, 8));
  /* The writer never writes into the slot the reader holds. */
  for (int i = 0; i < 50; ++i) {
    const SnesPadPollSnapshot *held = SnesPadPollExchange_Latest(&x);
    assert(SnesPadPollExchange_Back(&x) != held);
    put(7, 100 + i);
    assert(SnesPadPollExchange_Back(&x) != held);
  }
  return 0;
}
''')


def test_exchange_never_tears_under_a_concurrent_writer(tmp_path):
    """A writer publishing as fast as it can; every snapshot the reader takes
    must be internally consistent and serials must never go backwards."""
    _run(tmp_path, r'''
#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include "pad_poller.h"
static SnesPadPollExchange x;
static atomic_int done;
enum { kPublishes = 2000000 };
static void *writer(void *unused) {
  (void)unused;
  for (uint32_t n = 1; n <= kPublishes; ++n) {
    SnesPadPollSnapshot *s = SnesPadPollExchange_Back(&x);
    s->count = kSnesPadPollDevices;
    for (unsigned d = 0; d < kSnesPadPollDevices; ++d) {
      s->device[d].id = (int32_t)d;
      s->device[d].buttons = n;
      for (unsigned a = 0; a < kSnesPadPollAxes; ++a) s->device[d].axes[a] = (int16_t)n;
    }
    SnesPadPollExchange_Publish(&x);
  }
  atomic_store(&done, 1);
  return NULL;
}
int main(void) {
  SnesPadPollExchange_Init(&x);
  pthread_t t;
  assert(pthread_create(&t, NULL, writer, NULL) == 0);
  uint64_t last = 0, reads = 0, changes = 0;
  while (!atomic_load(&done) || last != kPublishes) {
    const SnesPadPollSnapshot *s = SnesPadPollExchange_Latest(&x);
    ++reads;
    if (!s->serial) continue;
    assert(s->serial >= last);
    if (s->serial != last) ++changes;
    last = s->serial;
    /* One publish wrote every field with the same value. */
    const uint32_t v = s->device[0].buttons;
    assert(v == (uint32_t)s->serial);
    for (unsigned d = 0; d < kSnesPadPollDevices; ++d) {
      assert(s->device[d].buttons == v);
      for (unsigned a = 0; a < kSnesPadPollAxes; ++a) assert(s->device[d].axes[a] == (int16_t)v);
    }
  }
  pthread_join(t, NULL);
  printf("reads=%llu changes=%llu\n", (unsigned long long)reads, (unsigned long long)changes);
  return 0;
}
''', threads=True)


SWITCH = r'''
#include <assert.h>
#include <stdio.h>
#include "shader_warmup.h"
int main(void) {
  assert(SnesHostEnvSwitch(NULL) == -1 && SnesHostEnvSwitch("") == -1);
  assert(SnesHostEnvSwitch("1") == 1 && SnesHostEnvSwitch("on") == 1);
  assert(SnesHostEnvSwitch("0") == 0 && SnesHostEnvSwitch("off") == 0);
  assert(SnesHostEnvSwitch("maybe") == -1);
  /* An unusable value leaves the config key in charge. */
  assert(SnesHostSwitch("maybe", true) && !SnesHostSwitch("maybe", false));
  assert(SnesHostSwitch("1", false) && !SnesHostSwitch("0", true));
  assert(SnesShaderVersionLineLength("#version 330 core\nvoid main(){}") == 18);
  assert(SnesShaderVersionLineLength("void main(){}") == 0);
  printf("%d %d|%s|\n", SnesShaderWarmupEnabled(true), SnesShaderWarmupEnabled(false),
         SnesShaderCacheBust());
  return 0;
}
'''


def test_warmup_switch_defaults_to_config(tmp_path):
    assert _run(tmp_path, SWITCH).strip() == '1 0||'


def test_warmup_env_overrides_config(tmp_path):
    assert _run(tmp_path, SWITCH, {'SNESRECOMP_SHADER_WARMUP': '0'}).startswith('0 0|')
    assert _run(tmp_path, SWITCH, {'SNESRECOMP_SHADER_WARMUP': '1'}).startswith('1 1|')


def test_cache_bust_is_one_define_line(tmp_path):
    out = _run(tmp_path, SWITCH, {'SNESRECOMP_SHADER_CACHE_BUST': '1'})
    line = out.split('|')[1]
    assert line.startswith('#define SNESRECOMP_CACHE_BUST_') and line.endswith('\n')
    assert line.count('\n') == 1


def test_direct_pad_reads_go_through_one_helper():
    """Both host readers of live device state use SeatPadRead, so the poller's
    latched snapshot covers every direct read when the thread is on."""
    src = (DESKTOP / 'host_main.c').read_text(encoding='utf-8')
    for call in ('SDL_GetGamepadButton(', 'SDL_GameControllerGetButton(',
                 'SDL_GetGamepadAxis(', 'SDL_GameControllerGetAxis('):
        uses = [i for i in range(len(src)) if src.startswith(call, i)]
        helper = src.index('static void SeatPadRead(')
        end = src.index('static uint16_t PollTitleActions(void) {')
        poller = src.index('static void PadPollerSnapshot(')
        poller_end = src.index('static int SDLCALL PadPollerMain(')
        assert all(helper < i < end or poller < i < poller_end for i in uses), call
    # The latch follows every event drain that can precede a direct read.
    assert src.count('PadPollerLatch();') >= 3
