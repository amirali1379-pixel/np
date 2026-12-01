#ifndef __WINDIVERT_NP_FLOOD_GUARD_H
#define __WINDIVERT_NP_FLOOD_GUARD_H

#include "windivert_np.h"
#include "windivert_np_config.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================ */
/* Constants                                                     */
/* ============================================================ */

#define WDNP_FLOOD_HOST_BUCKETS   4096u   /* power of two */
#define WDNP_FLOOD_BLOCK_BUCKETS  1024u   /* power of two */
#define WDNP_FLOOD_PROBE_LIMIT    32u

/* ============================================================ */
/* Per-host sliding-window state                                 */
/* ============================================================ */

typedef struct {
    UINT32  SrcIP;          /* host order; 0 = empty */
    BOOL    InUse;
    UINT32  PacketCount;    /* in current 1-second window */
    UINT64  ByteCount;      /* in current 1-second window */
    UINT64  WindowStartMs;
    UINT64  LastSeenMs;
} WDNP_FLOOD_HOST;

/* ============================================================ */
/* Blocked host entry                                            */
/* ============================================================ */

typedef struct {
    UINT32  SrcIP;
    BOOL    InUse;
    UINT64  BlockedAtMs;
} WDNP_FLOOD_BLOCK;

/* ============================================================ */
/* Guard                                                         */
/* ============================================================ */

typedef struct WDNP_FLOOD_GUARD {
    WDNP_CONFIG        *Cfg;

    UINT32              MaxPktsPerSec;
    UINT64              MaxBytesPerSec;
    UINT16              BlockDurationSec;

    WDNP_FLOOD_HOST     Hosts [WDNP_FLOOD_HOST_BUCKETS];
    WDNP_FLOOD_BLOCK    Blocks[WDNP_FLOOD_BLOCK_BUCKETS];
    UINT32              HostCount;
    UINT32              BlockCount;

    CRITICAL_SECTION    Lock;
} WDNP_FLOOD_GUARD;

/* ============================================================ */
/* API                                                           */
/* ============================================================ */

BOOL   WdnpFloodGuardInit(WDNP_FLOOD_GUARD *g, WDNP_CONFIG *cfg);
VOID   WdnpFloodGuardDestroy(WDNP_FLOOD_GUARD *g);

/*
 * Check a packet against the guard.
 *   Returns TRUE if the packet may pass.
 *   Returns FALSE if it must be dropped. `*out_reason` points to a
 *   static string ("PPS limit", "BPS limit", "host blocked").
 */
BOOL   WdnpFloodGuardCheck(WDNP_FLOOD_GUARD *g,
                            UINT32 src_ip,
                            SIZE_T payload_len,
                            UINT64 now_ms,
                            const char **out_reason);

/* Unblock hosts whose block has expired. Returns # unblocked. */
UINT32 WdnpFloodGuardUnblockExpired(WDNP_FLOOD_GUARD *g, UINT64 now_ms);

/* GC: drop Host entries that have been idle too long. */
UINT32 WdnpFloodGuardCleanupStale(WDNP_FLOOD_GUARD *g,
                                   UINT64 now_ms,
                                   UINT64 max_idle_ms);

/* Manual unblock (used by an admin API / UI). */
BOOL   WdnpFloodGuardUnblock(WDNP_FLOOD_GUARD *g, UINT32 src_ip);

UINT32 WdnpFloodGuardBlockedCount(WDNP_FLOOD_GUARD *g);
UINT32 WdnpFloodGuardTrackedCount(WDNP_FLOOD_GUARD *g);

/*
 * FIX (Valorant, gateway-safe): public IP whitelist for Riot Direct
 * (AS6507) and CloudFront-fronted game servers.
 *
 * This function is non-static (declared here, defined in
 * windivert_np_flood_guard.c) so that the anti-cheat bypass in
 * windivert_np_core.c can reuse the same whitelist to decide
 * which TCP 5222/5223/2099/8393-8400 flows get the bypass
 * treatment (only Riot Direct peers, not random hosts).
 *
 * Returns TRUE if the given host-order IPv4 address belongs to
 * a trusted game-server or anti-cheat infrastructure CIDR.
 *
 * NOTE: this is a heuristic — Riot rotates IPs and we use coarse
 * /16 prefixes. False positives (a non-Riot host on the same /16)
 * would receive the bypass treatment, which is safe (we just
 * skip QoS modifications). False negatives are handled by the
 * per-flow policy fallback.
 */
BOOL   npfg_is_trusted_game_server(UINT32 ip_host_order);

#ifdef __cplusplus
}
#endif
#endif