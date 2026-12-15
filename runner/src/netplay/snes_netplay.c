#include "runner_input.h"
#include "snes_netplay.h"

static struct {
    uint32_t qualification,cpu,backends,profiles,architecture;
    void (*settled)(uint32_t,uint32_t);
    int pending;
    const char *refusal;
    uint32_t started_ms;
} g_profiles={.qualification=SNES_INPUT_SCHEMA_ID,.profiles=1u};
void snes_netplay_set_profile_caps(uint32_t qualification,uint32_t cpu_features,
    uint32_t backends,uint32_t profiles,uint32_t architecture,
    void (*settled)(uint32_t,uint32_t))
{
    g_profiles.qualification=SnesInputQualification(qualification);g_profiles.cpu=cpu_features;
    g_profiles.backends=backends;g_profiles.profiles=profiles;
    g_profiles.architecture=architecture;g_profiles.settled=settled;
}

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <direct.h>
#else
#include <sys/stat.h>
#endif

#if defined(SNESRECOMP_NET)
#include "recomp_net/recomp_net.h"
#include "recomp_net/startup_profiles.h"
#include "snes_netplay_diagnostic_state.h"
/*
 * Rollback is an optional build (snesrecomp_enable_rollback). A game that
 * links netplay without it must still compile, so everything the rollback
 * host provides is reached through the shims below rather than by including
 * its header unconditionally — that header pulls in retcomm-rbengine, which
 * is not on the include path unless rollback was enabled.
 */
#if defined(SNESRECOMP_NET_ROLLBACK)
#include "snes_netplay_rb.h"
#else
#include <stdint.h>
struct SnesNetplayRbBindings;
static inline int  snes_netplay_rb_enabled(void) { return 0; }
static inline void snes_netplay_rb_set_default(int on) { (void)on; }
static inline void snes_netplay_rb_bind(const struct SnesNetplayRbBindings *b) { (void)b; }
static inline int  snes_netplay_rb_start(void) { return 0; }
static inline void snes_netplay_rb_shutdown(void) {}
static inline int  snes_netplay_rb_poll_admit(void) { return 0; }
static inline void snes_netplay_rb_finish_frame(void) {}
static inline void snes_netplay_rb_stage_local(uint16_t buttons) { (void)buttons; }
static inline uint32_t snes_netplay_rb_sim_tick(void) { return 0; }
static inline int  snes_netplay_rb_quiesced(void) { return 0; }
static inline int  snes_netplay_rb_draining(void) { return 0; }
static inline const char *snes_netplay_rb_refusal(void) { return NULL; }
static inline void snes_netplay_rb_set_hold(uint32_t tick) { (void)tick; }
static inline void snes_netplay_rb_clear_hold(void) {}
static inline int  snes_netplay_rb_hold_settled(void) { return 0; }
static inline const char *snes_netplay_rb_stall_tag(void) { return "none"; }
#endif
#include "common_rtl.h"
#include "common_cpu_infra.h"
#include "snes_savestate_menu.h"
#include "snes_osd.h"
#if defined(SNES_HAS_LOBBY_CLIENT)
#if defined(RNET_ENABLE_ICE)
#include "recomp_net/host_ice.h" /* rnet_host_ice_destroy_agent */
#endif
#include "snes_lobby_client.h"
#endif
#include "desktop/sdl_compat.h"
#endif

void snes_netplay_config_defaults(SnesNetplayConfig *cfg)
{
    if (!cfg) return;
    memset(cfg, 0, sizeof(*cfg));
    cfg->local_slot = 0;
    cfg->slot_count = 2;
    cfg->input_player = -1; /* auto → resolve at start */
    cfg->input_delay = 2;
    /* Framework default: ROLLBACK. recomp-ui's lobby settles the mode
     * room-wide and also defaults it on; builds without the rollback host
     * ignore the field. Rolled out at scale 2026-08-29 (Alex) after LAN
     * delay-7 sessions validated the transport. */
    cfg->rollback = 1;
    cfg->session_id = 1;
    cfg->transport = 0;
    strncpy(cfg->bind_hostport, "0.0.0.0:7777", sizeof(cfg->bind_hostport) - 1);
    strncpy(cfg->peer_hostport, "127.0.0.1:7778", sizeof(cfg->peer_hostport) - 1);
}

static unsigned env_u(const char *name, unsigned def)
{
    const char *v = getenv(name);
    if (!v || !v[0]) return def;
    return (unsigned)strtoul(v, NULL, 10);
}

void snes_netplay_apply_env(SnesNetplayConfig *cfg)
{
    const char *v;
    if (!cfg) return;
    /* SNES_NETPLAY=1: enable netplay (any non-empty value not starting with 0). */
    v = getenv("SNES_NETPLAY");
    if (v && v[0] && v[0] != '0') cfg->enabled = 1;
    /* SNES_NET_SLOT=<n>: this peer's lobby/wire seat, 0..slot count-1 (default 0). */
    v = getenv("SNES_NET_SLOT");
    if (v && v[0]) cfg->local_slot = (int)strtol(v, NULL, 10);
    v = getenv("SNES_NET_SLOTS");
    if (v && v[0]) cfg->slot_count = (int)strtol(v, NULL, 10);
    /* SNES_NET_INPUT_PLAYER=0|1: which local controller (player 1 or 2 device) feeds this
     * peer's seat; default -1 = auto. */
    v = getenv("SNES_NET_INPUT_PLAYER");
    if (v && v[0]) cfg->input_player = (int)strtol(v, NULL, 10);
    /* SNES_NET_DELAY=<frames>: netplay input delay (default 2, clamped to 0..20). */
    v = getenv("SNES_NET_DELAY");
    if (v && v[0]) cfg->input_delay = (int)strtol(v, NULL, 10);
    /* SNES_NET_SESSION_ID=<n>: netplay session id passed to the transport (default 1; 0 also
     * means 1). */
    cfg->session_id = env_u("SNES_NET_SESSION_ID", cfg->session_id);
    /* SNES_NET_BIND=<host:port>: local netplay bind address (default 0.0.0.0:7777). */
    v = getenv("SNES_NET_BIND");
    if (v && v[0]) {
        strncpy(cfg->bind_hostport, v, sizeof(cfg->bind_hostport) - 1);
        cfg->bind_hostport[sizeof(cfg->bind_hostport) - 1] = '\0';
    }
    /* SNES_NET_PEER=<host:port>: remote peer address for LAN netplay (default
     * 127.0.0.1:7778). */
    v = getenv("SNES_NET_PEER");
    if (v && v[0]) {
        strncpy(cfg->peer_hostport, v, sizeof(cfg->peer_hostport) - 1);
        cfg->peer_hostport[sizeof(cfg->peer_hostport) - 1] = '\0';
    }
    /* SNES_RB_PREDICTION=<n>: rollback input-prediction cap in frames (clamped to 2..32; 0 = engine default); overrides the lobby value. */
    v = getenv("SNES_RB_PREDICTION");
    if (v && v[0]) cfg->input_prediction = (int)strtol(v, NULL, 10);
    v = getenv("SNES_NET_MODE");
    if (v && v[0]) {
        /* Operator override, both directions: "rollback"/"rb" force
         * rollback, anything else ("delay", ...) forces delay-sync. */
        cfg->rollback =
            (strcmp(v, "rollback") == 0 || strcmp(v, "rb") == 0) ? 1 : 0;
    }
    v = getenv("SNES_NET_TRANSPORT");
    if (v && v[0]) {
        if (strcmp(v, "ice") == 0 || strcmp(v, "ICE") == 0)
            cfg->transport = 1;
        else if (strcmp(v, "lan") == 0 || strcmp(v, "LAN") == 0)
            cfg->transport = 2;
    }
}

static SnesNetplayCaptureSyncBytes g_capture_sync_bytes;
static SnesNetplayApplySyncBytes g_apply_sync_bytes;

void snes_netplay_set_sync_byte_hooks(SnesNetplayCaptureSyncBytes capture,
                                      SnesNetplayApplySyncBytes apply)
{
    g_capture_sync_bytes = capture;
    g_apply_sync_bytes = apply;
}

static int (*s_read_allowed)(void);
static int (*s_write_allowed)(void);
void snes_netplay_set_sram_permissions(int (*read_allowed)(void), int (*write_allowed)(void)) {
    s_read_allowed=read_allowed;s_write_allowed=write_allowed;
}

#if !defined(SNESRECOMP_NET)

int  snes_netplay_rollback_active(void) { return 0; }
int  snes_netplay_quiesced(void) { return 0; }
int  snes_netplay_draining(void) { return 0; }

int  snes_netplay_active(void) { return 0; }
int  snes_netplay_is_running(void) { return 0; }
const char *snes_netplay_transport_name(void) { return "none"; }
int  snes_netplay_ice_failed(void) { return 0; }
int  snes_netplay_local_slot(void) { return -1; }
int  snes_netplay_is_spectator(void) { return 0; }
int  snes_netplay_slot_count(void) { return 2; }
int  snes_netplay_input_player(void) { return 0; }
uint32_t snes_netplay_sim_tick(void) { return 0; }
uint32_t snes_netplay_frames_finished(void) { return 0; }
int  snes_netplay_start(const SnesNetplayConfig *cfg)
{
    (void)cfg;
    return -1;
}
void snes_netplay_shutdown(void) {}
void snes_netplay_connect_wait_reset(void) {}
int  snes_netplay_connect_timed_out(uint32_t timeout_ms)
{
    (void)timeout_ms;
    return 0;
}
void snes_netplay_stage_local(uint16_t buttons) { (void)buttons; }
int  snes_netplay_needs_local_sample(void) { return 0; }
int  snes_netplay_input_desync(uint32_t *tick, uint32_t *local_hash, uint32_t *remote_hash)
{
    (void)tick;
    (void)local_hash;
    (void)remote_hash;
    return 0;
}
int  snes_netplay_peer_disconnected(uint32_t timeout_ms)
{
    (void)timeout_ms;
    return 0;
}
int  snes_netplay_poll_admit(void) { return 1; }
void snes_netplay_pump(void) {}
void snes_netplay_apply_host_sync(void) {}
void snes_netplay_finish_frame(void) {}
int  snes_netplay_remote_lead(void) { return 0; }
int  snes_netplay_input_delay(void) { return 2; }
uint32_t snes_netplay_published_inputs(void) { return 0; }
uint32_t snes_netplay_active_mask(void) { return 0; }

static int g_return_to_lobby_stub;
void snes_netplay_request_return_to_lobby(void) { g_return_to_lobby_stub = 1; }
int  snes_netplay_return_to_lobby_requested(void) { return g_return_to_lobby_stub; }
void snes_netplay_clear_return_to_lobby(void) { g_return_to_lobby_stub = 0; }
const char *snes_netplay_refusal(void) { return NULL; }

int  snes_netplay_is_host(void) { return 0; }
int snes_netplay_menu_open(void) { return 0; }
int snes_netplay_menu_paused(void) { return 0; }
int snes_netplay_menu_ready(void) { return 0; }
int snes_netplay_menu_idle(void) { return 0; }
void snes_netplay_menu_cursor(int slot) { (void)slot; }
int snes_netplay_menu_save(int slot) { (void)slot; return 0; }
int snes_netplay_menu_load(int slot) { (void)slot; return 0; }
int snes_netplay_menu_close(void) { return 0; }
int  snes_netplay_request_save(int slot)
{
    (void)slot;
    return 0;
}
int  snes_netplay_request_load(int slot)
{
    (void)slot;
    return 0;
}
int  snes_netplay_state_barrier(void) { return 0; }
void snes_netplay_diag_tick(void) {}
void snes_netplay_log_peer_disconnect(uint32_t timeout_ms) { (void)timeout_ms; }
void snes_netplay_note_slow_operation(const char *operation, uint64_t elapsed_ms)
{
    (void)operation;
    (void)elapsed_ms;
}

#else /* SNESRECOMP_NET */

/* App-layer LOAD phases. Library busy covers probe/xfer; xfer!=NONE also
 * covers the post-apply ready rendezvous (size==0 probe does not stall
 * try_admit by itself). */
enum {
    NP_XFER_NONE = 0,
    NP_XFER_LOAD_PROBE,
    NP_XFER_LOAD_SEND,
    NP_XFER_LOAD_READY
};
#define NP_LOAD_READY_CRC 0x4C4F4144u /* 'LOAD' */
#define NP_LOAD_COOLDOWN_MS 1500u

typedef struct {
    RNetSession *session;
    uint16_t     staged_buttons;
    int          staged_valid;
    int          active;
    int          slot_count;
    int          local_slot;
    int          spectator;
    int          input_player; /* resolved 0/1 */
    int          needs_advance;
    int          latched_for_tick;
    uint32_t     latched_sim_tick;
    uint16_t     published[SNES_NETPLAY_MAX_SLOTS];
    uint8_t      host_sync[2];       /* game-defined slot-0 sync bytes */
    int          host_sync_valid;
    int          use_ice;
    int          ice_hub;     /* adopted waiting-room ICE agents */
    int          guest_sandbox;      /* save root redirected to saves/netplay */
    char         previous_save_root[RTL_SAVE_ROOT_MAX];
    char         previous_save_context[RTL_SAVE_ROOT_MAX];
    int          sram_sync_sent;     /* host: SRAM blob transfer started */
    int          sram_sync_done;     /* both: initial SRAM sync finished */
    int          host_sram_applied;  /* host already has live SRAM */
    /* LOAD sync FSM (MotK-style probe → optional xfer → ready → hard_resync). */
    int          menu;               /* NP_MENU_* (synchronized pause menu) */
    uint32_t     menu_serial;
    uint32_t     menu_started_ms;
    uint32_t     hold_tick;          /* every peer pauses on this tick */
    int          hold_active;
    int          menu_reset_epoch;   /* a peer's state was replaced: new epoch on resume */
    int          menu_resynced;      /* input rings already cleared for that epoch */
    int          menu_cmd;           /* host: command of the open control probe */
    uint32_t     menu_arg;
    uint32_t     menu_seq;           /* host: makes every command's probe distinct */
    rnet_u32     menu_done_cmd;      /* guest: last command acted on (retransmits) */
    int          menu_cursor, menu_cursor_sent;
    int          menu_pending_op, menu_pending_slot;
    uint8_t     *menu_blob;          /* host: snapshot at the hold tick */
    size_t       menu_blob_size;
    rnet_u32     menu_hash;
    int          xfer;               /* NP_XFER_* */
    int          xfer_slot;
    int          load_applied_local; /* snapshot applied; waiting ready/resync */
    uint32_t     load_cooldown_until_ms; /* debounce after completed load */
    /* Owned buffers for RNetIceConfig pointers (juice may retain them). */
    char         ice_stun_host[128];
    char         ice_turn_host[128];
    char         ice_turn_user[192];
    char         ice_turn_pass[128];
    char         ice_bind_addr[RNET_IPV4_ADDRESS_TEXT_MAX];
    int          ice_has_turn;
    /* Match metadata for net_diag.jsonl summary line. */
    char         match_mode[24];   /* hosted_lobby | direct_ip */
    char         lobby_server[256];
    char         lobby_id[64];
    char         bind_hostport[64];
    char         peer_hostport[64];
    int          input_delay;
    int          input_prediction;   /* P; 0 = engine default */
    int          force_input_relay;
    uint32_t     session_id;
    int          is_host;
    unsigned     ice_stun_port;
    unsigned     ice_turn_port;
    int          diag_session; /* bumped each start; resets diag file */
    uint32_t     frames_finished; /* RtlRunFrame + finish_frame count */
    NetplayDiagnosticState timing;
    char         last_slow_operation[48];
    char         max_slow_operation[48];
} NetplayState;

