/* snes_ra.c -- RetroAchievements glue. See snes_ra.h.
 *
 * The client lifecycle follows the ALEKS Switch ports (token-only storage,
 * deferred token login, softcore only, "offline is a state, not an error");
 * the network is asynchronous here (ra_http.c) so a request never costs a
 * frame. */

#include "snes_ra.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "rc_client.h"
#include "rc_consoles.h"
#include "rc_hash.h"

#include "ra_http.h"
#include "../common_cpu_infra.h"
#include "../common_rtl.h"
#include "../host_paths.h"
#include "../snes_osd.h"
#include "../snes/cart.h"
#include "../snes/snes.h"

static rc_client_t *s_client;
static int s_enabled;
static char s_app_name[64] = "snesrecomp", s_app_version[32] = "0";
static char s_client_name[64];      /* SnesRa_SetClientName: wins over app_name */
static char s_blocked[128];
static char s_hash[33];
static int s_have_game_request;      /* a hash is waiting for login */
static int s_game_loaded;
static uint64_t s_generation;

static pthread_mutex_t s_mu = PTHREAD_MUTEX_INITIALIZER;
static char s_status[128] = "Not logged in";
static char s_game[160] = "No game loaded";

static void set_status(const char *fmt, const char *arg) {
  pthread_mutex_lock(&s_mu);
  snprintf(s_status, sizeof(s_status), fmt, arg ? arg : "");
  pthread_mutex_unlock(&s_mu);
}
static void set_game(const char *s) {
  pthread_mutex_lock(&s_mu);
  snprintf(s_game, sizeof(s_game), "%s", s);
  pthread_mutex_unlock(&s_mu);
}

/* On-screen messages. rc_client answers (sign-in, the set arriving, going
 * offline) on ra_http's worker thread, and the OSD belongs to the game
 * thread: a message is kept here and shown by the next SnesRa_Frame or
 * SnesRa_Idle. One at a time, like the OSD itself. */
static char s_osd[192];
static int s_osd_ms;

static void osd_post(const char *msg, int duration_ms) {
  pthread_mutex_lock(&s_mu);
  snprintf(s_osd, sizeof(s_osd), "%s", msg);
  s_osd_ms = duration_ms > 0 ? duration_ms : 1;
  pthread_mutex_unlock(&s_mu);
}

static void osd_flush(void) {
  char msg[sizeof(s_osd)];
  int ms;
  pthread_mutex_lock(&s_mu);
  ms = s_osd_ms;
  s_osd_ms = 0;
  if (ms) memcpy(msg, s_osd, sizeof(msg));
  pthread_mutex_unlock(&s_mu);
  if (ms) snes_osd_push(msg, ms);
}

/* ---- token storage ------------------------------------------------------ */
static void token_path(char *out, size_t cap) {
  if (!snesrecomp_exe_dir_path("retroachievements.token", out, cap))
    snprintf(out, cap, "retroachievements.token");
}

static void save_token(const char *user, const char *token) {
  char path[1024];
  token_path(path, sizeof(path));
  FILE *f = fopen(path, "w");
  if (!f) return;
  fprintf(f, "%s\n%s\n", user, token);
  fclose(f);
}

static int load_token(char *user, size_t ucap, char *token, size_t tcap) {
  char path[1024];
  token_path(path, sizeof(path));
  FILE *f = fopen(path, "r");
  int ok = 0;
  if (!f) return 0;
  if (fgets(user, (int)ucap, f) && fgets(token, (int)tcap, f)) {
    user[strcspn(user, "\r\n")] = 0;
    token[strcspn(token, "\r\n")] = 0;
    ok = user[0] && token[0];
  }
  fclose(f);
  return ok;
}

