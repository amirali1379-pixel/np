/*
 * nm_nat.h — NAT Behavior Analyzer
 *
 * Goal: passively/actively observe the public UDP mapping using STUN
 * (RFC 5389). This is diagnostic only: it cannot remove ISP CGNAT,
 * change ISP filtering, or prove that CGNAT causes game rubberbanding.
 *
 * Current active-probe limitation: probes use the OS default route and
 * only line_id 0 is supported. They reuse one UDP socket within a probe
 * batch to compare mapped endpoints across STUN servers.
 *
 * This module is OUT-OF-BAND: it runs probes on its own thread, NEVER
 * in the fast packet path. Results are cached and consulted read-only
 * from the route engine via nm_nat_get().
 *
 * Detection methodology (RFC 4787 / RFC 5382):
 *   Step 1: Send STUN Binding Request to STUN server A from local port P.
 *           Get mapped endpoint (Eim_A) → if (Eim_A == Eim_B from server B),
 *           mapping is Endpoint-Independent; otherwise it's Address/Port
 *           Dependent.
 *   Current implementation compares mapping observations only.
 *   Filtering behavior remains UNKNOWN because RFC 5780 CHANGE-REQUEST
 *   / OTHER-ADDRESS tests are not implemented. Different endpoints from
 *   different server IPs are not enough to distinguish ADM from APDM.
 *
 * Anti-cheat safety:
 *   - Probes use a dedicated Winsock UDP socket with an OS-assigned
 *     ephemeral port. They do not modify or reinject game packets.
 *   - The current module does NOT detect whether a game is active, so
 *     AvoidDuringGame is not yet enforced. Keep active probing disabled
 *     until the caller provides a reliable idle/game-state gate.
 *   - Probes are sent via winsock sendto() — they go through the OS
 *     stack, not through WinDivert, so they do NOT trigger our own
 *     packet hooks (and thus don't risk anti-cheat false positives on
 *     game packets).
 */

#ifndef NM_NAT_H
#define NM_NAT_H

#include "wqe_nm_common.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ------------------------------------------------------------------ */
/* NAT type classification (RFC 4787 + RFC 5382)                     */
/* ------------------------------------------------------------------ */

typedef enum {
    NM_NAT_TYPE_UNKNOWN          = 0,
    NM_NAT_TYPE_NO_NAT           = 1,   /* direct, no NAT detected */
    NM_NAT_TYPE_FULL_CONE        = 2,
    NM_NAT_TYPE_RESTRICTED_CONE  = 3,
    NM_NAT_TYPE_PORT_RESTRICTED  = 4,
    NM_NAT_TYPE_SYMMETRIC        = 5,
    NM_NAT_TYPE_SYMMETRIC_UDP    = 6,   /* UDP-specific symmetric */
    NM_NAT_TYPE_BLOCKED          = 7,   /* no valid STUN reply; not proof NAT blocks traffic */
} NM_NAT_TYPE;

typedef enum {
    NM_MAP_BEHAVIOR_UNKNOWN      = 0,
    NM_MAP_EIM                   = 1,   /* Endpoint-Independent Mapping */
    NM_MAP_ADM                   = 2,   /* Address-Dependent Mapping */
    NM_MAP_APDM                  = 3,   /* Address-and-Port-Dependent Mapping */
} NM_MAP_BEHAVIOR;

typedef enum {
    NM_FILT_BEHAVIOR_UNKNOWN     = 0,
    NM_FILT_EIF                  = 1,   /* Endpoint-Independent Filtering */
    NM_FILT_ADF                  = 2,   /* Address-Dependent Filtering */
    NM_FILT_APDF                 = 3,   /* Address-and-Port-Dependent Filtering */
} NM_FILT_BEHAVIOR;

/* ------------------------------------------------------------------ */
/* Per-WAN-line NAT result                                            */
/* ------------------------------------------------------------------ */

#define NM_NAT_MAX_LINES   4

typedef struct {
    int            valid;            /* 1 = a recent probe completed */
    NM_NAT_TYPE    nat_type;
    NM_MAP_BEHAVIOR  mapping;
    NM_FILT_BEHAVIOR filtering;
    uint32_t       reflexive_ip;     /* mapped external IP (host order) */
    uint16_t       reflexive_port;   /* mapped external port */
    uint16_t       _pad;
    uint64_t       detected_at_ms;   /* timestamp of last successful probe */
    uint64_t       probe_attempts;
    uint64_t       probe_failures;
} NM_NAT_RESULT;

/* ------------------------------------------------------------------ */
/* API                                                                */
/* ------------------------------------------------------------------ */

typedef struct NM_NAT NM_NAT;

/* Lifecycle — called by nm_init / nm_shutdown, exposed for tests. */
NM_STATUS nm_nat_init(NM_NAT **out, const char *config_path);
void      nm_nat_shutdown(NM_NAT *nat);

/*
 * Trigger an immediate probe on the given WAN line (0..NM_NAT_MAX_LINES-1).
 * Safe to call from any thread; the probe runs on the internal worker.
 * Returns NM_ERR_INFLIGHT if a probe is already running on that line.
 */
NM_STATUS nm_nat_probe_now(NM_NAT *nat, uint32_t line_id);

/*
 * Read the cached NAT result for a line. Returns NM_OK if a result is
 * available (even if stale); NM_ERR_NOT_FOUND if no probe ever ran.
 */
NM_STATUS nm_nat_get(const NM_NAT *nat, uint32_t line_id,
                     NM_NAT_RESULT *out);

/*
 * Per-packet hook: pass observed STUN responses (already parsed by
 * the existing DPI in wqe_dpi.c via WqeDpiStun) so we can opportunistically
 * harvest XOR-MAPPED-ADDRESS from game-client STUN traffic without
 * running our own probes. Optional — if never called, we rely on
 * active probes only.
 *
 *   stun_method  : from WQE_DPI_RESULT.stun_method
 *   stun_payload : full STUN message bytes
 *   payload_len  : length
 *   line_id      : WAN line the packet arrived on (passive observations only)
 */
NM_STATUS nm_nat_observe_stun(NM_NAT *nat, uint16_t stun_method,
                               const uint8_t *stun_payload,
                               uint32_t payload_len,
                               uint32_t line_id);

/*
 * Tick — called periodically (≥1s) from a timer thread. Triggers
 * scheduled re-probes if the result is older than `probe_interval_ms`
 * (default 60s).
 */
void nm_nat_tick(NM_NAT *nat, uint64_t now_ms);

/* JSON diagnostics — caller HeapFree. */
char *nm_nat_stats_json(const NM_NAT *nat);

/* ------------------------------------------------------------------ */
/* Config keys (read by nm_config.c)                                  */
/* ------------------------------------------------------------------ */
/*
 * [NATAnalyzer]            (in PacketConfig/anti_censor.ini)
 * Enabled            = 1
 * ProbeIntervalMs    = 60000      ; re-probe cadence
 * ProbeTimeoutMs     = 3000       ; per-probe timeout
 * ProbeJitterMs      = 5000       ; random jitter to avoid fingerprinting
 * MaxStaleMs         = 300000     ; if older than this, force re-probe
 * StunServer1        = stun.l.google.com:19302
 * StunServer2        = stun1.l.google.com:19302
 * StunServer3        = stun2.l.google.com:19302
 * UsePassiveOnly     = 0          ; if 1, never send probes, only observe
 * AvoidDuringGame    = 1          ; pause probes when game flows active
 */

#ifdef __cplusplus
}
#endif

#endif /* NM_NAT_H */