static NetplayState g_np;

/*
 * Apply one published row set to the runtime seats.
 *
 * Seats 0 and 1 stay in g_np.published for snes_netplay_published_inputs(),
 * which every existing game reads and packs into RtlRunFrame. Seats 2..7
 * cannot fit that word, so they go straight in through RtlSetPadState — the
 * same entry point a local multitap game uses. A game therefore needs no
 * netplay-specific code to gain seats beyond the second.
 */
static void np_apply_published(const uint16_t *buttons, int slots)
{
    int i;
    for (i = 0; i < SNES_NETPLAY_MAX_SLOTS; ++i)
        g_np.published[i] = 0;
    if (!buttons || slots <= 0)
        return;
    if (slots > SNES_NETPLAY_MAX_SLOTS)
        slots = SNES_NETPLAY_MAX_SLOTS;
    for (i = 0; i < slots; ++i) {
        g_np.published[i] = buttons[i] & SNES_INPUT_SEAT_MASK;
        if (i >= 2)
            RtlSetPadState(i, g_np.published[i]);
    }
}
/* 1 once snes_netplay_rb has taken over admit for this session. Set only
 * after the rollback host starts cleanly, so a failed start falls back to
 * delay-sync rather than leaving the session with no admit path at all. */
static int g_np_rollback;

static uint64_t np_diagnostic_clock_ms(void)
{
    uint64_t counter = SDL_GetPerformanceCounter();
    uint64_t frequency = SDL_GetPerformanceFrequency();
    /* Divide first so a long machine uptime cannot overflow counter*1000. */
    return frequency ? (counter / frequency) * 1000u +
                       (counter % frequency) * 1000u / frequency
                     : (uint64_t)SDL_GetTicks();
}

static void np_diagnostic_slow(const char *kind, const char *operation,
                                uint64_t elapsed_ms)
{
    RNetSessionStats st;
    rnet_session_get_stats(g_np.session, &st);
    fprintf(stderr,
            "snes_netplay: local_slow kind=%s operation=%.47s elapsed_ms=%llu "
            "monotonic_ms=%llu session=%u slot=%d transport=%s sim=%u "
            "peer_rx_age_ms=%llu peer_gone=%d remote_wire=%u "
            "pump_gap_max_ms=%llu pump_duration_max_ms=%llu\n",
            kind, operation, (unsigned long long)elapsed_ms,
            (unsigned long long)np_diagnostic_clock_ms(),
            (unsigned)g_np.session_id, g_np.local_slot,
            snes_netplay_transport_name(), (unsigned)st.sim_tick,
            (unsigned long long)st.last_peer_rx_age_ms, st.peer_gone,
            (unsigned)st.highest_remote_wire,
            (unsigned long long)g_np.timing.max_gap_ms,
            (unsigned long long)g_np.timing.max_duration_ms);
}

void snes_netplay_note_slow_operation(const char *operation, uint64_t elapsed_ms)
{
    uint64_t now;
    if (!snes_netplay_active() || elapsed_ms < NP_SLOW_MS) return;
    g_np.timing.operation_ms = elapsed_ms;
    snprintf(g_np.last_slow_operation, sizeof(g_np.last_slow_operation), "%s",
             operation && operation[0] ? operation : "unknown");
    if (elapsed_ms > g_np.timing.max_operation_ms) {
        g_np.timing.max_operation_ms = elapsed_ms;
        snprintf(g_np.max_slow_operation, sizeof(g_np.max_slow_operation), "%s",
                 g_np.last_slow_operation);
    }
    now = np_diagnostic_clock_ms();
    if (np_diagnostic_report(&g_np.timing, NP_REPORT_OPERATION, elapsed_ms, now))
        np_diagnostic_slow("operation", g_np.last_slow_operation, elapsed_ms);
}

void snes_netplay_log_peer_disconnect(uint32_t timeout_ms)
{
    RNetSessionStats st;
    uint64_t budget, now;
    const char *reason, *stall;
    if (!snes_netplay_active() || g_np.timing.termination_logged) return;
    if (!timeout_ms) timeout_ms = 1500u;
    if (!snes_netplay_peer_disconnected(timeout_ms)) return;
    rnet_session_get_stats(g_np.session, &st);
    reason = np_diagnostic_disconnect_reason(&st);
    budget = st.peer_gone ? 0 : timeout_ms;
    if (!strcmp(reason, "initial_link_budget")) {
        budget = (uint64_t)timeout_ms * 60u;
        if (budget < 90000u) budget = 90000u;
    }
    now = np_diagnostic_clock_ms();
    stall = g_np_rollback ? snes_netplay_rb_stall_tag() : rnet_admit_stall_name(st.last_stall);
    g_np.timing.termination_logged = 1;
    fprintf(stderr,
            "snes_netplay: peer_disconnect_detail reason=%s timeout_ms=%u "
            "effective_budget_ms=%llu monotonic_ms=%llu session=%u slot=%d "
            "transport=%s sim=%u frames_finished=%u peer_rx_age_ms=%llu "
            "peer_gone=%d peer_gone_mask=%08x remote_wire=%u remote_lead=%d "
            "packets_rx=%u input_bundle_attempts=%u stall=%s "
            "session_age_ms=%llu pump_gap_ms=%llu pump_gap_max_ms=%llu "
            "last_slow_pump_gap_ms=%llu pump_duration_ms=%llu "
            "pump_duration_max_ms=%llu slow_operation=%.47s "
            "slow_operation_ms=%llu slow_operation_max_ms=%llu "
            "slow_operation_max_name=%.47s\n",
            reason, (unsigned)timeout_ms, (unsigned long long)budget,
            (unsigned long long)now, (unsigned)g_np.session_id, g_np.local_slot,
            snes_netplay_transport_name(), (unsigned)st.sim_tick,
            (unsigned)g_np.frames_finished,
            (unsigned long long)st.last_peer_rx_age_ms, st.peer_gone,
            (unsigned)st.peer_gone_mask, (unsigned)st.highest_remote_wire,
            st.remote_lead, (unsigned)st.packets_rx, (unsigned)st.input_bundle_sends,
            stall ? stall : "unknown",
            (unsigned long long)(now >= g_np.timing.session_started_ms
                                     ? now - g_np.timing.session_started_ms : 0),
            (unsigned long long)g_np.timing.gap_ms,
            (unsigned long long)g_np.timing.max_gap_ms,
            (unsigned long long)g_np.timing.last_slow_gap_ms,
            (unsigned long long)g_np.timing.duration_ms,
            (unsigned long long)g_np.timing.max_duration_ms,
            g_np.last_slow_operation[0] ? g_np.last_slow_operation : "none",
            (unsigned long long)g_np.timing.operation_ms,
            (unsigned long long)g_np.timing.max_operation_ms,
            g_np.max_slow_operation[0] ? g_np.max_slow_operation : "none");
    fflush(stderr); /* Preserve the final observation before session teardown. */
}

/* Rollback resolves each seat's row itself (wire row or hold-last invent) and
 * hands the result back here, so snes_netplay_published_inputs() reads the
 * same way in both modes and games need no change. */
static void np_rb_publish(uint32_t tick, const uint16_t *buttons, int slots)
{
    (void)tick;
    np_apply_published(buttons, slots);
}

static void np_rb_apply_sync(const uint8_t in[2])
{
    if (g_apply_sync_bytes)
        g_apply_sync_bytes(in);
}

static void np_rollback_try_start(void)
{
#if defined(SNESRECOMP_NET_ROLLBACK)
    SnesNetplayRbBindings b;

    if(g_profiles.pending)return;

    g_np_rollback = 0;
    if (!snes_netplay_rb_enabled())
        return;
    memset(&b, 0, sizeof(b));
    b.session = &g_np.session;
    b.local_slot = &g_np.local_slot;
    b.slot_count = &g_np.slot_count;
    b.input_delay = &g_np.input_delay;
    b.input_prediction = &g_np.input_prediction;
    b.force_turn = 0;
    b.publish = &np_rb_publish;
    b.apply_sync_bytes = &np_rb_apply_sync;
    snes_netplay_rb_bind(&b);
    if (snes_netplay_rb_start()) {
        g_np_rollback = 1;
    } else {
        fprintf(stderr,
                "snes_netplay: rollback host failed to start — "
                "falling back to delay-sync for this session\n");
        snes_netplay_rb_bind(NULL);
    }
#else
    /* Not built with rollback: delay-sync is the only admit path. */
    g_np_rollback = 0;
#endif
}
static int g_return_to_lobby;
static uint32_t g_connect_wait_started_ms;
static FILE *g_diag_file;
static int g_diag_file_session;
static uint32_t g_diag_last_write_ms;
static int g_diag_mkdir_done;
static int g_diag_summary_written;

void snes_netplay_request_return_to_lobby(void) { g_return_to_lobby = 1; }
int  snes_netplay_return_to_lobby_requested(void) { return g_return_to_lobby; }
void snes_netplay_clear_return_to_lobby(void) { g_return_to_lobby = 0; }

void snes_netplay_connect_wait_reset(void)
{
    g_connect_wait_started_ms = 0;
}

int snes_netplay_connect_timed_out(uint32_t timeout_ms)
{
    uint32_t now;
    if (!timeout_ms || !snes_netplay_active())
        return 0;
    if (snes_netplay_is_running()) {
        g_connect_wait_started_ms = 0;
        return 0;
    }
    now = SDL_GetTicks();
    if (!g_connect_wait_started_ms)
        g_connect_wait_started_ms = now ? now : 1u;
    return (uint32_t)(now - g_connect_wait_started_ms) >= timeout_ms;
}

static void encode_pad(uint16_t buttons, RNetInputSample *out, rnet_u32 tick)
{
    memset(out, 0, sizeof(*out));
    out->tick = tick;
    out->size = SNES_NETPLAY_PAD_BYTES;
    out->bytes[0] = (rnet_u8)(buttons & 0xFFu);
    out->bytes[1] = (rnet_u8)((buttons >> 8) & 0xFFu);
    if (g_capture_sync_bytes)
        g_capture_sync_bytes(&out->bytes[2]);
    out->valid = 1;
}

static void np_prime_after_hard_resync(void)
{
    RNetInputSample neutral;
    encode_pad(0, &neutral, 0);
    rnet_session_prime_delay_inputs(g_np.session, neutral.bytes, neutral.size);
}

static uint16_t decode_pad(const RNetInputSample *in)
{
    if (!in || !in->valid || in->size < 2)
        return 0;
    return (uint16_t)in->bytes[0] | ((uint16_t)in->bytes[1] << 8);
}

static void host_sample_local(rnet_u32 tick, RNetInputSample *out, void *ctx)
{
    NetplayState *st = (NetplayState *)ctx;
    uint16_t buttons = st->staged_valid ? st->staged_buttons : 0;
    encode_pad(buttons, out, tick);
}

static void host_publish(rnet_u32 tick, const RNetInputSample *by_slot, int slots, void *ctx)
{
    NetplayState *st = (NetplayState *)ctx;
    uint16_t buttons[SNES_NETPLAY_MAX_SLOTS];
    int i;
    int n = slots;
    (void)tick;
    (void)st;
    st->host_sync_valid = 0;
    if (!by_slot || slots <= 0) {
        np_apply_published(NULL, 0);
        return;
    }
    if (n > SNES_NETPLAY_MAX_SLOTS) n = SNES_NETPLAY_MAX_SLOTS;
    for (i = 0; i < n; ++i)
        buttons[i] = decode_pad(&by_slot[i]) & SNES_INPUT_SEAT_MASK;
    np_apply_published(buttons, n);
    /* Slot 0 carries the authoritative game-defined sync bytes. */
    if (by_slot[0].valid && by_slot[0].size >= 4) {
        st->host_sync[0] = by_slot[0].bytes[2];
        st->host_sync[1] = by_slot[0].bytes[3];
        st->host_sync_valid = 1;
    }
}

void snes_netplay_apply_host_sync(void)
{
    if (!snes_netplay_active() || !g_np.host_sync_valid || !g_apply_sync_bytes)
        return;
    g_apply_sync_bytes(g_np.host_sync);
}

#if defined(SNES_HAS_LOBBY_CLIENT) && defined(RNET_ENABLE_ICE)
static void host_on_signal(const RNetSignal *msg, void *ctx)
{
    (void)ctx;
    if (!msg) return;
    (void)snes_lobby_send_signal((int)msg->type, (int)msg->flag, msg->text);
}

static void drain_lobby_signals(void)
{
    int type = 0, flag = 0;
    char text[2048];
    if (!g_np.session) return;
    while (snes_lobby_poll_signal(&type, &flag, text, sizeof(text))) {
        RNetSignal sig;
        memset(&sig, 0, sizeof(sig));
        /* Peers emit LOCAL_*; push_signal expects REMOTE_* for SDP/candidates. */
        if (type == (int)RNET_SIGNAL_LOCAL_SDP)
            type = (int)RNET_SIGNAL_REMOTE_SDP;
        else if (type == (int)RNET_SIGNAL_LOCAL_CANDIDATE)
            type = (int)RNET_SIGNAL_REMOTE_CANDIDATE;
        sig.type = (RNetSignalType)type;
        sig.flag = (rnet_u8)(flag & 0xFF);
        strncpy(sig.text, text, sizeof(sig.text) - 1);
        rnet_session_push_signal(g_np.session, &sig);
    }
}
#else
static void drain_lobby_signals(void) {}
#endif

static int resolve_use_ice(const SnesNetplayConfig *cfg)
{
    int in_motk_room = 0;

    if (cfg->transport == 2) return 0; /* force LAN */
    /* Host relay over ICE: the agents are adopted, not negotiated here. */
    if (cfg->transport_ice_hub) return 0;
    /* Host relay (2026-10-01): the server launched transport "host" -- the
     * host binds its advertised port and every guest dials it. That is the
     * LAN transport (accept-first / hub), chosen by the server after each
     * guest proved the path, so neither ICE nor the relay applies. */
    if (cfg->transport_host) return 0;

    /* The lobby server owns the transport, and when it allocates a UDP input
     * relay it says so: op:"launch" carries relay_endpoint, both endpoints are
     * rewritten to it, and match caps set force_input_relay (see
     * using_server_input_relay / fill_peer_bind_from_join in the lobby client).
     * Honour that assignment.
     *
     * Choosing p2p ICE anyway is not a harmless preference. The relay is the
     * only transport that carries more than two participants -- the session
     * holds exactly one ICE agent -- and the only place "the gallery is
     * read-only" can be enforced against a patched client, because the relay
     * drops a spectator's packets itself. Taking ICE instead put three agents
     * on one broadcast signalling channel, where the spectator's offer read as
     * a peer ICE restart and destroyed the two players' established link. */
    if (cfg->force_input_relay) return 0;
#if defined(SNES_HAS_LOBBY_CLIENT)
    in_motk_room = snes_lobby_connected() && snes_lobby_in_lobby();
#endif

#if defined(RNET_ENABLE_ICE) && defined(SNES_HAS_LOBBY_CLIENT)
    if (cfg->transport == 1) {
        if (!in_motk_room) {
            fprintf(stderr,
                    "snes_netplay: ICE requested but MotK lobby not connected\n");
            return -1;
        }
        return 1;
    }
    /* Auto: a hosted MotK room the server did NOT put on the relay uses ICE
     * (the relay assignment is honoured above). Do not demote to LAN when the
     * lobby rewrites 0.0.0.0 binds to a private TCP peer IP (often wrong —
     * e.g. router .1). LAN file-registry (no MotK seat) stays on LAN UDP. */
    if (in_motk_room)
        return 1;
    return 0;
#else
    {
        int online_requested = cfg->transport == 1 ||
                               (cfg->transport == 0 && in_motk_room);
        if (online_requested) {
            fprintf(stderr,
                    "snes_netplay: hosted lobby requires ICE, but ICE is not "
                    "available in this build (configure with "
                    "SNESRECOMP_NET_ICE=ON)\n");
            return -1;
        }
    }
    return 0;
#endif
}