/* ---- memory --------------------------------------------------------------
 * rcheevos' flat SNES space (rc_consoles / consoleinfo.c):
 *   0x000000-0x01FFFF  WRAM, 128 KB ($7E:0000)
 *   0x020000-0x09FFFF  cartridge RAM (the cart's SRAM, as large as it is)
 * A short read tells rc_client it hit a boundary; nothing unmapped is ever
 * invented. */
static uint32_t RC_CCONV read_memory(uint32_t address, uint8_t *buffer, uint32_t num_bytes,
                                     rc_client_t *client) {
  (void)client;
  uint32_t n = 0;
  if (!g_snes || !g_snes->ram) return 0;
  const Cart *cart = g_snes->cart;
  while (n < num_bytes) {
    const uint32_t a = address + n;
    if (a < 0x20000u) {
      buffer[n++] = g_snes->ram[a];
    } else if (a >= 0x20000u && a < 0xA0000u && cart && cart->ram &&
               a - 0x20000u < cart->ramSize) {
      buffer[n++] = cart->ram[a - 0x20000u];
    } else {
      break;
    }
  }
  return n;
}

/* ---- server -------------------------------------------------------------- */
typedef struct {
  rc_client_server_callback_t callback;
  void *callback_data;
  int dump;   /* the set's definitions: written for SNESRECOMP_RA_DUMP_SET */
} RaPending;

/* Developer review only: SNESRECOMP_RA_DUMP_SET=<file> writes the loaded
 * set's achievement definitions (the server's answer, which holds no
 * credentials) to that file. Off unless set. */
static const char *dump_set_path(void) {
  const char *v = getenv("SNESRECOMP_RA_DUMP_SET");
  return v && v[0] ? v : NULL;
}

static void http_done(int status, const char *body, size_t len, void *ud) {
  RaPending *p = (RaPending *)ud;
  if (p->dump && status == 200 && body && len) {
    FILE *f = fopen(dump_set_path(), "wb");
    if (f) {
      fwrite(body, 1, len, f);
      fclose(f);
      fprintf(stderr, "[ra] set definitions written (%u bytes)\n", (unsigned)len);
    }
  }
  rc_api_server_response_t resp;
  memset(&resp, 0, sizeof(resp));
  resp.body = body;
  resp.body_length = len;
  /* rc_client's own codes for "no answer at all": retried later. */
  resp.http_status_code = status > 0 ? status : RC_API_SERVER_RESPONSE_RETRYABLE_CLIENT_ERROR;
  p->callback(&resp, p->callback_data);
  free(p);
}

static void RC_CCONV server_call(const rc_api_request_t *req, rc_client_server_callback_t cb,
                                 void *cb_data, rc_client_t *client) {
  (void)client;
  RaPending *p = (RaPending *)malloc(sizeof(RaPending));
  if (!p) return;
  p->callback = cb;
  p->callback_data = cb_data;
  p->dump = dump_set_path() && req->post_data &&
            (strstr(req->post_data, "r=achievementsets") || strstr(req->post_data, "r=patch"));
  RaHttp_Request(req->url, req->post_data && req->post_data[0] ? req->post_data : NULL,
                 req->content_type, http_done, p);
}

static void RC_CCONV log_message(const char *message, const rc_client_t *client) {
  (void)client;
  fprintf(stderr, "[ra] %s\n", message);
}

