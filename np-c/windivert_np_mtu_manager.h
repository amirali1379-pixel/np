#ifndef __WINDIVERT_NP_MTU_MANAGER_H
#define __WINDIVERT_NP_MTU_MANAGER_H

#include "windivert_np.h"
#include "windivert_np_config.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================ */
/* Constants                                                     */
/* ============================================================ */

#define WDNP_MTU_BUCKETS       4096u   /* power of two */
#define WDNP_MTU_PROBE_LIMIT   32u

/*
 * Minimum MTU any IPv4 host must handle (RFC 791).
 * Never shrink below this.
 */
#define WDNP_MIN_SAFE_MTU      576u

/*
 * Lower bound for ICMP-reported MTUs. Anything below this is
 * treated as malformed / hostile and ignored.
 */
#define WDNP_MIN_REASONABLE_MTU 68u

/* ============================================================ */
/* Per-destination state                                         */
/* ============================================================ */

typedef struct {
    UINT32  DstIP;              /* host order; 0 = empty */
    BOOL    InUse;
    UINT16  CurrentMtu;
    BOOL    BlackHoleDetected;
    UINT64  LastSeenMs;
} WDNP_MTU_STATE;

/* ============================================================ */
/* Manager                                                       */
/* ============================================================ */

typedef struct WDNP_MTU_MANAGER {
    WDNP_CONFIG        *Cfg;
    WDNP_MTU_STATE      States[WDNP_MTU_BUCKETS];
    UINT32              StateCount;
    CRITICAL_SECTION    Lock;
} WDNP_MTU_MANAGER;

/* ============================================================ */
/* API                                                           */
/* ============================================================ */

BOOL   WdnpMtuInit(WDNP_MTU_MANAGER *m, WDNP_CONFIG *cfg);
VOID   WdnpMtuDestroy(WDNP_MTU_MANAGER *m);

/* Should the IP header have DF set? (mirrors UdpPmtuDiscovery) */
BOOL   WdnpMtuShouldSetDf(WDNP_MTU_MANAGER *m);

/* Effective MTU toward a destination. Falls back to UdpMtu. */
UINT16 WdnpMtuGetEffective(WDNP_MTU_MANAGER *m, UINT32 dst_ip);

/* Effective MSS = MTU - 28 (20 IPv4 + 8 UDP), saturating. */
UINT   WdnpMtuGetEffectiveMss(WDNP_MTU_MANAGER *m, UINT32 dst_ip);

/* Clamp a desired payload size to the effective MSS. */
UINT   WdnpMtuClampPayload(WDNP_MTU_MANAGER *m,
                            UINT32 dst_ip,
                            UINT desired_size);

/*
 * React to ICMP "Fragmentation Needed" (type 3, code 4).
 *
 * Validates `next_hop_mtu`:
 *   - reject < WDNP_MIN_REASONABLE_MTU
 *   - reject > configured base MTU
 *   - never shrink below WDNP_MIN_SAFE_MTU
 *
 * When the reported MTU < WDNP_MIN_SAFE_MTU AND
 * [PacketUtils]UdpPmtuBhDetect = 1, set the black-hole flag and
 * clamp to the safe minimum.
 */
VOID   WdnpMtuOnIcmpNeedFragment(WDNP_MTU_MANAGER *m,
                                  UINT32 dst_ip,
                                  UINT16 next_hop_mtu);

/*
 * Called when a probe (e.g. QUIC-style DPLPMTUD) succeeds.
 * Only raises the current MTU; never lowers it below the safe floor.
 * Clears the black-hole flag only if `probed_mtu >= WDNP_MIN_SAFE_MTU`.
 */
VOID   WdnpMtuOnProbeAcked(WDNP_MTU_MANAGER *m,
                            UINT32 dst_ip,
                            UINT16 probed_mtu);

/*
 * Read current PMTU status.
 *   out_mtu       — current MTU
 *   out_blackhole — non-zero if black-hole detected
 *   out_cached    — non-zero if an entry exists for dst_ip
 */
VOID   WdnpMtuGetStatus(WDNP_MTU_MANAGER *m,
                         UINT32 dst_ip,
                         UINT16 *out_mtu,
                         BOOL   *out_blackhole,
                         BOOL   *out_cached);

/* Explicitly drop the entry for dst_ip. */
VOID   WdnpMtuCleanup(WDNP_MTU_MANAGER *m, UINT32 dst_ip);

/* GC: drop entries older than max_idle_ms. Returns # removed. */
UINT32 WdnpMtuCleanupStale(WDNP_MTU_MANAGER *m,
                            UINT64 now_ms,
                            UINT64 max_idle_ms);

UINT32 WdnpMtuTrackedCount(WDNP_MTU_MANAGER *m);

#ifdef __cplusplus
}
#endif
#endif