int snes_netplay_rollback_active(void)
{
    return g_np_rollback && g_np.active;
}

int snes_netplay_quiesced(void)
{
    return snes_netplay_rollback_active() && snes_netplay_rb_quiesced();
}

int snes_netplay_draining(void)
{
    return snes_netplay_rollback_active() && snes_netplay_rb_draining();
}

const char *snes_netplay_refusal(void)
{
    if(g_profiles.refusal)return g_profiles.refusal;
    return snes_netplay_rollback_active() ? snes_netplay_rb_refusal() : NULL;
}

int snes_netplay_active(void)
{
    return g_np.active && g_np.session != NULL;
}

int snes_netplay_is_running(void)
{
    return snes_netplay_active() && rnet_session_is_running(g_np.session);
}

const char *snes_netplay_transport_name(void)
{
    if (!snes_netplay_active()) return "none";
    if (g_np.use_ice) return "ice";
    if (g_np.ice_hub) return "ice_hub";
    /* "lan" and "relay" are the same UDP transport; they are not the same
     * thing to read in a log when a match misbehaves. */
    return g_np.force_input_relay ? "relay" : "lan";
}

int snes_netplay_ice_failed(void)
{
#if defined(RNET_ENABLE_ICE)
    if (!snes_netplay_active() || !g_np.use_ice)
        return 0;
    return rnet_session_ice_state(g_np.session) == RNET_ICE_STATE_FAILED;
#else
    return 0;
#endif
}

int snes_netplay_local_slot(void)
{
    return snes_netplay_active() ? g_np.local_slot : -1;
}

int snes_netplay_is_spectator(void)
{
    return (snes_netplay_active() && g_np.spectator) ? 1 : 0;
}

int snes_netplay_input_player(void)
{
    return snes_netplay_active() ? g_np.input_player : 0;
}

uint32_t snes_netplay_sim_tick(void)
{
    if (!snes_netplay_active()) return 0;
    if (g_np_rollback) return snes_netplay_rb_sim_tick();
    return rnet_session_sim_tick(g_np.session);
}

uint32_t snes_netplay_frames_finished(void)
{
    return snes_netplay_active() ? g_np.frames_finished : 0;
}

void snes_netplay_stage_local(uint16_t buttons)
{
    buttons &= SNES_INPUT_SEAT_MASK;
    /* While the synchronized menu is up -- including the few ticks every
     * peer still runs to reach the pause tick -- menu navigation must not
     * become game input. */
    if (snes_netplay_active() && g_np.menu)
        buttons = 0;
    if (g_np_rollback) {
        snes_netplay_rb_stage_local(buttons);
        g_np.staged_buttons = buttons;
        g_np.staged_valid = 1;
        return;
    }
    if (snes_netplay_active() && rnet_session_is_running(g_np.session)) {
        uint32_t t = rnet_session_sim_tick(g_np.session);
        if (g_np.latched_for_tick && g_np.latched_sim_tick == t)
            return;
        g_np.staged_buttons = buttons;
        g_np.staged_valid = 1;
        g_np.latched_for_tick = 1;
        g_np.latched_sim_tick = t;
        return;
    }
    g_np.staged_buttons = buttons;
    g_np.staged_valid = 1;
}

int snes_netplay_needs_local_sample(void)
{
    if (!snes_netplay_active()) return 0;
    /* Rollback re-reads the live pad on every admit attempt: a stalled tick
     * that later admits must carry the player's current input, not the pad
     * they were holding when the stall began. */
    if (g_np_rollback) return 1;
    if (!rnet_session_is_running(g_np.session)) return 1;
    {
        uint32_t t = rnet_session_sim_tick(g_np.session);
        return !(g_np.latched_for_tick && g_np.latched_sim_tick == t);
    }
}

int snes_netplay_input_desync(uint32_t *tick, uint32_t *local_hash, uint32_t *remote_hash)
{
    if (!snes_netplay_active()) return 0;
    return rnet_session_input_desync(g_np.session, tick, local_hash, remote_hash);
}

int snes_netplay_peer_disconnected(uint32_t timeout_ms)
{
    if (!snes_netplay_active()) return 0;
    if (timeout_ms == 0) timeout_ms = 1500u;
    return rnet_session_peer_disconnected(g_np.session, (rnet_u64)timeout_ms);
}

uint32_t snes_netplay_published_inputs(void)
{
    return SnesInputPackSeat(g_np.published[0], 0) | SnesInputPackSeat(g_np.published[1], 1);
}

int snes_netplay_slot_count(void)
{
    return snes_netplay_active() && g_np.slot_count > 0 ? g_np.slot_count : 2;
}

uint32_t snes_netplay_active_mask(void)
{
    return 3u << 30;
}