/* ---- events --------------------------------------------------------------- */
static void RC_CCONV event_handler(const rc_client_event_t *ev, rc_client_t *client) {
  (void)client;
  char msg[192];
  switch (ev->type) {
  case RC_CLIENT_EVENT_ACHIEVEMENT_TRIGGERED:
    /* The service adds a placeholder (ID 101000001 and up) for clients it
     * has not approved for Hardcore: a note for the player, not an unlock. */
    if (ev->achievement && ev->achievement->id >= 101000001u) {
      osd_post("RetroAchievements: Casual mode (this port cannot earn Hardcore)", 5000);
      break;
    }
    if (ev->achievement) {
      snprintf(msg, sizeof(msg), "Achievement unlocked: %s (%u)", ev->achievement->title,
               ev->achievement->points);
      osd_post(msg, 5000);
      fprintf(stderr, "[ra] unlocked %u: %s\n", ev->achievement->id, ev->achievement->title);
    }
    break;
  case RC_CLIENT_EVENT_GAME_COMPLETED:
    osd_post("All achievements unlocked!", 6000);
    break;
  case RC_CLIENT_EVENT_SERVER_ERROR:
    if (ev->server_error)
      fprintf(stderr, "[ra] server error (%s): %s\n",
              ev->server_error->api ? ev->server_error->api : "?",
              ev->server_error->error_message ? ev->server_error->error_message : "");
    break;
  case RC_CLIENT_EVENT_DISCONNECTED:
    osd_post("RetroAchievements: offline, unlocks will be sent later", 4000);
    break;
  case RC_CLIENT_EVENT_RECONNECTED:
    osd_post("RetroAchievements: back online", 3000);
    break;
  default:
    break;
  }
}

/* ---- game ----------------------------------------------------------------- */
static void RC_CCONV load_game_done(int result, const char *error, rc_client_t *client,
                                    void *ud) {
  (void)ud;
  char line[160];
  if (result != RC_OK) {
    snprintf(line, sizeof(line), "Not available: %s", error ? error : "unknown game");
    set_game(line);
    fprintf(stderr, "[ra] load game failed (%d): %s\n", result, error ? error : "");
    return;
  }
  if (s_blocked[0]) {
    /* Blocked while the set was on its way: SnesRa_Frame unloads it before
     * it evaluates a single frame. */
    s_game_loaded = 1;
    set_game(s_blocked);
    return;
  }
  const rc_client_game_t *game = rc_client_get_game_info(client);
  rc_client_user_game_summary_t sum;
  memset(&sum, 0, sizeof(sum));
  rc_client_get_user_game_summary(client, &sum);
  snprintf(line, sizeof(line), "%s: %u/%u unlocked",
           game && game->title ? game->title : "Game", sum.num_unlocked_achievements,
           sum.num_promoted_achievements);
  set_game(line);
  s_game_loaded = 1;
  fprintf(stderr, "[ra] game %u loaded, %u achievements\n", game ? game->id : 0u,
          sum.num_promoted_achievements);
  char toast[200];
  snprintf(toast, sizeof(toast), "RetroAchievements: %u of %u unlocked",
           sum.num_unlocked_achievements, sum.num_promoted_achievements);
  osd_post(toast, 4000);
}

static void begin_load_game(void) {
  if (!s_client || !s_have_game_request || s_blocked[0]) return;
  if (!rc_client_get_user_info(s_client)) return;   /* after login */
  s_have_game_request = 0;
  set_game("Loading achievements...");
  rc_client_begin_load_game(s_client, s_hash, load_game_done, NULL);
}

void SnesRa_LoadGameFromFile(const char *rom_path) {
  if (!rom_path || !rom_path[0]) return;
  FILE *f = fopen(rom_path, "rb");
  if (!f) {
    set_game("No ROM to identify");
    return;
  }
  fseek(f, 0, SEEK_END);
  long size = ftell(f);
  fseek(f, 0, SEEK_SET);
  uint8_t *rom = size > 0 && size <= (16 << 20) ? (uint8_t *)malloc((size_t)size) : NULL;
  int ok = rom && fread(rom, 1, (size_t)size, f) == (size_t)size;
  fclose(f);
  /* rcheevos' SNES hasher drops a copier header itself. */
  ok = ok && rc_hash_generate_from_buffer(s_hash, RC_CONSOLE_SUPER_NINTENDO, rom, (size_t)size);
  free(rom);
  if (!ok) {
    set_game("ROM not recognised");
    return;
  }
  fprintf(stderr, "[ra] ROM hash %s\n", s_hash);
  s_have_game_request = 1;
  if (s_blocked[0]) {
    /* A port without a settings page has nowhere else to say why. */
    char msg[192];
    snprintf(msg, sizeof(msg), "RetroAchievements off: %s", s_blocked);
    set_game(s_blocked);
    osd_post(msg, 6000);
    return;
  }
  begin_load_game();
}

