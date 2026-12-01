#ifndef __WINDIVERT_NP_NODELAY_H
#define __WINDIVERT_NP_NODELAY_H

#include "windivert_np.h"
#include "windivert_np_config.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================ */
/* Constants                                                     */
/* ============================================================ */

#define WDNP_NODELAY_BUCKETS     4096u   /* power of two */
#define WDNP_NODELAY_PROBE_LIMIT 32u
#define WDNP_NODELAY_MAX_DROP    (WDNP_NODELAY_BUCKETS / 4)

/* ============================================================ */
/* Per-port latency profile                                      */
/* ============================================================ */

typedef struct {
    UINT16  SrcPort;
    UINT16  DstPort;
    BOOL    InUse;

    UINT32  SndBufSize;
    UINT32  RcvBufSize;
    BOOL    DisableCoalescing;
    UINT8   DscpValue;
    BOOL    DfBit;
    BOOL    PmtuDiscovery;
    BOOL    FecEnabled;
    UINT8   FecRedundancy;
    UINT8   TtlValue;
    UINT16  Mtu;
    UINT16  Mss;

    UINT64  LastUsedMs;
} WDNP_NODELAY_PROFILE;

/* ============================================================ */
/* Engine                                                        */
/* ============================================================ */

typedef struct WDNP_NODELAY {
    WDNP_CONFIG             *Cfg;
    WDNP_NODELAY_PROFILE     Profiles[WDNP_NODELAY_BUCKETS];
    UINT32                   ProfileCount;

    volatile LONG64          PacketsFastPathed;
    volatile LONG64          PacketsCoalescingDisabled;
    volatile LONG64          BuffersOptimized;

    CRITICAL_SECTION         Lock;
} WDNP_NODELAY;

/* ============================================================ */
/* API                                                           */
/* ============================================================ */

BOOL   WdnpNoDelayInit(WDNP_NODELAY *n, WDNP_CONFIG *cfg);
VOID   WdnpNoDelayDestroy(WDNP_NODELAY *n);

/*
 * Get (or build & cache) the profile for a (src_port, dst_port) pair.
 * Never returns NULL — the caller-provided struct is always filled.
 * If the pair isn't a game port, a default profile is returned.
 */
VOID   WdnpNoDelayGetProfile(WDNP_NODELAY *n,
                              UINT16 src_port,
                              UINT16 dst_port,
                              WDNP_NODELAY_PROFILE *out);

/* Fast "is this a game port?" check. */
BOOL   WdnpNoDelayIsGamingPort(WDNP_NODELAY *n, UINT16 port);

/* Drop every cached profile. */
VOID   WdnpNoDelayClearProfiles(WDNP_NODELAY *n);

/* GC: drop profiles whose pairs haven't been seen in max_idle_ms. */
UINT32 WdnpNoDelayCleanupStale(WDNP_NODELAY *n,
                                UINT64 now_ms,
                                UINT64 max_idle_ms);

UINT32 WdnpNoDelayProfileCount(WDNP_NODELAY *n);

/*
 * Advisory JSON blobs.
 * Caller frees the returned buffer with HeapFree(GetProcessHeap(),0,p).
 */
char  *WdnpNoDelayAdapterTweaksJson(WDNP_NODELAY *n, UINT16 src_port, UINT16 dst_port);
char  *WdnpNoDelaySystemTweaksJson(WDNP_NODELAY *n);

/* Counters (observed by callers when they fast-path a packet). */
VOID   WdnpNoDelayNoteFastPathed(WDNP_NODELAY *n);
VOID   WdnpNoDelayNoteCoalescingDisabled(WDNP_NODELAY *n);
VOID   WdnpNoDelayNoteBuffersOptimized(WDNP_NODELAY *n);

/* ============================================================ */
/* ★ Apply profile to packet (in-place) — NEW                    */
/* ============================================================ */

BOOL WdnpNoDelayApplyToPacket(WDNP_NODELAY *n,
                               UINT8 *pkt, UINT len,
                               UINT16 src_port, UINT16 dst_port);

#ifdef __cplusplus
}
#endif
#endif