int snes_netplay_start(const SnesNetplayConfig *cfg)
{
    RNetConfig rcfg;
    RNetHostVTable host;
    int use_ice;
    int in_player;

    if (!cfg || !cfg->enabled) return -1;
    if (g_np.session) snes_netplay_shutdown();
    snes_netplay_connect_wait_reset();
    /* Settled session mode (config default rollback; lobby launch and
     * SNES_NET_MODE already folded in by the callers/apply_env). */
    snes_netplay_rb_set_default(cfg->rollback);

    rnet_config_init_defaults(&rcfg);
    {
        int seats = cfg->slot_count > 0 ? cfg->slot_count : 2;
        int slot;
        if (seats < 2) seats = 2;
        if (seats > SNES_NETPLAY_MAX_SLOTS) seats = SNES_NETPLAY_MAX_SLOTS;
        /* Seats past the second only exist behind a multitap. Refusing to
         * open a wider session than the machine can route is the "abort
         * rather than silently degrade" rule: a peer that quietly ran two
         * seats while the other ran five would desync on input, not on
         * anything that names itself. */
        if (seats > 2 && RtlPlayerCount() < seats) {
            fprintf(stderr,
                    "snes_netplay: %d seats requested but the port "
                    "configuration reaches only %d — enable a multitap "
                    "(SNES_MULTITAP / RtlSetMultitap) on every peer\n",
                    seats, RtlPlayerCount());
            return -1;
        }
        rcfg.slot_count = (rnet_u8)seats;
        if (cfg->spectator) {
            /* No seat. local_slot == slot_count is the observer sentinel:
             * every "is this my seat?" test in the session and the rollback
             * answers no, so this build resolves every slot from the wire and
             * contributes to none.
             *
             * The wire id is a DIFFERENT number -- a slot in the relay's
             * namespace, above its player count, which is what makes the relay
             * refuse to forward anything sent from here. Clamping it into a
             * player slot would be the one failure that desyncs a live match,
             * so a spectator without one refuses to start. */
            if (cfg->spectator_wire_slot <= 0 ||
                cfg->spectator_wire_slot < seats ||
                cfg->spectator_wire_slot > 0xff) {
                fprintf(stderr,
                        "snes_netplay: spectator without a usable relay slot "
                        "(%d, seats=%d) — refusing to start\n",
                        cfg->spectator_wire_slot, seats);
                return -1;
            }
            rcfg.local_slot = (rnet_u8)seats;
            rcfg.wire_slot = (rnet_u8)cfg->spectator_wire_slot;
        } else {
            slot = cfg->local_slot < 0 ? 0 : cfg->local_slot;
            if (slot >= seats) slot = seats - 1;
            rcfg.local_slot = (rnet_u8)slot;
        }
    }
    rcfg.input_delay = (rnet_u8)(cfg->input_delay < 0 ? 0
                                : (cfg->input_delay > 20 ? 20 : cfg->input_delay));
    rcfg.session_id = cfg->session_id ? cfg->session_id : 1u;

    /* Host resolves auto (-1) before start; accept only 0/1 here. */
    in_player = (cfg->input_player == 1) ? 1 : 0;

    use_ice = resolve_use_ice(cfg);
    if (use_ice < 0)
        return -4;

    /* A spectator has no route over ICE, and must say so rather than show it.
     *
     * The session owns exactly one ICE agent, and in a p2p match both players
     * spend theirs on each other. A third participant therefore negotiates
     * with nobody: it stalls the full 5s host/STUN timeout, tries a TURN
     * fallback against no peer, and renders a black window the whole time --
     * a failure that looks, to the person watching it, like the game is
     * broken. Only the lobby server's UDP input relay carries a third
     * participant, so without one there is nothing to spectate over.
     *
     * Refusing here is the same rule as the missing-relay-slot check above:
     * abort rather than silently degrade. The players are unaffected. */
    if (cfg->spectator && use_ice) {
        fprintf(stderr,
                "snes_netplay: spectating needs the lobby server's UDP input "
                "relay, but this match was launched peer-to-peer (no "
                "relay_endpoint) — refusing to start rather than showing a "
                "black screen\n");
        return -5;
    }

    memset(&host, 0, sizeof(host));
    host.sample_local = host_sample_local;
    host.publish = host_publish;
    host.ctx = &g_np;
#if defined(SNES_HAS_LOBBY_CLIENT) && defined(RNET_ENABLE_ICE)
    if (use_ice)
        host.on_signal = host_on_signal;
#endif

    g_np.session = rnet_session_create(&rcfg, &host);
    if (!g_np.session) return -2;
    g_profiles.pending=g_profiles.qualification!=0;g_profiles.refusal=NULL;
    g_profiles.started_ms=(uint32_t)np_diagnostic_clock_ms();
    if(g_profiles.pending) {
        RNetProfileCaps caps={g_profiles.cpu,g_profiles.backends,g_profiles.profiles,g_profiles.architecture};
        if(rnet_session_profiles_begin(g_np.session,g_profiles.qualification,&caps)!=0) {
            rnet_session_destroy(g_np.session);g_np.session=NULL;return -2;
        }
    }
    np_diagnostic_reset(&g_np.timing, np_diagnostic_clock_ms());
    g_np.last_slow_operation[0] = '\0';
    g_np.max_slow_operation[0] = '\0';

    if (use_ice) {
#if defined(RNET_ENABLE_ICE)
        RNetIceConfig ice;
        RNetIpv4Address addrs[8];
        int naddr;
        const char *env_turn_host = getenv("SNES_NET_TURN_HOST");
        const char *env_turn_user = getenv("SNES_NET_TURN_USER");
        const char *env_turn_pass = getenv("SNES_NET_TURN_PASS");
        const char *env_stun = getenv("SNES_NET_STUN_HOST");

        g_np.ice_has_turn = 0;
        g_np.ice_stun_host[0] = '\0';
        g_np.ice_turn_host[0] = '\0';
        g_np.ice_turn_user[0] = '\0';
        g_np.ice_turn_pass[0] = '\0';
        g_np.ice_bind_addr[0] = '\0';

        rnet_ice_config_init_defaults(&ice);
        /* A spectator is never the offerer: its sentinel slot is not 0, so
         * this already answers no. Stated rather than left to arithmetic. */
        ice.controlling = (!cfg->spectator && rcfg.local_slot == 0) ? 1u : 0u;

        /* Prefer a concrete LAN IPv4 for host candidates (not 0.0.0.0). */
        naddr = rnet_ipv4_enumerate(addrs, sizeof(addrs) / sizeof(addrs[0]));
        if (naddr > 0 && addrs[0].address[0]) {
            snprintf(g_np.ice_bind_addr, sizeof(g_np.ice_bind_addr), "%s",
                     addrs[0].address);
            ice.bind_address = g_np.ice_bind_addr;
        }

#if defined(SNES_HAS_LOBBY_CLIENT)
        /* Refresh lobby Coturn mint; pump briefly so welcome prefetch can land. */
        if (snes_lobby_connected()) {
            int i;
            (void)snes_lobby_request_turn_credentials();
            for (i = 0; i < 50; ++i) {
                const SnesLobbyTurnCredentials *tc = snes_lobby_turn_credentials();
                if (tc && tc->valid)
                    break;
                snes_lobby_pump();
                SDL_Delay(10);
            }
        }
        {
            const SnesLobbyTurnCredentials *tc = snes_lobby_turn_credentials();
            if (tc && tc->valid) {
                if (tc->stun_host[0]) {
                    snprintf(g_np.ice_stun_host, sizeof(g_np.ice_stun_host),
                             "%s", tc->stun_host);
                    ice.stun_host = g_np.ice_stun_host;
                    ice.stun_port = (rnet_u16)(tc->stun_port > 0 ? tc->stun_port
                                                                  : 3478);
                }
                snprintf(g_np.ice_turn_host, sizeof(g_np.ice_turn_host), "%s",
                         tc->turn_host);
                snprintf(g_np.ice_turn_user, sizeof(g_np.ice_turn_user), "%s",
                         tc->username);
                snprintf(g_np.ice_turn_pass, sizeof(g_np.ice_turn_pass), "%s",
                         tc->password);
                ice.turn_host = g_np.ice_turn_host;
                ice.turn_user = g_np.ice_turn_user;
                ice.turn_pass = g_np.ice_turn_pass;
                ice.turn_port = (rnet_u16)(tc->turn_port > 0 ? tc->turn_port
                                                              : 3478);
                g_np.ice_has_turn = 1;
            }
        }
#endif
        /* Env overrides win (dev / private Coturn without lobby mint). */
        if (env_stun && env_stun[0]) {
            snprintf(g_np.ice_stun_host, sizeof(g_np.ice_stun_host), "%s",
                     env_stun);
            ice.stun_host = g_np.ice_stun_host;
            ice.stun_port = (rnet_u16)env_u("SNES_NET_STUN_PORT", ice.stun_port
                                                                     ? ice.stun_port
                                                                     : 3478);
        }
        if (env_turn_host && env_turn_host[0] && env_turn_user &&
            env_turn_user[0] && env_turn_pass && env_turn_pass[0]) {
            snprintf(g_np.ice_turn_host, sizeof(g_np.ice_turn_host), "%s",
                     env_turn_host);
            snprintf(g_np.ice_turn_user, sizeof(g_np.ice_turn_user), "%s",
                     env_turn_user);
            snprintf(g_np.ice_turn_pass, sizeof(g_np.ice_turn_pass), "%s",
                     env_turn_pass);
            ice.turn_host = g_np.ice_turn_host;
            ice.turn_user = g_np.ice_turn_user;
            ice.turn_pass = g_np.ice_turn_pass;
            ice.turn_port = (rnet_u16)env_u("SNES_NET_TURN_PORT", 3478);
            g_np.ice_has_turn = 1;
        }

        if (!g_np.ice_stun_host[0] && ice.stun_host && ice.stun_host[0]) {
            snprintf(g_np.ice_stun_host, sizeof(g_np.ice_stun_host), "%s",
                     ice.stun_host);
        }
        g_np.ice_stun_port = ice.stun_port ? (unsigned)ice.stun_port : 19302u;
        g_np.ice_turn_port = ice.turn_port ? (unsigned)ice.turn_port : 0u;

        if (g_np.ice_has_turn) {
            fprintf(stderr,
                    "snes_netplay: ICE stun=%s:%u turn=%s:%u user=%s bind=%s\n",
                    ice.stun_host ? ice.stun_host : "(default)",
                    (unsigned)ice.stun_port,
                    ice.turn_host, (unsigned)ice.turn_port, ice.turn_user,
                    ice.bind_address ? ice.bind_address : "(any)");
        } else {
            fprintf(stderr,
                    "snes_netplay: ICE STUN-only (no TURN) stun=%s:%u "
                    "bind=%s — remote NAT may hang after a few frames; "
                    "configure Coturn on the lobby or SNES_NET_TURN_*\n",
                    ice.stun_host ? ice.stun_host : "(default)",
                    (unsigned)ice.stun_port,
                    ice.bind_address ? ice.bind_address : "(any)");
        }

        {
            int force_turn = cfg->force_turn ? 1 : 0;
#if defined(SNESRECOMP_NET_FORCE_TURN)
            force_turn = 1;
#endif
            {
                const char *ft = getenv("SNES_NET_FORCE_TURN");
                if (ft && ft[0] && ft[0] != '0')
                    force_turn = 1;
            }
            if (force_turn && !g_np.ice_has_turn) {
                fprintf(stderr,
                        "snes_netplay: FORCE_TURN requires Coturn credentials "
                        "(lobby get_turn_credentials or SNES_NET_TURN_*)\n");
                rnet_session_destroy(g_np.session);
                g_np.session = NULL;
                return -4;
            }
            if (force_turn) {
                ice.force_relay = 1;
                fprintf(stderr,
                        "snes_netplay: FORCE_TURN — ICE will use relay-only "
                        "candidates (host match_caps / all peers)\n");
            }
        }

        if (rnet_session_start_ice(g_np.session, &ice) != 0) {
            fprintf(stderr,
                    "snes_netplay: start_ice failed; refusing unsafe LAN "
                    "fallback for an online lobby\n");
            rnet_session_destroy(g_np.session);
            g_np.session = NULL;
            return -4;
        }
#else
        fprintf(stderr, "snes_netplay: ICE requested but not built\n");
        rnet_session_destroy(g_np.session);
        g_np.session = NULL;
        return -4;
#endif
    }

    if (cfg->transport_ice_hub) {
        /* The lobby's waiting room already connected these agents (recomp-net
         * host_ice.h); adopt them rather than bind or dial anything. Before
         * this the launch fell through to LAN with an empty bind and peer, so
         * both peers waited on nothing behind a black screen. Session slots
         * are SEAT-mapped here (snes_host_lobby.c), so a guest's lobby seat is
         * its session slot and the hub must be session slot 0. */
        int rc = -1;
        const char *why = "ice_hub: this build has no ICE lobby support";
#if defined(SNES_HAS_LOBBY_CLIENT) && defined(RNET_ENABLE_ICE)
        if (rcfg.local_slot == 0) {
            RNetLobbyIceSeat seat[RNET_MAX_SLOTS];
            RNetIceAdoptSeat adopt[RNET_MAX_SLOTS];
            int n = rnet_lobby_ice_take_hub(seat, RNET_MAX_SLOTS), k;
            why = "ice_hub: no connected agents to take";
            if (n == (int)rcfg.slot_count - 1) {
                for (k = 0; k < n; k++) {
                    adopt[k].slot = seat[k].lobby_slot;
                    adopt[k].agent = seat[k].agent;
                }
                rc = rnet_session_start_ice_hub_adopt(g_np.session, adopt, n);
                why = "ice_hub: the agents do not match the seated guests";
            }
            if (rc != 0) {
                for (k = 0; k < n; k++)
                    rnet_host_ice_destroy_agent(seat[k].agent);
            }
        } else {
            RNetIceAgent *agent = rnet_lobby_ice_take_guest_agent();
            why = "ice_hub: no connected agent to the host";
            if (agent) {
                rc = rnet_session_adopt_ice_agent(g_np.session, agent);
                if (rc != 0) rnet_host_ice_destroy_agent(agent);
            }
        }
        if (rc != 0 && rnet_lobby_ice_launch_error()[0])
            why = rnet_lobby_ice_launch_error();
#endif
        if (rc != 0) {
            fprintf(stderr, "snes_netplay: %s (slot %u of %u)\n", why,
                    (unsigned)rcfg.local_slot, (unsigned)rcfg.slot_count);
            rnet_session_destroy(g_np.session);
            g_np.session = NULL;
            return -3;
        }
    } else if (!use_ice) {
        /* Host relay with 3+ seats: the host is the hub (recomp-net fans the
         * guests' rows out); every guest dials it. Two seats stay the plain
         * pair (host accept-first); four-seat LAN rooms use the same hub. */
        const int peer_empty = !cfg->peer_hostport || !cfg->peer_hostport[0];
        const int use_hub = cfg->transport_host && rcfg.local_slot == 0 &&
                            rcfg.slot_count >= 3 && peer_empty;
        const int rc = use_hub
            ? rnet_session_start_lan_hub(g_np.session, cfg->bind_hostport)
            : rnet_session_start_lan(g_np.session, cfg->bind_hostport, cfg->peer_hostport);
        if (rc != 0) {
            rnet_session_destroy(g_np.session);
            g_np.session = NULL;
            return -3;
        }
    }

    g_np.active = 1;
    g_np.slot_count = (int)rcfg.slot_count;
    g_np.local_slot = (int)rcfg.local_slot;
    g_np.spectator = cfg->spectator ? 1 : 0;
    g_np.input_player = in_player;
    g_np.staged_valid = 0;
    g_np.needs_advance = 0;
    g_np.latched_for_tick = 0;
    g_np.latched_sim_tick = 0;
    g_np.host_sync_valid = 0;
    g_np.host_sync[0] = g_np.host_sync[1] = 0;
    memset(g_np.published, 0, sizeof(g_np.published));
    g_np.use_ice = use_ice;
    g_np.ice_hub = cfg->transport_ice_hub ? 1 : 0;
    g_np.sram_sync_sent = 0;
    g_np.sram_sync_done = 0;
    g_np.host_sram_applied = 0;
    g_np.xfer = NP_XFER_NONE;
    g_np.xfer_slot = 0;
    g_np.load_applied_local = 0;
    g_np.load_cooldown_until_ms = 0;
    g_np.input_delay = (int)rcfg.input_delay;
    /* Session-settled invent runway. Clamp to the engine's accepted band so
     * a malformed lobby value cannot disable prediction outright. */
    g_np.input_prediction = cfg->input_prediction;
    if (g_np.input_prediction && g_np.input_prediction < 2)
        g_np.input_prediction = 2;
    if (g_np.input_prediction > 32)
        g_np.input_prediction = 32;
    g_np.force_input_relay = cfg->force_input_relay ? 1 : 0;
    g_np.session_id = rcfg.session_id;
    g_np.is_host = (g_np.local_slot == 0) ? 1 : 0;
    snprintf(g_np.bind_hostport, sizeof(g_np.bind_hostport), "%s",
             cfg->bind_hostport);
    snprintf(g_np.peer_hostport, sizeof(g_np.peer_hostport), "%s",
             cfg->peer_hostport);
    g_np.lobby_server[0] = '\0';
    g_np.lobby_id[0] = '\0';
#if defined(SNES_HAS_LOBBY_CLIENT)
    if (use_ice && snes_lobby_connected() && snes_lobby_in_lobby()) {
        const char *url = snes_lobby_url();
        const SnesLobbyJoinInfo *ji = snes_lobby_join_info();
        snprintf(g_np.match_mode, sizeof(g_np.match_mode), "hosted_lobby");
        snprintf(g_np.lobby_server, sizeof(g_np.lobby_server), "%s",
                 (url && url[0]) ? url : snes_lobby_default_url());
        if (ji && ji->lobby_id[0])
            snprintf(g_np.lobby_id, sizeof(g_np.lobby_id), "%s", ji->lobby_id);
        g_np.is_host = snes_lobby_is_host() ? 1 : 0;
    } else
#endif
    {
        snprintf(g_np.match_mode, sizeof(g_np.match_mode), "direct_ip");
    }
    g_np.frames_finished = 0;
    g_np.diag_session++;
    g_diag_summary_written = 0;
    if (g_diag_file) {
        fclose(g_diag_file);
        g_diag_file = NULL;
    }
    g_diag_file_session = 0;
    g_diag_last_write_ms = 0;

    if (g_np.spectator)
        fprintf(stderr,
                "snes_netplay: SPECTATING - simulating %d seat(s) from the "
                "wire, relay slot %u, contributing no input\n",
                g_np.slot_count, (unsigned)rcfg.wire_slot);

    snprintf(g_np.previous_save_root,sizeof(g_np.previous_save_root),"%s",RtlSaveRoot());
    snprintf(g_np.previous_save_context,sizeof(g_np.previous_save_context),"%s",RtlSaveContextRoot());
    /* Guest scope derives from this app/replay, never a global saves folder. */
    if (g_np.local_slot != 0) {
        char sandbox[RTL_SAVE_PATH_MAX];
        snprintf(sandbox,sizeof(sandbox),"%s/netplay",RtlSaveContextRoot());
        if(!RtlSetSaveContextRoot(sandbox))return -1;
        RtlEnsureSaveDir();
        g_np.guest_sandbox = 1;
        fprintf(stderr, "snes_netplay: guest save root -> %s\n", RtlSaveRoot());
    } else {
        g_np.guest_sandbox = 0;
    }

    /* Frame-locked SPC drain starts from a clean accumulator on both peers. */
    RtlNetplayAudioReset();

    np_rollback_try_start();

    fprintf(stderr,
            "snes_netplay: started transport=%s slot=%d input_player=%d session=%u "
            "delay=%u force_input_relay=%d bind=%s peer=%s\n",
            snes_netplay_transport_name(), g_np.local_slot, g_np.input_player,
            (unsigned)rcfg.session_id, (unsigned)rcfg.input_delay,
            g_np.force_input_relay, cfg->bind_hostport,
            /* Lobby peer rewrite is unused for ICE (candidates via WS). */
            use_ice ? "(ice)" : cfg->peer_hostport);
    return 0;
}

void snes_netplay_shutdown(void)
{
    snes_netplay_rb_shutdown();
#if defined(SNESRECOMP_NET_ROLLBACK)
    snes_netplay_rb_bind(NULL);
#endif
    g_np_rollback = 0;
    if (g_diag_file) {
        fclose(g_diag_file);
        g_diag_file = NULL;
    }
    g_diag_file_session = 0;
    g_diag_summary_written = 0;
    g_diag_last_write_ms = 0;
    if (g_np.session) {
        (void)rnet_session_send_bye(g_np.session);
        rnet_session_destroy(g_np.session);
        g_np.session = NULL;
    }
    if (g_np.guest_sandbox) {
        /* Flush host-synced mirror into the sandbox only. Then switch back to
         * personal saves/ and restore offline SRAM into RAM. RtlReadSram is a
         * no-op when saves/save.srm is missing — without clearing first, host
         * bytes would remain in g_sram and the game's post-shutdown
         * RtlWriteSram() would leak them into personal storage. */
        if(!s_write_allowed || s_write_allowed())RtlWriteSram();
        RtlSetSaveContextRoot(g_np.previous_save_context);
        RtlSetSaveRoot(g_np.previous_save_root);
        if (g_sram && g_sram_size > 0)
            memset(g_sram, 0, (size_t)g_sram_size);
        if(!s_read_allowed || s_read_allowed())RtlReadSram();
        fprintf(stderr, "snes_netplay: guest restored personal save root -> %s\n",
                RtlSaveRoot());
    }
    free(g_np.menu_blob);
    memset(&g_np, 0, sizeof(g_np));
    snes_netplay_connect_wait_reset();
}

static int np_read_slot_file(int slot, uint8_t **out, size_t *out_size);

static int np_xfer_busy(void)
{
    if (g_np.menu || g_np.xfer != NP_XFER_NONE)
        return 1;
    return rnet_session_state_busy(g_np.session) ||
           rnet_session_state_take_ready(g_np.session, NULL, NULL, NULL, NULL);
}

static int np_load_cooldown_active(void)
{
    uint32_t now;
    if (!g_np.load_cooldown_until_ms)
        return 0;
    now = SDL_GetTicks();
    if ((int32_t)(now - g_np.load_cooldown_until_ms) >= 0) {
        g_np.load_cooldown_until_ms = 0;
        return 0;
    }
    return 1;
}

static int np_slot_crc(int slot, rnet_u32 *size_out, rnet_u32 *crc_out)
{
    uint8_t *buf = NULL;
    size_t n = 0;
    if (np_read_slot_file(slot, &buf, &n) != 0 || !buf || n == 0)
        return 0;
    if (size_out)
        *size_out = (rnet_u32)n;
    if (crc_out)
        *crc_out = rnet_checksum(buf, n);
    free(buf);
    return 1;
}

static int np_apply_slot_file(int slot)
{
    uint8_t *buf = NULL;
    size_t n = 0;
    int ok;
    if (np_read_slot_file(slot, &buf, &n) != 0 || !buf) {
        fprintf(stderr, "snes_netplay: load slot=%d — local file missing\n", slot);
        return 0;
    }
    ok = RtlLoadSnapshotFromMemory(buf, n) ? 1 : 0;
    if (!ok)
        fprintf(stderr, "snes_netplay: load slot=%d — apply failed (%zu bytes)\n",
                slot, n);
    free(buf);
    return ok;
}

static void np_commit_load_sync(void)
{
    rnet_session_hard_resync(g_np.session);
    /* A new wire epoch needs a new rollback history rooted at the state
     * just loaded, as the synchronized slot browser already does. */
    if (g_np_rollback && !snes_netplay_rb_start()) {
        snes_netplay_request_return_to_lobby();
        return;
    }
    np_prime_after_hard_resync();
    RtlNetplayAudioReset();
    g_np.needs_advance = 0;
    g_np.latched_for_tick = 0;
    g_np.staged_valid = 0;
    g_np.load_applied_local = 0;
    g_np.xfer = NP_XFER_NONE;
    g_np.load_cooldown_until_ms = SDL_GetTicks() + NP_LOAD_COOLDOWN_MS;
    if (!g_np.load_cooldown_until_ms)
        g_np.load_cooldown_until_ms = 1;
    fprintf(stderr, "snes_netplay: load sync committed (hard_resync)\n");
}

static void np_enter_load_ready(int slot)
{
    g_np.xfer = NP_XFER_LOAD_READY;
    g_np.xfer_slot = slot;
    g_np.load_applied_local = 1;
    if (g_np.local_slot != 0)
        return;
    if (rnet_session_state_probe(g_np.session, RNET_STATE_OP_LOAD, (rnet_u8)slot, 0,
                                 NP_LOAD_READY_CRC) != 0) {
        fprintf(stderr, "snes_netplay: load ready probe failed — forcing resync\n");
        np_commit_load_sync();
        return;
    }
    fprintf(stderr, "snes_netplay: load slot=%d — waiting mutual ready\n", slot);
}