void SnesRa_SetBlocked(const char *reason) {
  snprintf(s_blocked, sizeof(s_blocked), "%s", reason ? reason : "");
  if (!s_blocked[0]) return;
  fprintf(stderr, "[ra] off for this session: %s\n", s_blocked);
  set_game(s_blocked);
  /* Mid-session (e.g. New Game+ applied on a continued file): stop here. */
  if (s_client && s_game_loaded) {
    rc_client_unload_game(s_client);
    s_game_loaded = 0;
    char msg[192];
    snprintf(msg, sizeof(msg), "RetroAchievements off: %s", s_blocked);
    osd_post(msg, 4000);
  }
  s_have_game_request = 0;
}

/* ---- login ---------------------------------------------------------------- */
static void RC_CCONV login_done(int result, const char *error, rc_client_t *client, void *ud) {
  (void)ud;
  if (result != RC_OK) {
    set_status("Login failed: %s", error ? error : "no answer");
    fprintf(stderr, "[ra] login failed (%d): %s\n", result, error ? error : "");
    return;
  }
  const rc_client_user_t *u = rc_client_get_user_info(client);
  if (u && u->username && u->token)
    save_token(u->username, u->token);
  set_status("Logged in as %s", u && u->display_name ? u->display_name : "?");
  fprintf(stderr, "[ra] logged in\n");   /* never the token */
  begin_load_game();
}

void SnesRa_Login(const char *user, const char *password) {
  if (!s_client) SnesRa_Init(s_app_name, s_app_version);
  if (!s_client || !user || !user[0] || !password || !password[0]) return;
  set_status("Logging in...", NULL);
  rc_client_begin_login_with_password(s_client, user, password, login_done, NULL);
}

void SnesRa_Logout(void) {
  char path[1024];
  if (s_client) rc_client_logout(s_client);
  token_path(path, sizeof(path));
  remove(path);
  s_game_loaded = 0;
  set_status("Not logged in", NULL);
  set_game("No game loaded");
}

int SnesRa_LoggedIn(void) {
  return s_client && rc_client_get_user_info(s_client) != NULL;
}

int SnesRa_HasToken(void) {
  char user[128], token[256];
  const int ok = load_token(user, sizeof(user), token, sizeof(token));
  memset(token, 0, sizeof(token));
  return ok;
}

/* ---- lifecycle -------------------------------------------------------------- */
void SnesRa_SetEnabled(int enabled) {
  s_enabled = enabled != 0;
  if (!s_enabled && s_client)
    SnesRa_Shutdown();
}

int SnesRa_Enabled(void) { return s_enabled; }