static int np_write_slot_file(int slot, const void *data, size_t size)
{
    char name[RTL_SAVE_PATH_MAX];
    FILE *f;
    RtlEnsureSaveDir();
    RtlSaveSlotPath(slot, name, sizeof(name));
    if (!name[0]) {
        fprintf(stderr, "snes_netplay: failed to write slot %d (path too long)\n", slot);
        return -1;
    }
    f = fopen(name, "wb");
    if (!f) {
        fprintf(stderr, "snes_netplay: failed to write %s\n", name);
        return -1;
    }
    if (fwrite(data, 1, size, f) != size) {
        fclose(f);
        fprintf(stderr, "snes_netplay: short write %s\n", name);
        return -1;
    }
    fclose(f);
    fprintf(stderr, "snes_netplay: wrote synced save %s (%zu bytes)\n", name, size);
    return 0;
}

static int np_read_slot_file(int slot, uint8_t **out, size_t *out_size)
{
    char name[RTL_SAVE_PATH_MAX];
    FILE *f;
    long sz;
    uint8_t *buf;
    RtlSaveSlotPath(slot, name, sizeof(name));
    if (!name[0]) return -1;
    f = fopen(name, "rb");
    if (!f) return -1;
    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        return -1;
    }
    sz = ftell(f);
    if (sz <= 0 || (size_t)sz > 8u * 1024u * 1024u - 8u) {
        fclose(f);
        return -1;
    }
    if (fseek(f, 0, SEEK_SET) != 0) {
        fclose(f);
        return -1;
    }
    buf = (uint8_t *)malloc((size_t)sz);
    if (!buf) {
        fclose(f);
        return -1;
    }
    if (fread(buf, 1, (size_t)sz, f) != (size_t)sz) {
        free(buf);
        fclose(f);
        return -1;
    }
    fclose(f);
    *out = buf;
    *out_size = (size_t)sz;
    return 0;
}

static void np_apply_sram_blob(const void *data, size_t size)
{
    if (!g_sram || g_sram_size <= 0 || !data || size == 0)
        return;
    size_t n = size < (size_t)g_sram_size ? size : (size_t)g_sram_size;
    memcpy(g_sram, data, n);
    if (n < (size_t)g_sram_size)
        memset(g_sram + n, 0, (size_t)g_sram_size - n);
    if(!s_write_allowed || s_write_allowed())RtlWriteSram(); /* host → main; guest → sandbox */
}

/* ── Synchronized pause menu ────────────────────────────────────────────
 *
 * The host drives it; every peer pauses on the SAME tick, sees the menu,
 * saves its OWN copy of a state, and checks that copy against the host's by
 * hash. Only a peer whose hash differs receives the host's bytes (and, for a
 * slot, its thumbnail). Guests keep their copies under saves/netplay/.
 *
 * Commands are size-0 probes on NP_CTL_SLOT with crc = cmd<<28 | arg. One
 * probe is open at a time; every guest replies once it has acted on the
 * command, and the host issues nothing new until all have.
 *
 *   HOLD(t)    every peer stops admitting at tick t (rollback: no prediction
 *              while held, so t is final once reached).
 *   SETTLE     answered once the peer stands at t. Only then does the host
 *              probe its state hash at t (a sized probe stalls admission, so
 *              it must not open while a guest is still approaching); the
 *              mismatched guests get the host's state.
 *   CURSOR(s)  guests mirror the host's selection.
 *   SAVE(s)    every peer writes slot s itself; a hash probe of the file
 *              follows, and mismatched guests get the host's file + thumb.
 *   LOAD(s)    after a hash probe (and transfer) of slot s, every peer
 *              applies its own verified copy.
 *   RESUME(r)  every peer releases the hold. r=1 (a state was replaced on
 *              some peer) restarts the input/rollback epoch instead, after
 *   RESYNC     which first has every peer clear its input rings. A peer that
 *              cleared them AFTER the others had primed the new epoch would
 *              erase those primed wires and wait on them forever, so nobody
 *              primes until everybody has cleared.
 */
#define NP_CTL_SLOT 255
#define NP_CTL(cmd, arg) (((rnet_u32)(cmd) << 28) | ((rnet_u32)(arg) & 0x0FFFFFFFu))
enum { NP_CMD_HOLD = 1, NP_CMD_SETTLE, NP_CMD_CURSOR, NP_CMD_SAVE, NP_CMD_LOAD, NP_CMD_RESUME,
       NP_CMD_RESYNC };
/* Non-HOLD arguments carry a sequence number above the 8-bit operand, so a
 * second SAVE of the same slot is not mistaken for a retransmit. */
#define NP_CMD_OPERAND(arg) ((arg) & 0xFFu)
/* Ticks past the input delay: beyond the rollback prediction window, so no
 * peer has simulated the hold tick when the command reaches it. */
#define NP_HOLD_MARGIN 16u
#define NP_MENU_TIMEOUT_MS 30000u
#define NP_SLOT_BLOB_MAGIC 0x54534E50u /* 'PNST': state size, state, thumb */

enum {
    NP_MENU_OFF = 0,
    NP_MENU_HOLD,        /* host: HOLD probe open */
    NP_MENU_APPROACH,    /* running to the hold tick */
    NP_MENU_SETTLE,      /* host: SETTLE probe open */
    NP_MENU_VERIFY,      /* pause-state hash probe open (host) / unanswered (guest) */
    NP_MENU_SYNC,        /* host state transfer to mismatched guests */
    NP_MENU_READY,       /* browsing */
    NP_MENU_CMD,         /* host: CURSOR/SAVE/LOAD/RESUME probe open */
    NP_MENU_FILE_VERIFY, /* host: slot hash probe open (SAVE/LOAD) */
    NP_MENU_FILE_XFER    /* host: slot transfer to mismatched guests */
};

static void np_menu_fail(const char *reason)
{
    fprintf(stderr, "snes_netplay: menu sync failed: %s\n", reason);
    snes_netplay_request_return_to_lobby();
    g_np.menu = NP_MENU_APPROACH; /* Fail closed: never resume split state. */
    g_np.menu_reset_epoch = 1;
}

static void np_menu_set_hold(uint32_t tick)
{
    g_np.hold_tick = tick;
    g_np.hold_active = 1;
    if (g_np_rollback) snes_netplay_rb_set_hold(tick);
}

/* The state at the hold tick is final on this peer, or this peer passed the
 * tick before the command reached it (it then mismatches and is sent the
 * host's state). */
static int np_menu_settled(void)
{
    uint32_t sim = snes_netplay_sim_tick();
    if (!g_np.hold_active) return 0;
    if (sim > g_np.hold_tick) return 1;
    if (g_np_rollback) return snes_netplay_rb_hold_settled();
    return sim == g_np.hold_tick;
}

/* Validation knob (guest): SNES_NET_MENU_FORCE_MISMATCH=1 really diverges
 * this peer once -- one WRAM byte at the first pause, one byte of the first
 * saved slot, and the slot file is gone before the first load (an empty
 * slot here, full on the host) -- so the transfer path, not a lucky match,
 * is what a test sees repair it. Never set in play. */
static int np_force_mismatch(int which)
{
    static int armed = -1, used;
    if (armed < 0) {
        const char *v = getenv("SNES_NET_MENU_FORCE_MISMATCH");
        armed = v && v[0] && v[0] != '0';
    }
    if (!armed || (used & which)) return 0;
    used |= which;
    return 1;
}

/* The pause state: the rollback format (with its timing residue, which a
 * plain savestate lacks -- a guest given only the host's savestate kept its
 * own residue and the resumed match refused on the APU digest), written so
 * equal states give equal bytes. */
static int np_snapshot(uint8_t **out, size_t *size, rnet_u32 *crc)
{
    size_t cap = RtlSaveSnapshotToMemory(NULL, 0);
    uint8_t *blob;
    size_t n;
    if (!cap) return 0;
    cap += 1024u * 1024u; /* execution position + residue */
    blob = (uint8_t *)malloc(cap);
    if (!blob) return 0;
    n = RtlNetplaySnapshotToMemory(blob, cap);
    if (!n || !RtlNetplaySnapshotHashedBytes(n)) { free(blob); return 0; }
    *out = blob; *size = n; *crc = rnet_checksum(blob, RtlNetplaySnapshotHashedBytes(n));
    return 1;
}

static int np_thumb_path(int slot, char *buf, size_t cap)
{
    char sav[RTL_SAVE_PATH_MAX];
    int written;
    if (cap) buf[0] = '\0';
    RtlSaveSlotPath(slot, sav, sizeof(sav));
    if (!sav[0]) return 0;
    written = snprintf(buf, cap, "%s.thumb", sav);
    if (written < 0 || (size_t)written >= cap) {
        if (cap) buf[0] = '\0';
        fprintf(stderr, "snes_netplay: slot %d thumbnail path too long\n", slot);
        return 0;
    }
    return 1;
}

/* Slot transfer payload: magic, state size, state bytes, thumbnail bytes. */
static int np_slot_blob(int slot, uint8_t **out, size_t *out_size)
{
    uint8_t *state = NULL, *blob;
    size_t state_size = 0, thumb_size = 0;
    char path[RTL_SAVE_PATH_MAX];
    FILE *f = NULL;
    if (np_read_slot_file(slot, &state, &state_size) != 0) return 0;
    if (np_thumb_path(slot, path, sizeof(path))) f = fopen(path, "rb");
    if (f) {
        if (fseek(f, 0, SEEK_END) == 0) { long t = ftell(f); thumb_size = t > 0 ? (size_t)t : 0; }
        rewind(f);
    }
    blob = (uint8_t *)malloc(8 + state_size + thumb_size);
    if (!blob) { free(state); if (f) fclose(f); return 0; }
    memcpy(blob, &(uint32_t){NP_SLOT_BLOB_MAGIC}, 4);
    memcpy(blob + 4, &(uint32_t){(uint32_t)state_size}, 4);
    memcpy(blob + 8, state, state_size);
    if (f && thumb_size && fread(blob + 8 + state_size, 1, thumb_size, f) != thumb_size)
        thumb_size = 0;
    if (f) fclose(f);
    free(state);
    *out = blob; *out_size = 8 + state_size + thumb_size;
    return 1;
}

static int np_store_slot_blob(int slot, const uint8_t *blob, size_t size)
{
    uint32_t magic, state_size;
    char path[RTL_SAVE_PATH_MAX];
    FILE *f;
    if (size < 8) return 0;
    memcpy(&magic, blob, 4); memcpy(&state_size, blob + 4, 4);
    if (magic != NP_SLOT_BLOB_MAGIC || state_size > size - 8) return 0;
    if (np_write_slot_file(slot, blob + 8, state_size) != 0) return 0;
    if (size > 8 + (size_t)state_size && np_thumb_path(slot, path, sizeof(path)) &&
        (f = fopen(path, "wb")) != NULL) {
        fwrite(blob + 8 + state_size, 1, size - 8 - state_size, f);
        fclose(f);
    }
    return 1;
}

static int np_ctl(int cmd, uint32_t arg)
{
    if (cmd != NP_CMD_HOLD)
        arg = ((++g_np.menu_seq & 0xFFFFFu) << 8) | NP_CMD_OPERAND(arg);
    if (rnet_session_state_probe(g_np.session, RNET_STATE_OP_SAVE, NP_CTL_SLOT, 0,
                                 NP_CTL(cmd, arg)) != 0)
        return 0;
    g_np.menu_cmd = cmd;
    g_np.menu_arg = arg;
    g_np.menu_started_ms = SDL_GetTicks();
    return 1;
}

/* Host: expected/matched seats of the probe that just completed. */
static rnet_u32 np_probe_mismatch(void)
{
    rnet_u32 expect = 0, replied = 0, matched = 0;
    rnet_session_state_probe_replies(g_np.session, &expect, &replied, &matched);
    return expect & ~matched;
}

/* Host: send `blob` to the seats in `mismatch` only. */
static int np_send_to(rnet_u8 op, int slot, const uint8_t *blob, size_t size, rnet_u32 mismatch)
{
    int seat;
    rnet_u32 expect = 0, replied = 0, matched = 0;
    rnet_session_state_probe_replies(g_np.session, &expect, &replied, &matched);
    rnet_session_state_probe_finish(g_np.session);
    if (rnet_session_state_begin(g_np.session, op, (rnet_u8)slot, blob, size) != 0)
        return 0;
    for (seat = 0; seat < SNES_NETPLAY_MAX_SLOTS; ++seat)
        if ((expect & (1u << seat)) && !(mismatch & (1u << seat)))
            (void)rnet_session_state_drop_peer(g_np.session, seat);
    g_np.menu_started_ms = SDL_GetTicks();
    return 1;
}

static void np_menu_resync(void)
{
    if (g_np.menu_resynced) return;
    rnet_session_hard_resync(g_np.session);
    g_np.menu_resynced = 1;
}

static void np_menu_resume(int reset_epoch)
{
    g_np.hold_active = 0;
    if (g_np_rollback) snes_netplay_rb_clear_hold();
    if (reset_epoch) {
        np_menu_resync(); /* normally done already, at RESYNC */
        if (g_np_rollback && !snes_netplay_rb_start()) {
            np_menu_fail("rollback restart");
            return;
        }
        g_np.needs_advance = g_np.latched_for_tick = g_np.staged_valid = 0;
        g_np.host_sync_valid = 0;
        memset(g_np.published, 0, sizeof(g_np.published));
        np_prime_after_hard_resync();
        RtlNetplayAudioReset();
    }
    g_np.menu = NP_MENU_OFF;
    g_np.menu_reset_epoch = 0;
    g_np.menu_resynced = 0;
    snes_savestate_menu_netplay_hide();
    fprintf(stderr, "snes_netplay: menu resumed serial=%u hold=%u epoch=%s\n",
            g_np.menu_serial, (unsigned)g_np.hold_tick, reset_epoch ? "new" : "kept");
}

int snes_netplay_menu_paused(void) { return snes_netplay_active() && g_np.menu != NP_MENU_OFF; }
int snes_netplay_menu_idle(void)
{
    return snes_netplay_active() && g_np.menu == NP_MENU_READY && !g_np.menu_pending_op &&
           g_np.menu_cursor == g_np.menu_cursor_sent;
}
int snes_netplay_menu_ready(void)
{
    return snes_netplay_active() && (g_np.menu == NP_MENU_READY || g_np.menu == NP_MENU_CMD ||
                                     g_np.menu == NP_MENU_FILE_VERIFY ||
                                     g_np.menu == NP_MENU_FILE_XFER);
}

int snes_netplay_menu_open(void)
{
    uint32_t hold;
    if (!snes_netplay_is_host() || !snes_netplay_is_running() || g_np.menu ||
        np_xfer_busy() || !g_np.sram_sync_done) return 0;
    hold = snes_netplay_sim_tick() + (uint32_t)snes_netplay_input_delay() + NP_HOLD_MARGIN;
    if (!np_ctl(NP_CMD_HOLD, hold)) return 0;
    ++g_np.menu_serial;
    g_np.menu = NP_MENU_HOLD;
    g_np.menu_reset_epoch = 0;
    g_np.menu_cursor_sent = -1;
    g_np.menu_pending_op = 0;
    np_menu_set_hold(hold);
    fprintf(stderr, "snes_netplay: menu serial=%u hold at tick %u (sim %u)\n",
            g_np.menu_serial, (unsigned)hold, (unsigned)snes_netplay_sim_tick());
    return 1;
}

void snes_netplay_menu_cursor(int slot)
{
    if (snes_netplay_is_host() && g_np.menu != NP_MENU_OFF) g_np.menu_cursor = slot;
}

static int np_menu_queue(int op, int slot)
{
    if (!snes_netplay_is_host() || g_np.menu != NP_MENU_READY || g_np.menu_pending_op)
        return 0;
    g_np.menu_pending_op = op;
    g_np.menu_pending_slot = slot;
    return 1;
}
int snes_netplay_menu_save(int slot) { return slot >= 0 && slot < 12 && np_menu_queue(NP_CMD_SAVE, slot); }
int snes_netplay_menu_load(int slot) { return slot >= 0 && slot < 12 && np_menu_queue(NP_CMD_LOAD, slot); }
int snes_netplay_menu_close(void)
{
    if (!snes_netplay_is_host() || g_np.menu == NP_MENU_OFF) return 0;
    if (g_np.menu_pending_op != NP_CMD_RESUME && g_np.menu_pending_op) return 0;
    g_np.menu_pending_op = NP_CMD_RESUME;
    return 1;
}

static void np_menu_host_ready(void)
{
    g_np.menu = NP_MENU_READY;
    snes_savestate_menu_netplay_show();
}

/* Host: start the next queued command (cursor first, so guests show the
 * slot an operation names before it runs). */
static void np_menu_host_next(void)
{
    rnet_u32 size = 0, crc = 0;
    if (g_np.menu_cursor != g_np.menu_cursor_sent && g_np.menu_cursor >= 0) {
        if (np_ctl(NP_CMD_CURSOR, (uint32_t)g_np.menu_cursor)) {
            g_np.menu_cursor_sent = g_np.menu_cursor;
            g_np.menu = NP_MENU_CMD;
        }
        return;
    }
    switch (g_np.menu_pending_op) {
    case NP_CMD_SAVE:
        /* Write ours first: the guests write theirs on receipt. */
        if (!snes_savestate_menu_netplay_write_slot(g_np.menu_pending_slot) ||
            !np_ctl(NP_CMD_SAVE, (uint32_t)g_np.menu_pending_slot)) {
            snes_savestate_menu_netplay_status("SAVE FAILED: SLOT %02d", g_np.menu_pending_slot);
            g_np.menu_pending_op = 0;
            return;
        }
        g_np.menu = NP_MENU_CMD;
        return;
    case NP_CMD_LOAD:
        if (!np_slot_crc(g_np.menu_pending_slot, &size, &crc) ||
            rnet_session_state_probe(g_np.session, RNET_STATE_OP_LOAD,
                                     (rnet_u8)g_np.menu_pending_slot, size, crc) != 0) {
            snes_savestate_menu_netplay_status("LOAD FAILED: SLOT %02d", g_np.menu_pending_slot);
            g_np.menu_pending_op = 0;
            return;
        }
        g_np.menu_started_ms = SDL_GetTicks();
        g_np.menu = NP_MENU_FILE_VERIFY;
        return;
    case NP_CMD_RESUME:
        if (np_ctl(g_np.menu_reset_epoch && !g_np.menu_resynced ? NP_CMD_RESYNC : NP_CMD_RESUME,
                   (uint32_t)g_np.menu_reset_epoch))
            g_np.menu = NP_MENU_CMD;
        return;
    default:
        return;
    }
}

/* Host: a CURSOR/SAVE/LOAD/RESUME command has been answered by every guest. */
static void np_menu_host_cmd_done(int all_ok)
{
    int slot = (int)NP_CMD_OPERAND(g_np.menu_arg);
    rnet_u32 size = 0, crc = 0;
    rnet_session_state_probe_finish(g_np.session);
    g_np.menu = NP_MENU_READY;
    switch (g_np.menu_cmd) {
    case NP_CMD_SAVE:
        /* Every peer wrote its own copy; now compare them with ours. */
        if (!np_slot_crc(slot, &size, &crc) ||
            rnet_session_state_probe(g_np.session, RNET_STATE_OP_SAVE, (rnet_u8)slot, size, crc) != 0) {
            np_menu_fail("save verify probe");
            return;
        }
        g_np.menu_started_ms = SDL_GetTicks();
        g_np.menu = NP_MENU_FILE_VERIFY;
        return;
    case NP_CMD_LOAD:
        if (!all_ok) { np_menu_fail("guest could not apply the slot"); return; }
        g_np.menu_pending_op = 0;
        if (!np_apply_slot_file(slot)) { np_menu_fail("host could not apply the slot"); return; }
        g_np.menu_reset_epoch = 1;
        fprintf(stderr, "snes_netplay: menu load slot=%d applied on every peer\n", slot);
        snes_osd_push_slot_loaded(slot);
        g_np.menu_pending_op = NP_CMD_RESUME; /* A load closes the menu. */
        return;
    case NP_CMD_RESYNC:
        /* Every guest has cleared; clear ours, then let everyone prime. */
        np_menu_resync();
        return; /* NP_CMD_RESUME is still pending */
    case NP_CMD_RESUME:
        g_np.menu_pending_op = 0;
        np_menu_resume((int)NP_CMD_OPERAND(g_np.menu_arg));
        return;
    default:
        return;
    }
}

static void np_menu_drive(void)
{
    int match = 0;
    rnet_u32 mismatch;
    if (g_np.menu == NP_MENU_OFF || g_np.local_slot != 0) return;
    if (g_np.menu != NP_MENU_READY &&
        (uint32_t)(SDL_GetTicks() - g_np.menu_started_ms) > NP_MENU_TIMEOUT_MS) {
        np_menu_fail("timeout");
        return;
    }
    switch (g_np.menu) {
    case NP_MENU_HOLD:
        if (!rnet_session_state_probe_take_reply(g_np.session, &match)) return;
        rnet_session_state_probe_finish(g_np.session);
        g_np.menu = NP_MENU_APPROACH;
        g_np.menu_started_ms = SDL_GetTicks();
        return;
    case NP_MENU_APPROACH:
        if (!np_menu_settled()) return;
        if (!np_ctl(NP_CMD_SETTLE, 0)) return;
        g_np.menu = NP_MENU_SETTLE;
        return;
    case NP_MENU_SETTLE: {
        uint8_t *blob = NULL;
        size_t size = 0;
        rnet_u32 crc = 0;
        if (!rnet_session_state_probe_take_reply(g_np.session, &match)) return;
        rnet_session_state_probe_finish(g_np.session);
        if (!np_snapshot(&blob, &size, &crc)) { np_menu_fail("snapshot"); return; }
        free(g_np.menu_blob);
        g_np.menu_blob = blob; g_np.menu_blob_size = size; g_np.menu_hash = crc;
        if (rnet_session_state_probe(g_np.session, RNET_STATE_OP_MENU, 0, (rnet_u32)size, crc) != 0) {
            np_menu_fail("verify probe"); return;
        }
        g_np.menu = NP_MENU_VERIFY;
        g_np.menu_started_ms = SDL_GetTicks();
        return;
    }
    case NP_MENU_VERIFY:
        if (!rnet_session_state_probe_take_reply(g_np.session, &match)) return;
        mismatch = np_probe_mismatch();
        fprintf(stderr, "snes_netplay: menu paused at tick %u hash=%08x peers %s\n",
                (unsigned)g_np.hold_tick, (unsigned)g_np.menu_hash,
                mismatch ? "MISMATCH - sending host state" : "match");
        if (!mismatch) {
            rnet_session_state_probe_finish(g_np.session);
            np_menu_host_ready();
            return;
        }
        if (!np_send_to(RNET_STATE_OP_MENU, 0, g_np.menu_blob, g_np.menu_blob_size, mismatch)) {
            np_menu_fail("state transfer"); return;
        }
        g_np.menu_reset_epoch = 1;
        g_np.menu = NP_MENU_SYNC;
        return;
    case NP_MENU_READY:
        if (g_np.menu_pending_op || g_np.menu_cursor != g_np.menu_cursor_sent)
            np_menu_host_next();
        return;
    case NP_MENU_CMD:
        if (!rnet_session_state_probe_take_reply(g_np.session, &match)) return;
        np_menu_host_cmd_done(match);
        return;
    case NP_MENU_FILE_VERIFY: {
        uint8_t *blob = NULL;
        size_t size = 0;
        int slot = g_np.menu_pending_op == NP_CMD_LOAD ? g_np.menu_pending_slot
                                                       : (int)NP_CMD_OPERAND(g_np.menu_arg);
        if (!rnet_session_state_probe_take_reply(g_np.session, &match)) return;
        mismatch = np_probe_mismatch();
        fprintf(stderr, "snes_netplay: menu %s slot=%d verify peers %s\n",
                g_np.menu_pending_op == NP_CMD_LOAD ? "load" : "save", slot,
                mismatch ? "MISMATCH - sending host slot" : "match");
        if (!mismatch) {
            rnet_session_state_probe_finish(g_np.session);
            g_np.menu = NP_MENU_READY;
            goto file_verified;
        }
        if (!np_slot_blob(slot, &blob, &size) ||
            !np_send_to(g_np.menu_pending_op == NP_CMD_LOAD ? RNET_STATE_OP_LOAD : RNET_STATE_OP_SAVE,
                        slot, blob, size, mismatch)) {
            free(blob);
            np_menu_fail("slot transfer");
            return;
        }
        free(blob);
        g_np.menu = NP_MENU_FILE_XFER;
        return;
    }
    default:
        return;
    }
file_verified:
    if (g_np.menu_pending_op == NP_CMD_LOAD) {
        /* Every peer now holds the host's bytes: apply them together. */
        if (np_ctl(NP_CMD_LOAD, (uint32_t)g_np.menu_pending_slot)) g_np.menu = NP_MENU_CMD;
        else np_menu_fail("load command");
        return;
    }
    g_np.menu_pending_op = 0;
    snes_savestate_menu_netplay_status("SAVED SLOT %02d ON EVERY PEER",
                                       (int)NP_CMD_OPERAND(g_np.menu_arg));
    snes_osd_push_slot_saved((int)NP_CMD_OPERAND(g_np.menu_arg));
}

/* Host: an outbound SYNC/slot transfer finished on every receiver. */
static void np_menu_host_xfer_done(void)
{
    if (g_np.menu == NP_MENU_SYNC) {
        /* Apply the very bytes the guests applied, so every peer resumes from
         * one restore path rather than the host from its live state. */
        if (!RtlRollbackLoadFromMemory(g_np.menu_blob, g_np.menu_blob_size)) {
            np_menu_fail("host could not apply its pause state");
            return;
        }
        fprintf(stderr, "snes_netplay: menu state sent; every peer paused on host state\n");
        np_menu_host_ready();
        return;
    }
    if (g_np.menu == NP_MENU_FILE_XFER) {
        g_np.menu = NP_MENU_READY;
        if (g_np.menu_pending_op == NP_CMD_LOAD) {
            if (np_ctl(NP_CMD_LOAD, (uint32_t)g_np.menu_pending_slot)) g_np.menu = NP_MENU_CMD;
            else np_menu_fail("load command");
            return;
        }
        g_np.menu_pending_op = 0;
        snes_savestate_menu_netplay_status("SAVED SLOT %02d (SENT TO PEERS)",
                                           (int)NP_CMD_OPERAND(g_np.menu_arg));
        snes_osd_push_slot_saved((int)NP_CMD_OPERAND(g_np.menu_arg));
    }
}

/* Guest: act on a host command; returns the reply (1 ok / 0 failed), or -1
 * to leave the probe unanswered for now. */
static int np_menu_guest_cmd(uint32_t crc)
{
    int cmd = (int)(crc >> 28);
    uint32_t arg = crc & 0x0FFFFFFFu;
    switch (cmd) {
    case NP_CMD_HOLD:
        if (g_np.menu != NP_MENU_OFF && g_np.hold_tick == arg) return 1; /* retransmit */
        ++g_np.menu_serial;
        g_np.menu = NP_MENU_APPROACH;
        g_np.menu_reset_epoch = 0;
        g_np.menu_started_ms = SDL_GetTicks();
        np_menu_set_hold(arg);
        fprintf(stderr, "snes_netplay: menu serial=%u hold at tick %u (sim %u%s)\n",
                g_np.menu_serial, (unsigned)arg, (unsigned)snes_netplay_sim_tick(),
                snes_netplay_sim_tick() > arg ? ", already past - host state will follow" : "");
        return 1;
    case NP_CMD_SETTLE:
        return np_menu_settled() ? 1 : -1; /* answered once at the hold tick */
    case NP_CMD_CURSOR:
        snes_savestate_menu_netplay_cursor((int)NP_CMD_OPERAND(arg));
        return 1;
    case NP_CMD_SAVE:
        if (g_np.menu_done_cmd == crc) return 1; /* retransmit */
        g_np.menu_done_cmd = crc;
        arg = NP_CMD_OPERAND(arg);
        snes_savestate_menu_netplay_cursor((int)arg);
        if (!snes_savestate_menu_netplay_write_slot((int)arg)) return 0;
        fprintf(stderr, "snes_netplay: menu save slot=%u written locally\n", (unsigned)arg);
        if (np_force_mismatch(2)) {
            uint8_t *buf = NULL;
            size_t n = 0;
            if (np_read_slot_file((int)arg, &buf, &n) == 0 && n > 64) {
                buf[n / 2] ^= 0x5A;
                np_write_slot_file((int)arg, buf, n);
                fprintf(stderr, "snes_netplay: menu FORCED save divergence (validation knob)\n");
            }
            free(buf);
        }
        return 1;
    case NP_CMD_LOAD:
        if (g_np.menu_done_cmd == crc) return 1;
        g_np.menu_done_cmd = crc;
        arg = NP_CMD_OPERAND(arg);
        if (!np_apply_slot_file((int)arg)) return 0;
        g_np.menu_reset_epoch = 1;
        fprintf(stderr, "snes_netplay: menu load slot=%u applied\n", (unsigned)arg);
        snes_osd_push_slot_loaded((int)arg);
        return 1;
    case NP_CMD_RESYNC:
    case NP_CMD_RESUME:
        return 1; /* acted on after the reply: see np_guest_handle_probe */
    default:
        return 1;
    }
}