void SnesRa_Init(const char *app_name, const char *app_version) {
  if (app_name) snprintf(s_app_name, sizeof(s_app_name), "%s", app_name);
  if (app_version) snprintf(s_app_version, sizeof(s_app_version), "%s", app_version);
  if (s_client) return;
  if (!RaHttp_Available()) {
    set_status("Not available in this build (no network support)", NULL);
    return;
  }
  s_client = rc_client_create(read_memory, server_call);
  if (!s_client) {
    set_status("Unavailable", NULL);
    return;
  }
  /* "<Client>/<version> (<OS>) <rcheevos clause>": no account or machine
   * details. The name is a product token (letters, digits, . _ -). */
  char ua[256], clause[128], name[64];
  size_t n = 0;
  for (const char *c = s_client_name[0] ? s_client_name : s_app_name; *c && n + 1 < sizeof(name); c++)
    if ((*c >= 'A' && *c <= 'Z') || (*c >= 'a' && *c <= 'z') || (*c >= '0' && *c <= '9') ||
        *c == '.' || *c == '_' || *c == '-')
      name[n++] = *c;
  name[n] = 0;
  rc_client_get_user_agent_clause(s_client, clause, sizeof(clause));
#if defined(_WIN32)
  const char *os = "Windows";
#elif defined(__ANDROID__)
  const char *os = "Android";
#elif defined(__APPLE__)
  const char *os = "macOS";
#elif defined(__SWITCH__)
  const char *os = "Switch";
#else
  const char *os = "Linux";
#endif
  snprintf(ua, sizeof(ua), "%s/%s (%s) %s", name[0] ? name : "snesrecomp", s_app_version, os, clause);
  if (!RaHttp_Init(ua)) {
    rc_client_destroy(s_client);
    s_client = NULL;
    set_status("Network unavailable", NULL);
    return;
  }
  rc_client_enable_logging(s_client, RC_CLIENT_LOG_LEVEL_WARN, log_message);
  rc_client_set_hardcore_enabled(s_client, 0);   /* softcore, always: see header */
  rc_client_set_event_handler(s_client, event_handler);
  rc_client_set_allow_background_memory_reads(s_client, 0);
  s_generation = RtlStateGeneration();
  char user[128], token[256];
  if (load_token(user, sizeof(user), token, sizeof(token))) {
    set_status("Signing in...", NULL);
    rc_client_begin_login_with_token(s_client, user, token, login_done, NULL);
  } else {
    set_status("Not logged in", NULL);
  }
}

void SnesRa_Shutdown(void) {
  if (!s_client) return;
  /* Network first: completions still queued call back into the client. */
  RaHttp_Shutdown();
  rc_client_destroy(s_client);
  s_client = NULL;
  s_game_loaded = 0;
}

void SnesRa_Quit(int max_wait_ms) {
  if (!s_client) return;
  /* Unlocks submitted just before quitting are still on their way: give
   * them a moment, never a network timeout. Offline they fail at once and
   * rc_client keeps nothing past the process; the server's own record of
   * what was sent is what counts. */
  if (RaHttp_Pending() > 0)
    fprintf(stderr, "[ra] exit: sending %d queued request(s)\n", RaHttp_Pending());
  RaHttp_ShutdownWithin(max_wait_ms);
  rc_client_destroy(s_client);
  s_client = NULL;
  s_game_loaded = 0;
}

void SnesRa_SetClientName(const char *name) {
  snprintf(s_client_name, sizeof(s_client_name), "%s", name ? name : "");
}

void SnesRa_Frame(void) {
  if (!s_enabled) return;   /* off: costs the frame nothing */
  osd_flush();
  if (!s_client) return;
  /* A reset or a save-state load moved the game somewhere new: start every
   * achievement's tracking over, so nothing triggers off the jump itself.
   * Run-ahead rollbacks keep the generation and do not reach here. */
  if (s_blocked[0] && s_game_loaded) {
    rc_client_unload_game(s_client);
    s_game_loaded = 0;
  }
  const uint64_t gen = RtlStateGeneration();
  if (gen != s_generation) {
    s_generation = gen;
    if (s_game_loaded) rc_client_reset(s_client);
  }
  rc_client_do_frame(s_client);
}

void SnesRa_Idle(void) {
  if (!s_enabled) return;
  osd_flush();
  if (s_client) rc_client_idle(s_client);
}

void SnesRa_Status(char *out, size_t cap) {
  pthread_mutex_lock(&s_mu);
  snprintf(out, cap, "%s", s_enabled || s_client ? s_status : "Off");
  pthread_mutex_unlock(&s_mu);
}

void SnesRa_GameStatus(char *out, size_t cap) {
  pthread_mutex_lock(&s_mu);
  snprintf(out, cap, "%s", s_game);
  pthread_mutex_unlock(&s_mu);
}