static void np_apply_ready_state(void)
{
    rnet_u8 op = 0, slot = 0;
    const void *data = NULL;
    size_t size = 0;
    if (!rnet_session_state_take_ready(g_np.session, &op, &slot, &data, &size))
        return;
    if (!data || size == 0) {
        rnet_session_state_finish(g_np.session, 0);
        return;
    }

    /* Host: its own menu transfer reached every receiver. */
    if (g_np.local_slot == 0 && g_np.menu != NP_MENU_OFF &&
        (op == RNET_STATE_OP_MENU || op == RNET_STATE_OP_SAVE || op == RNET_STATE_OP_LOAD)) {
        rnet_session_state_finish(g_np.session, 0);
        np_menu_host_xfer_done();
        return;
    }

    if (op == RNET_STATE_OP_MENU) {
        /* Guest whose state at the hold tick differed: take the host's. */
        if (!RtlRollbackLoadFromMemory(data, size)) {
            np_menu_fail("invalid snapshot");
            return;
        }
        rnet_session_state_finish(g_np.session, 0);
        g_np.menu_reset_epoch = 1;
        g_np.menu = NP_MENU_READY;
        fprintf(stderr, "snes_netplay: menu applied host state at tick %u (%zu bytes)\n",
                (unsigned)g_np.hold_tick, size);
        snes_savestate_menu_netplay_show();
        return;
    }

    if (op == RNET_STATE_OP_SAVE) {
        /* Menu saves carry the host's slot + thumbnail for a guest whose own
         * copy differed; a legacy save is the raw snapshot. */
        if (g_np.local_slot != 0) {
            if (g_np.menu != NP_MENU_OFF) {
                if (np_store_slot_blob((int)slot, (const uint8_t *)data, size)) {
                    fprintf(stderr, "snes_netplay: menu save slot=%u replaced by host copy\n",
                            (unsigned)slot);
                    snes_savestate_menu_netplay_status("SLOT %02d: HOST COPY RECEIVED", (int)slot);
                }
            } else {
                np_write_slot_file((int)slot, data, size);
            }
        }
        rnet_session_state_finish(g_np.session, 0);
        return;
    }

    if (op == RNET_STATE_OP_LOAD && g_np.menu != NP_MENU_OFF) {
        /* Stored, not applied: every peer applies at the LOAD command. */
        if (!np_store_slot_blob((int)slot, (const uint8_t *)data, size))
            np_menu_fail("load slot transfer");
        else
            fprintf(stderr, "snes_netplay: menu load slot=%u received host copy\n", (unsigned)slot);
        rnet_session_state_finish(g_np.session, 0);
        return;
    }

    if (op == RNET_STATE_OP_SRAM) {
        if (g_np.local_slot != 0 || !g_np.host_sram_applied) {
            np_apply_sram_blob(data, size);
            fprintf(stderr, "snes_netplay: applied synced SRAM (%zu bytes)\n", size);
        }
        g_np.sram_sync_done = 1;
        g_np.host_sram_applied = 0;
        rnet_session_state_finish(g_np.session, 0);
        g_np.needs_advance = 0;
        g_np.latched_for_tick = 0;
        return;
    }

    /* LOAD: both peers apply from the transferred blob, then ready-rendezvous
     * before hard_resync (keeps input epochs aligned). */
    if (!g_np.load_applied_local) {
        if (!RtlLoadSnapshotFromMemory(data, size)) {
            fprintf(stderr, "snes_netplay: load snapshot failed (%zu bytes)\n", size);
            rnet_session_state_finish(g_np.session, 0);
            g_np.xfer = NP_XFER_NONE;
            return;
        }
        fprintf(stderr, "snes_netplay: applied synced load slot=%u (%zu bytes)\n",
                (unsigned)slot, size);
        if (g_np.local_slot != 0)
            np_write_slot_file((int)slot, data, size);
    } else {
        fprintf(stderr, "snes_netplay: load slot=%u transfer done (already applied)\n",
                (unsigned)slot);
    }
    rnet_session_state_finish(g_np.session, 0);
    np_enter_load_ready((int)slot);
}

static void np_guest_handle_probe(void)
{
    rnet_u8 op = 0, slot = 0;
    rnet_u32 size = 0, crc = 0;
    int match = 0;

    if (g_np.local_slot == 0)
        return;
    if (!rnet_session_state_probe_pending(g_np.session, &op, &slot, &size, &crc))
        return;

    if (op == RNET_STATE_OP_SAVE && slot == NP_CTL_SLOT && size == 0) {
        int reply = np_menu_guest_cmd(crc);
        if (reply < 0) return; /* Not yet: the host retransmits until we answer. */
        (void)rnet_session_state_probe_reply(g_np.session, reply);
        if ((crc >> 28) == NP_CMD_RESYNC && g_np.menu != NP_MENU_OFF)
            np_menu_resync();
        if ((crc >> 28) == NP_CMD_RESUME && g_np.menu != NP_MENU_OFF)
            np_menu_resume((int)NP_CMD_OPERAND(crc & 0x0FFFFFFFu));
        return;
    }

    /* Pause verification: our state at the hold tick against the host's. */
    if (op == RNET_STATE_OP_MENU && size != 0) {
        uint8_t *blob = NULL;
        size_t n = 0;
        rnet_u32 local = 0;
        if (g_np.menu == NP_MENU_OFF || !np_menu_settled()) return;
        if (np_force_mismatch(1)) {
            g_ram[0x1FFF0] ^= 0x5A;
            fprintf(stderr, "snes_netplay: menu FORCED state divergence (validation knob)\n");
        }
        if (!np_snapshot(&blob, &n, &local)) return;
        free(blob);
        match = (rnet_u32)n == size && local == crc;
        (void)rnet_session_state_probe_reply(g_np.session, match);
        fprintf(stderr, "snes_netplay: menu paused at tick %u hash=%08x host=%08x %s\n",
                (unsigned)snes_netplay_sim_tick(), (unsigned)local, (unsigned)crc,
                match ? "match" : "MISMATCH - waiting for host state");
        if (match) {
            g_np.menu = NP_MENU_READY;
            snes_savestate_menu_netplay_show();
        } else {
            g_np.menu = NP_MENU_VERIFY;
        }
        return;
    }

    /* Menu slot verification (SAVE after every peer wrote, LOAD before every
     * peer applies): compare our own file; a mismatch is sent the host's. */
    if ((op == RNET_STATE_OP_SAVE || op == RNET_STATE_OP_LOAD) && size != 0 &&
        g_np.menu != NP_MENU_OFF) {
        rnet_u32 local_sz = 0, local_crc = 0;
        if (op == RNET_STATE_OP_LOAD && np_force_mismatch(4)) {
            char path[RTL_SAVE_PATH_MAX];
            RtlSaveSlotPath((int)slot, path, sizeof(path));
            if (path[0]) remove(path);
            fprintf(stderr, "snes_netplay: menu FORCED empty slot=%u (validation knob)\n",
                    (unsigned)slot);
        }
        match = np_slot_crc((int)slot, &local_sz, &local_crc) && local_sz == size &&
                local_crc == crc;
        (void)rnet_session_state_probe_reply(g_np.session, match);
        fprintf(stderr, "snes_netplay: menu %s slot=%u verify %s\n",
                op == RNET_STATE_OP_SAVE ? "save" : "load", (unsigned)slot,
                match ? "match" : "MISMATCH - waiting for host copy");
        if (match && op == RNET_STATE_OP_SAVE)
            snes_savestate_menu_netplay_status("SAVED SLOT %02d (VERIFIED)", (int)slot);
        return;
    }

    /* Post-load ready rendezvous. */
    if (op == RNET_STATE_OP_LOAD && size == 0 && crc == NP_LOAD_READY_CRC) {
        if (!g_np.load_applied_local)
            return;
        if (rnet_session_state_probe_reply(g_np.session, 1) != 0)
            return;
        np_commit_load_sync();
        return;
    }

    if (size == 0) {
        /* SAVE size==0 coord unused on SNES — ACK so host is not stuck. */
        (void)rnet_session_state_probe_reply(g_np.session, 1);
        return;
    }

    if (op == RNET_STATE_OP_SRAM) {
        /* Host drives SRAM via state_begin today; answer hash if probed. */
        match = 0;
        if (g_sram && g_sram_size > 0) {
            rnet_u32 local_crc = rnet_checksum(g_sram, (size_t)g_sram_size);
            match = ((rnet_u32)g_sram_size == size && local_crc == crc);
        }
        (void)rnet_session_state_probe_reply(g_np.session, match);
        if (match)
            g_np.sram_sync_done = 1;
        return;
    }

    {
        rnet_u32 local_sz = 0, local_crc = 0;
        match = np_slot_crc((int)slot, &local_sz, &local_crc) && local_sz == size &&
                local_crc == crc;
        if (op == RNET_STATE_OP_LOAD && match && !g_np.load_applied_local) {
            if (!np_apply_slot_file((int)slot)) {
                fprintf(stderr,
                        "snes_netplay: guest load slot=%u — hash matched but "
                        "apply failed; requesting transfer\n",
                        (unsigned)slot);
                match = 0;
            }
        }
        (void)rnet_session_state_probe_reply(g_np.session, match);
        if (op == RNET_STATE_OP_LOAD) {
            g_np.xfer_slot = (int)slot;
            if (match) {
                g_np.xfer = NP_XFER_LOAD_READY;
                g_np.load_applied_local = 1;
                fprintf(stderr,
                        "snes_netplay: guest load slot=%u — hashes match, applied "
                        "(skip transfer)\n",
                        (unsigned)slot);
            } else {
                g_np.xfer = NP_XFER_LOAD_SEND;
                fprintf(stderr,
                        "snes_netplay: guest load slot=%u — hash miss, waiting "
                        "transfer\n",
                        (unsigned)slot);
            }
        }
    }
}

static void np_host_drive_load_xfer(void)
{
    int match = 0;
    uint8_t *buf = NULL;
    size_t n = 0;

    if (g_np.local_slot != 0 || !g_np.session)
        return;

    switch (g_np.xfer) {
    case NP_XFER_LOAD_PROBE:
        if (!rnet_session_state_probe_take_reply(g_np.session, &match))
            return;
        rnet_session_state_probe_finish(g_np.session);
        if (match) {
            if (!np_apply_slot_file(g_np.xfer_slot)) {
                g_np.xfer = NP_XFER_NONE;
                return;
            }
            fprintf(stderr,
                    "snes_netplay: host load slot=%d — hashes match, skip transfer\n",
                    g_np.xfer_slot);
            np_enter_load_ready(g_np.xfer_slot);
            return;
        }
        if (np_read_slot_file(g_np.xfer_slot, &buf, &n) != 0 || !buf) {
            g_np.xfer = NP_XFER_NONE;
            return;
        }
        if (rnet_session_state_begin(g_np.session, RNET_STATE_OP_LOAD,
                                     (rnet_u8)g_np.xfer_slot, buf, n) != 0) {
            free(buf);
            fprintf(stderr, "snes_netplay: state_begin(load) failed\n");
            g_np.xfer = NP_XFER_NONE;
            return;
        }
        free(buf);
        g_np.xfer = NP_XFER_LOAD_SEND;
        fprintf(stderr, "snes_netplay: host load slot=%d — transferring %zu bytes\n",
                g_np.xfer_slot, n);
        return;

    case NP_XFER_LOAD_READY:
        if (!rnet_session_state_probe_take_reply(g_np.session, &match))
            return;
        rnet_session_state_probe_finish(g_np.session);
        np_commit_load_sync();
        return;

    case NP_XFER_LOAD_SEND:
        /* Completion handled in np_apply_ready_state → np_enter_load_ready. */
        return;

    default:
        return;
    }
}

static void np_maybe_start_sram_sync(void)
{
    if (g_np.local_slot != 0 || g_np.sram_sync_sent || g_np.sram_sync_done)
        return;
    if (!rnet_session_is_running(g_np.session))
        return;
    if (np_xfer_busy())
        return;
    if (!g_sram || g_sram_size <= 0) {
        g_np.sram_sync_done = 1;
        return;
    }
    g_np.host_sram_applied = 1; /* host already has live SRAM */
    if (rnet_session_state_begin(g_np.session, RNET_STATE_OP_SRAM, 0, g_sram,
                                 (size_t)g_sram_size) != 0) {
        fprintf(stderr, "snes_netplay: state_begin(SRAM) failed\n");
        g_np.sram_sync_done = 1;
        g_np.host_sram_applied = 0;
        return;
    }
    g_np.sram_sync_sent = 1;
    fprintf(stderr, "snes_netplay: syncing host SRAM (%d bytes)\n", g_sram_size);
}

int snes_netplay_is_host(void)
{
    return snes_netplay_active() && g_np.local_slot == 0;
}

int snes_netplay_request_save(int slot)
{
    uint8_t *buf;
    size_t cap;
    size_t n;
    if (!snes_netplay_active() || !rnet_session_is_running(g_np.session))
        return 0;
    if (g_np.local_slot != 0) {
        fprintf(stderr, "snes_netplay: ignore save (guest; host-only)\n");
        return 1;
    }
    if (np_xfer_busy()) {
        fprintf(stderr, "snes_netplay: save busy\n");
        return 1;
    }
    if (slot < 0) slot = 0;
    if (slot > 19) slot = 19;

    /* Host-immediate: persist locally now, then async-ship to guest (no sim stall). */
    RtlSaveLoad(kSaveLoad_Save, slot);
    if(!s_write_allowed || s_write_allowed())RtlWriteSram(); /* keep battery file continuous with host progress */

    /* Game-owned state is part of the snapshot too. Its size need not fit
     * the historical SNES-only 512 KiB buffer (for example F-Zero VS worlds). */
    cap = RtlSaveSnapshotToMemory(NULL, 0);
    if (!cap || cap > 8u * 1024u * 1024u - 8u) return 1;
    buf = (uint8_t *)malloc(cap);
    if (!buf) return 1;
    n = RtlSaveSnapshotToMemory(buf, cap);
    if (n == 0) {
        free(buf);
        fprintf(stderr, "snes_netplay: snapshot serialize failed\n");
        return 1;
    }
    if (rnet_session_state_begin(g_np.session, RNET_STATE_OP_SAVE, (rnet_u8)slot, buf, n) != 0) {
        fprintf(stderr, "snes_netplay: state_begin(save) failed\n");
    } else {
        fprintf(stderr, "snes_netplay: host saved; async sync slot=%d (%zu bytes)\n", slot, n);
    }
    free(buf);
    return 1;
}

int snes_netplay_request_load(int slot)
{
    rnet_u32 size = 0, crc = 0;
    if (!snes_netplay_active() || !rnet_session_is_running(g_np.session))
        return 0;
    if (g_np.local_slot != 0) {
        fprintf(stderr, "snes_netplay: ignore load (guest; host-only)\n");
        return 1;
    }
    if (np_xfer_busy()) {
        fprintf(stderr, "snes_netplay: load busy\n");
        return 1;
    }
    if (np_load_cooldown_active()) {
        fprintf(stderr, "snes_netplay: load cooldown\n");
        return 1;
    }
    if (slot < 0) slot = 0;
    if (slot > 19) slot = 19;

    if (!np_slot_crc(slot, &size, &crc)) {
        fprintf(stderr, "snes_netplay: no save in slot %d\n", slot);
        return 1;
    }

    /* Hash probe first — skip the ~300KB ICE transfer when guest already has
     * the blob. Apply + hard_resync happen only after probe/xfer + ready. */
    if (rnet_session_state_probe(g_np.session, RNET_STATE_OP_LOAD, (rnet_u8)slot, size,
                                 crc) != 0) {
        fprintf(stderr, "snes_netplay: load probe failed\n");
        return 1;
    }
    g_np.xfer = NP_XFER_LOAD_PROBE;
    g_np.xfer_slot = slot;
    g_np.load_applied_local = 0;
    fprintf(stderr, "snes_netplay: host load slot=%d — hash probe (%u bytes)\n", slot,
            (unsigned)size);
    return 1;
}

int snes_netplay_state_barrier(void)
{
    RNetSessionStats st;
    if (!snes_netplay_active() || !g_np.session)
        return 0;
    if (g_np.menu || g_np.xfer != NP_XFER_NONE)
        return 1;
    if (rnet_session_state_busy(g_np.session))
        return 1;
    memset(&st, 0, sizeof(st));
    rnet_session_get_stats(g_np.session, &st);
    if (st.state_busy || st.last_stall == RNET_ADMIT_STATE_XFER)
        return 1;
    return 0;
}

static int np_diag_enabled(void)
{
    static int cached = -1;
    if (cached < 0) {
        const char *v = getenv("SNES_NET_DIAG");
        cached = (v && v[0] && v[0] != '0') ? 1 : 0;
    }
    return cached;
}

static unsigned np_diag_interval_ms(void)
{
    static unsigned cached = 0;
    unsigned hz;
    if (cached)
        return cached;
    hz = env_u("SNES_NET_DIAG_HZ", 2);
    if (hz < 1) hz = 1;
    if (hz > 30) hz = 30;
    cached = 1000u / hz;
    if (cached < 1) cached = 1;
    return cached;
}

static void np_diag_escape(char *out, size_t out_len, const char *in)
{
    size_t oi = 0;
    if (!out || out_len == 0)
        return;
    out[0] = '\0';
    if (!in)
        return;
    for (; *in && oi + 2 < out_len; ++in) {
        char c = *in;
        if (c == '"' || c == '\\') {
            if (oi + 3 >= out_len)
                break;
            out[oi++] = '\\';
            out[oi++] = c;
        } else if ((unsigned char)c < 0x20) {
            /* skip control chars */
        } else {
            out[oi++] = c;
        }
    }
    out[oi] = '\0';
}

static const char *np_diag_ice_path(const RNetSessionStats *st)
{
    if (!g_np.use_ice)
        return "lan";
    if (!st)
        return "pending";
    if (st->ice_state == RNET_ICE_STATE_FAILED)
        return "failed";
    if (st->ice_path[0])
        return st->ice_path;
    if (st->ice_state == RNET_ICE_STATE_COMPLETED ||
        st->ice_state == RNET_ICE_STATE_CONNECTED)
        return "unknown";
    return "pending";
}

/* Map ICE candidate type → NAT family for soak triage. */
static const char *np_diag_ice_nat(const char *path)
{
    if (!g_np.use_ice)
        return "lan";
    if (!path || !path[0] || strcmp(path, "pending") == 0)
        return "pending";
    if (strcmp(path, "failed") == 0)
        return "failed";
    if (strcmp(path, "relay") == 0)
        return "turn";
    if (strcmp(path, "srflx") == 0 || strcmp(path, "prflx") == 0)
        return "stun";
    if (strcmp(path, "host") == 0)
        return "host";
    return "unknown";
}

static int np_diag_path_ready(const RNetSessionStats *st)
{
    if (!g_np.use_ice)
        return 1;
    if (!st)
        return 0;
    if (st->ice_state == RNET_ICE_STATE_FAILED)
        return 1;
    /* Prefer a nominated path; fall back to connected/completed. */
    if (st->ice_path[0] && strcmp(st->ice_path, "pending") != 0 &&
        strcmp(st->ice_path, "unknown") != 0)
        return 1;
    if (st->ice_state == RNET_ICE_STATE_COMPLETED ||
        st->ice_state == RNET_ICE_STATE_CONNECTED)
        return 1;
    return 0;
}

static void np_diag_write_summary(FILE *f, const RNetSessionStats *st, uint32_t now)
{
    char server_esc[280];
    char lobby_esc[80];
    char bind_esc[80];
    char peer_esc[80];
    char stun_esc[140];
    char turn_esc[140];
    char ice_local_esc[120];
    char ice_remote_esc[120];
    const char *path = np_diag_ice_path(st);
    const char *nat = np_diag_ice_nat(path);
    const char *ice_state =
        st ? rnet_ice_state_name(st->ice_state) : "idle";

    np_diag_escape(server_esc, sizeof(server_esc), g_np.lobby_server);
    np_diag_escape(lobby_esc, sizeof(lobby_esc), g_np.lobby_id);
    np_diag_escape(bind_esc, sizeof(bind_esc), g_np.bind_hostport);
    np_diag_escape(peer_esc, sizeof(peer_esc), g_np.peer_hostport);
    np_diag_escape(stun_esc, sizeof(stun_esc), g_np.ice_stun_host);
    np_diag_escape(turn_esc, sizeof(turn_esc), g_np.ice_turn_host);
    np_diag_escape(ice_local_esc, sizeof(ice_local_esc),
                   st ? st->ice_local : "");
    np_diag_escape(ice_remote_esc, sizeof(ice_remote_esc),
                   st ? st->ice_remote : "");

    fprintf(f,
            "{\"type\":\"summary\",\"t_ms\":%u,\"match\":\"%s\","
            "\"lobby_server\":\"%s\",\"lobby_id\":\"%s\",\"is_host\":%d,"
            "\"slot\":%d,\"session_id\":%u,\"input_delay\":%d,"
            "\"force_input_relay\":%d,"
            "\"transport\":\"%s\",\"bind\":\"%s\",\"peer\":\"%s\","
            "\"turn_configured\":%d,\"stun_host\":\"%s\",\"stun_port\":%u,"
            "\"turn_host\":\"%s\",\"turn_port\":%u,\"ice_state\":\"%s\","
            "\"ice_path\":\"%s\",\"ice_nat\":\"%s\","
            "\"ice_local\":\"%s\",\"ice_remote\":\"%s\"}\n",
            (unsigned)now, g_np.match_mode[0] ? g_np.match_mode : "unknown",
            server_esc, lobby_esc, g_np.is_host, g_np.local_slot,
            (unsigned)g_np.session_id, g_np.input_delay, g_np.force_input_relay,
            g_np.use_ice ? "ice" : "lan", bind_esc, peer_esc,
            g_np.ice_has_turn ? 1 : 0, stun_esc, g_np.ice_stun_port, turn_esc,
            g_np.ice_turn_port, ice_state ? ice_state : "idle", path, nat,
            ice_local_esc, ice_remote_esc);
}

void snes_netplay_diag_tick(void)
{
    RNetSessionStats st;
    uint32_t now;
    const char *transport;
    const char *ice_state;
    const char *path;

    if (!np_diag_enabled() || !snes_netplay_active() || !g_np.session)
        return;

    rnet_session_get_stats(g_np.session, &st);

    /* Hold samples until ICE nominates a path so the summary can lead the file. */
    if (!g_diag_summary_written && !np_diag_path_ready(&st))
        return;

    now = SDL_GetTicks();
    if (g_diag_last_write_ms &&
        (uint32_t)(now - g_diag_last_write_ms) < np_diag_interval_ms() &&
        g_diag_summary_written)
        return;
    g_diag_last_write_ms = now ? now : 1u;

    if (!g_diag_mkdir_done) {
        g_diag_mkdir_done = 1;
#ifdef _WIN32
        _mkdir("saves");
        _mkdir("saves\\netplay");
#else
        mkdir("saves", 0755);
        mkdir("saves/netplay", 0755);
#endif
    }

    if (!g_diag_file || g_diag_file_session != g_np.diag_session) {
        char pathbuf[64];
        if (g_diag_file) {
            fclose(g_diag_file);
            g_diag_file = NULL;
        }
        /* Single shared path; truncate on each new match so the summary
         * stays at the top (same-machine dual clients will overwrite). */
        snprintf(pathbuf, sizeof(pathbuf), "saves/netplay/net_diag.jsonl");
        g_diag_file = fopen(pathbuf, "wb");
        if (!g_diag_file)
            return;
        setvbuf(g_diag_file, NULL, _IOLBF, 0);
        g_diag_file_session = g_np.diag_session;
        g_diag_summary_written = 0;
        fprintf(stderr, "snes_netplay: diag writing %s "
                        "(SNES_NET_DIAG_HZ interval %ums)\n",
                pathbuf, np_diag_interval_ms());
    }

    if (!g_diag_summary_written) {
        np_diag_write_summary(g_diag_file, &st, now);
        g_diag_summary_written = 1;
    }

    {
        char ice_local_esc[120];
        char ice_remote_esc[120];
        const char *stall = rnet_admit_stall_name(st.last_stall);
        int using_turn_path = (strcmp(np_diag_ice_path(&st), "relay") == 0) ? 1 : 0;

        transport = snes_netplay_transport_name();
        ice_state = rnet_ice_state_name(st.ice_state);
        path = np_diag_ice_path(&st);
        np_diag_escape(ice_local_esc, sizeof(ice_local_esc), st.ice_local);
        np_diag_escape(ice_remote_esc, sizeof(ice_remote_esc), st.ice_remote);

        fprintf(g_diag_file,
                "{\"t_ms\":%u,\"slot\":%d,\"transport\":\"%s\",\"ice_state\":\"%s\","
                "\"ice_path\":\"%s\",\"ice_nat\":\"%s\",\"turn\":%d,"
                "\"ice_local\":\"%s\",\"ice_remote\":\"%s\","
                "\"running\":%d,\"sim_tick\":%u,\"frames_finished\":%u,"
                "\"delay\":%u,\"stall\":\"%s\","
                "\"stall_ms\":%u,\"stall_max_ms\":%u,\"stall_streaks\":%u,"
                "\"consec_stalls\":%u,\"admit_ok\":%u,\"remote_lead\":%d,"
                "\"remote_wire\":%u,\"peer_rx_age_ms\":%llu,\"peer_gone\":%d,"
                "\"desync\":%d,\"desync_tick\":%u,\"state_busy\":%d,\"state_op\":%u,"
                "\"pkts_rx\":%u,\"input_sends\":%u}\n",
                (unsigned)now, g_np.local_slot, transport ? transport : "none",
                ice_state ? ice_state : "idle", path, np_diag_ice_nat(path),
                using_turn_path, ice_local_esc, ice_remote_esc, st.is_running,
                (unsigned)st.sim_tick, (unsigned)g_np.frames_finished,
                (unsigned)st.delay, stall ? stall : "unknown",
                (unsigned)st.last_admit_wait_ms, (unsigned)st.max_admit_wait_ms,
                (unsigned)st.stall_streaks, (unsigned)st.consecutive_stalls,
                (unsigned)st.admit_ok_count, st.remote_lead,
                (unsigned)st.highest_remote_wire,
                (unsigned long long)st.last_peer_rx_age_ms, st.peer_gone,
                st.input_desync, (unsigned)st.desync_tick, st.state_busy,
                (unsigned)st.state_op, (unsigned)st.packets_rx,
                (unsigned)st.input_bundle_sends);
    }
}

static void np_pump_session(void)
{
    uint64_t began = np_diagnostic_clock_ms(), ended;
    np_diagnostic_pump_begin(&g_np.timing, began);
    /* Observe the gap before pumping refreshes peer liveness; a recovered
     * local stall must remain visible even when the queued packets are fresh. */
    if (np_diagnostic_report(&g_np.timing, NP_REPORT_GAP, g_np.timing.gap_ms, began))
        np_diagnostic_slow("pump_gap", "between_pumps", g_np.timing.gap_ms);
#if defined(SNES_HAS_LOBBY_CLIENT)
    if (g_np.use_ice || snes_lobby_connected())
        snes_lobby_pump();
#endif
    drain_lobby_signals();
    rnet_session_pump(g_np.session);
    np_guest_handle_probe();
    np_apply_ready_state();
    np_host_drive_load_xfer();
    np_menu_drive();
    if (rnet_session_is_running(g_np.session))
        np_maybe_start_sram_sync();
    ended = np_diagnostic_clock_ms();
    np_diagnostic_pump_end(&g_np.timing, ended);
    if (np_diagnostic_report(&g_np.timing, NP_REPORT_DURATION,
                              g_np.timing.duration_ms, ended))
        np_diagnostic_slow("pump_duration", "session_pump", g_np.timing.duration_ms);
}

void snes_netplay_pump(void)
{
    if (!snes_netplay_active())
        return;
    np_pump_session();
    snes_netplay_diag_tick();
}

int snes_netplay_poll_admit(void)
{
    rnet_u32 sim;
    int admitted = 0;
    if (!snes_netplay_active()) return 1;

    np_pump_session();
    if(g_profiles.pending) {
        rnet_u32 profile=0,transcript=0;
        int status=rnet_session_profiles_status(g_np.session,&profile,&transcript);
        if(status<0 || (uint32_t)((uint32_t)np_diagnostic_clock_ms()-g_profiles.started_ms)>30000u) {
            g_profiles.refusal=status<0?"execution_profile_refused":"execution_profile_timeout";
            snes_netplay_request_return_to_lobby();return 0;
        }
        if(!status)return 0;
        g_profiles.pending=0;
        fprintf(stderr,"snes_netplay: execution profile=%u transcript=%08x qualification=%08x\n",
                (unsigned)profile,(unsigned)transcript,(unsigned)g_profiles.qualification);
        if(g_profiles.settled)g_profiles.settled(profile,transcript);
        np_rollback_try_start();
    }
    if (!rnet_session_is_running(g_np.session)) {
        /* Rollback's coordinated stop must still be pumped here: a peer that
         * drained first leaves, its BYE stops this session, and the driver
         * finishes our drain from what is left in the queue. Returns STALL. */
        if (g_np_rollback)
            (void)snes_netplay_rb_poll_admit();
        snes_netplay_diag_tick();
        return 0;
    }

    /* Titles with no battery RAM skip the initial sync barrier. */
    if (!g_np.sram_sync_done && (!g_sram || g_sram_size <= 0))
        g_np.sram_sync_done = 1;
    /* Guest stalls until initial SRAM arrives; host stalls via state_stall_sim. */
    if (!g_np.sram_sync_done && g_np.local_slot != 0) {
        snes_netplay_diag_tick();
        return 0;
    }
    /* Synchronized pause: run to the hold tick (it admits nothing past it),
     * so peers that opened behind the host still arrive there. A peer whose
     * state was replaced, or one in a state transfer, does not run at all:
     * the rollback history no longer describes its state. */
    if (g_np.menu) {
        int ok = 0;
        if (!g_np.menu_reset_epoch && g_np.hold_active &&
            !rnet_session_state_inbound_mask(g_np.session) &&
            !rnet_session_state_pending_receivers(g_np.session)) {
            if (g_np_rollback)
                ok = snes_netplay_rb_poll_admit();
            else if (rnet_session_sim_tick(g_np.session) < g_np.hold_tick &&
                     !g_np.needs_advance &&
                     rnet_session_try_admit(g_np.session, rnet_session_sim_tick(g_np.session))) {
                g_np.needs_advance = 1;
                snes_netplay_apply_host_sync();
                ok = 1;
            }
        }
        snes_netplay_diag_tick();
        return ok;
    }
    /* App-layer load barrier (probe / xfer / ready rendezvous). */
    if (rnet_session_state_busy(g_np.session) || g_np.xfer != NP_XFER_NONE) {
        snes_netplay_diag_tick();
        return 0;
    }

    if (g_np_rollback) {
        int ok = snes_netplay_rb_poll_admit();
        snes_netplay_diag_tick();
        return ok;
    }

    if (g_np.needs_advance) return 1;

    sim = rnet_session_sim_tick(g_np.session);
    if (rnet_session_try_admit(g_np.session, sim)) {
        g_np.needs_advance = 1;
        snes_netplay_apply_host_sync();
        admitted = 1;
    }
    snes_netplay_diag_tick();
    return admitted;
}

void snes_netplay_finish_frame(void)
{
    if (!snes_netplay_active()) return;
    if (g_np_rollback) {
        snes_netplay_rb_finish_frame();
        g_np.frames_finished++;
        return;
    }
    if (!g_np.needs_advance) return;
    rnet_session_advance(g_np.session);
    g_np.needs_advance = 0;
    g_np.latched_for_tick = 0;
    g_np.frames_finished++;
}

int snes_netplay_remote_lead(void)
{
    RNetSessionStats st;
    if (!snes_netplay_active())
        return 0;
    memset(&st, 0, sizeof(st));
    rnet_session_get_stats(g_np.session, &st);
    return st.remote_lead;
}

int snes_netplay_input_delay(void)
{
    RNetSessionStats st;
    if (!snes_netplay_active())
        return 2;
    memset(&st, 0, sizeof(st));
    rnet_session_get_stats(g_np.session, &st);
    return st.delay > 0 ? (int)st.delay : 2;
}

#endif /* SNESRECOMP_NET */
