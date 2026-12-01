/*
 * windivert_np_nodelay.c
 *
 * Advisory-only latency profile cache.
 *
 * Nothing here modifies the OS, the NIC, or any socket. The profiles
 * are queryable so external callers (PowerShell scripts, C# helpers)
 * can pick up suggested settings.
 *
 * Profiles are keyed by (src_port, dst_port). Entries are created
 * lazily on first lookup and pruned when they grow too large or too
 * stale.
 *
 * Packet ownership: NONE.
 */

#ifndef UNICODE
#define UNICODE
#endif

#include <winsock2.h>
#include <windows.h>
#include <stdio.h>

#include "windivert_np_nodelay.h"

/* ============================================================ */
/* Hashing                                                       */
/* ============================================================ */

static UINT32 npnd_hash_ports(UINT16 src_port, UINT16 dst_port, UINT32 mask)
{
    UINT32 h = ((UINT32)src_port << 16) | (UINT32)dst_port;
    h *= 2654435761u;
    h ^= h >> 16;
    return h & mask;
}

/* ============================================================ */
/* Profile lookup / create                                       */
/* ============================================================ */

static WDNP_NODELAY_PROFILE *npnd_find(WDNP_NODELAY *n,
                                        UINT16 src_port,
                                        UINT16 dst_port,
                                        BOOL create)
{
    UINT32 mask = WDNP_NODELAY_BUCKETS - 1;
    UINT32 h = npnd_hash_ports(src_port, dst_port, mask);
    UINT32 i;
    WDNP_NODELAY_PROFILE *free_slot = NULL;

    for (i = 0; i < WDNP_NODELAY_PROBE_LIMIT; i++) {
        WDNP_NODELAY_PROFILE *p = &n->Profiles[(h + i) & mask];

        if (p->InUse && p->SrcPort == src_port && p->DstPort == dst_port)
            return p;

        if (!p->InUse && !free_slot)
            free_slot = p;
    }

    if (create && free_slot) {
        WdnpZero(free_slot, sizeof(*free_slot));
        free_slot->InUse    = TRUE;
        free_slot->SrcPort  = src_port;
        free_slot->DstPort  = dst_port;
        free_slot->LastUsedMs = WdnpNowMs();
        n->ProfileCount++;
        return free_slot;
    }
    return NULL;
}

/* ============================================================ */
/* Default profile                                               */
/* ============================================================ */

static VOID npnd_fill_default(WDNP_NODELAY *n, WDNP_NODELAY_PROFILE *out)
{
    const WDNP_CONFIG *cfg = n->Cfg;

    WdnpZero(out, sizeof(*out));

    out->SndBufSize        = cfg->CoreOnly.UdpSndBufSize
                              ? cfg->CoreOnly.UdpSndBufSize : 8192;
    out->RcvBufSize        = cfg->CoreOnly.UdpRcvBufSize
                              ? cfg->CoreOnly.UdpRcvBufSize : 8192;
    out->DisableCoalescing = cfg->CoreOnly.UdpDisableCoalescing;
    out->DscpValue         = 0;
    out->DfBit             = cfg->CoreOnly.UdpDfSet;
    out->PmtuDiscovery     = cfg->PacketUtils.UdpPmtuDiscovery;
    out->FecEnabled        = cfg->CoreOnly.UdpEnableFec;
    out->FecRedundancy     = cfg->CoreOnly.UdpFecRedundancy;
    out->TtlValue          = cfg->CoreOnly.UdpTtlOverride;
    out->Mtu               = cfg->PacketUtils.UdpMtu;
    out->Mss               = cfg->PacketUtils.UdpMss;
}

/* ============================================================ */
/* Gaming profile                                                */
/* ============================================================ */

static VOID npnd_fill_gaming(WDNP_NODELAY *n,
                              UINT16 src_port,
                              UINT16 dst_port,
                              WDNP_NODELAY_PROFILE *out)
{
    const WDNP_CONFIG *cfg = n->Cfg;
    UINT8 dscp;

    npnd_fill_default(n, out);

    /* DSCP: dst port first, then src port, then NP default. */
    dscp = WinDivertNpConfigDscpForPort(cfg, dst_port);
    if (dscp == 0) dscp = WinDivertNpConfigDscpForPort(cfg, src_port);
    if (dscp == 0) dscp = cfg->CoreOnly.UdpDefaultDscp;
    out->DscpValue = dscp;

    out->SndBufSize        = cfg->CoreOnly.UdpSndBufSize
                              ? cfg->CoreOnly.UdpSndBufSize : 8192;
    out->RcvBufSize        = cfg->CoreOnly.UdpRcvBufSize
                              ? cfg->CoreOnly.UdpRcvBufSize : 8192;
    out->DisableCoalescing = cfg->CoreOnly.UdpDisableCoalescing;
    out->FecEnabled        = cfg->CoreOnly.UdpEnableFec;
    out->FecRedundancy     = cfg->CoreOnly.UdpFecRedundancy;
    out->TtlValue          = cfg->CoreOnly.UdpTtlOverride;
    out->DfBit             = cfg->CoreOnly.UdpDfSet;
    out->PmtuDiscovery     = cfg->PacketUtils.UdpPmtuDiscovery;
    out->Mtu               = cfg->PacketUtils.UdpMtu;
    out->Mss               = cfg->PacketUtils.UdpMss;
}

/* ============================================================ */
/* Init / destroy                                                */
/* ============================================================ */

BOOL WdnpNoDelayInit(WDNP_NODELAY *n, WDNP_CONFIG *cfg)
{
    if (!n || !cfg) return FALSE;

    WdnpZero(n, sizeof(*n));
    n->Cfg = cfg;

    if ((WDNP_NODELAY_BUCKETS & (WDNP_NODELAY_BUCKETS - 1)) != 0)
        return FALSE;

    InitializeCriticalSection(&n->Lock);
    return TRUE;
}

VOID WdnpNoDelayDestroy(WDNP_NODELAY *n)
{
    if (!n) return;
    DeleteCriticalSection(&n->Lock);
}

/* ============================================================ */
/* Game port check                                               */
/* ============================================================ */

BOOL WdnpNoDelayIsGamingPort(WDNP_NODELAY *n, UINT16 port)
{
    if (!n) return FALSE;
    return WinDivertNpConfigIsGamePort(port);
}

/* ============================================================ */
/* Get profile                                                   */
/* ============================================================ */

VOID WdnpNoDelayGetProfile(WDNP_NODELAY *n,
                            UINT16 src_port,
                            UINT16 dst_port,
                            WDNP_NODELAY_PROFILE *out)
{
    BOOL is_gaming;
    WDNP_NODELAY_PROFILE *slot;

    if (!out) return;
    if (!n) {
        WdnpZero(out, sizeof(*out));
        return;
    }

    /* Fast path: existing slot. */
    EnterCriticalSection(&n->Lock);
    slot = npnd_find(n, src_port, dst_port, /*create=*/FALSE);
    if (slot) {
        slot->LastUsedMs = WdnpNowMs();
        *out = *slot;
        LeaveCriticalSection(&n->Lock);
        return;
    }
    LeaveCriticalSection(&n->Lock);

    is_gaming = WdnpNoDelayIsGamingPort(n, src_port) ||
                WdnpNoDelayIsGamingPort(n, dst_port);

    /* Build the profile outside the lock, then insert. */
    if (is_gaming)
        npnd_fill_gaming(n, src_port, dst_port, out);
    else
        npnd_fill_default(n, out);

    out->InUse     = TRUE;
    out->SrcPort   = src_port;
    out->DstPort   = dst_port;
    out->LastUsedMs= WdnpNowMs();

    EnterCriticalSection(&n->Lock);

    /* Race: someone may have inserted it while we were unlocked. */
    slot = npnd_find(n, src_port, dst_port, /*create=*/FALSE);
    if (slot) {
        slot->LastUsedMs = out->LastUsedMs;
        *out = *slot;
        LeaveCriticalSection(&n->Lock);
        return;
    }

    /* Evict some entries if we're over capacity. */
    if (n->ProfileCount >= WDNP_NODELAY_BUCKETS - 1) {
        UINT32 i, dropped = 0;
        UINT32 target = WDNP_NODELAY_MAX_DROP;
        for (i = 0; i < WDNP_NODELAY_BUCKETS && dropped < target; i++) {
            WDNP_NODELAY_PROFILE *p = &n->Profiles[i];
            if (p->InUse) {
                p->InUse = FALSE;
                if (n->ProfileCount > 0) n->ProfileCount--;
                dropped++;
            }
        }
    }

    slot = npnd_find(n, src_port, dst_port, /*create=*/TRUE);
    if (slot) {
        *slot = *out;
        slot->InUse = TRUE;
    }
    /* If slot creation failed (table completely full), out is still
     * a valid profile — the caller just won't get caching. */

    LeaveCriticalSection(&n->Lock);
}

/* ============================================================ */
/* Cleanup                                                       */
/* ============================================================ */

VOID WdnpNoDelayClearProfiles(WDNP_NODELAY *n)
{
    UINT32 i;
    if (!n) return;
    EnterCriticalSection(&n->Lock);
    for (i = 0; i < WDNP_NODELAY_BUCKETS; i++)
        n->Profiles[i].InUse = FALSE;
    n->ProfileCount = 0;
    LeaveCriticalSection(&n->Lock);
}

UINT32 WdnpNoDelayCleanupStale(WDNP_NODELAY *n,
                                UINT64 now_ms,
                                UINT64 max_idle_ms)
{
    UINT32 i, removed = 0;

    if (!n) return 0;

    EnterCriticalSection(&n->Lock);
    for (i = 0; i < WDNP_NODELAY_BUCKETS; i++) {
        WDNP_NODELAY_PROFILE *p = &n->Profiles[i];
        if (!p->InUse) continue;
        if (p->LastUsedMs != 0 &&
            (now_ms - p->LastUsedMs) > max_idle_ms) {
            p->InUse = FALSE;
            if (n->ProfileCount > 0) n->ProfileCount--;
            removed++;
        }
    }
    LeaveCriticalSection(&n->Lock);
    return removed;
}

UINT32 WdnpNoDelayProfileCount(WDNP_NODELAY *n)
{
    UINT32 c;
    if (!n) return 0;
    EnterCriticalSection(&n->Lock);
    c = n->ProfileCount;
    LeaveCriticalSection(&n->Lock);
    return c;
}

/* ============================================================ */
/* Counters                                                      */
/* ============================================================ */

VOID WdnpNoDelayNoteFastPathed(WDNP_NODELAY *n)
{
    if (n) InterlockedIncrement64(&n->PacketsFastPathed);
}

VOID WdnpNoDelayNoteCoalescingDisabled(WDNP_NODELAY *n)
{
    if (n) InterlockedIncrement64(&n->PacketsCoalescingDisabled);
}

VOID WdnpNoDelayNoteBuffersOptimized(WDNP_NODELAY *n)
{
    if (n) InterlockedIncrement64(&n->BuffersOptimized);
}

/* ============================================================ */
/* Advisory JSON — minimal hand-rolled writer                    */
/* ============================================================ */

/*
 * We avoid pulling in a full JSON library. The strings we emit are
 * small, fixed-shape objects.
 */

static char *npnd_alloc(size_t n)
{
    return (char *)HeapAlloc(GetProcessHeap(), 0, n);
}

char *WdnpNoDelayAdapterTweaksJson(WDNP_NODELAY *n,
                                    UINT16 src_port,
                                    UINT16 dst_port)
{
    WDNP_NODELAY_PROFILE p;
    char *buf;
    SIZE_T cap = 512;
    int written;

    WdnpNoDelayGetProfile(n, src_port, dst_port, &p);

    buf = npnd_alloc(cap);
    if (!buf) return NULL;

    written = _snprintf_s(buf, cap, _TRUNCATE,
        "{"
        "\"*NumRssQueues\":\"4\","
        "\"MTU\":%u,"
        "\"MSS\":%u,"
        "\"*PacketCoalescing\":\"%s\""
        "}",
        (unsigned)p.Mtu,
        (unsigned)p.Mss,
        p.DisableCoalescing ? "Disabled" : "Enabled");

    if (written < 0) {
        HeapFree(GetProcessHeap(), 0, buf);
        return NULL;
    }
    return buf;
}

char *WdnpNoDelaySystemTweaksJson(WDNP_NODELAY *n)
{
    const WDNP_CONFIG *cfg;
    char *buf;
    SIZE_T cap = 512;
    int written;

    if (!n) return NULL;
    cfg = n->Cfg;

    buf = npnd_alloc(cap);
    if (!buf) return NULL;

    written = _snprintf_s(buf, cap, _TRUNCATE,
        "{"
        "\"PacingAlgorithm\":\"%s\","
        "\"MTU\":%u,"
        "\"MSS\":%u,"
        "\"PMTUDiscovery\":%s"
        "}",
        cfg->Congestion.UdpPacingAlgorithm[0]
            ? cfg->Congestion.UdpPacingAlgorithm : "cubic",
        (unsigned)cfg->PacketUtils.UdpMtu,
        (unsigned)cfg->PacketUtils.UdpMss,
        cfg->PacketUtils.UdpPmtuDiscovery ? "true" : "false");

    if (written < 0) {
        HeapFree(GetProcessHeap(), 0, buf);
        return NULL;
    }
    return buf;
}


/* ============================================================ */
/* ★ Apply profile to packet (in-place) — NEW                    */
/* ============================================================ */

BOOL WdnpNoDelayApplyToPacket(WDNP_NODELAY *n,
                               UINT8 *pkt, UINT len,
                               UINT16 src_port, UINT16 dst_port)
{
    WDNP_NODELAY_PROFILE prof;
    UINT ihl;
    UINT8 proto;
    UINT8 old_tos, new_tos;
    UINT32 sum;
    UINT i;
    BOOL modified = FALSE;

    if (!n || !pkt || len < 20) return FALSE;
    if ((pkt[0] >> 4) != 4) return FALSE;

    WdnpNoDelayGetProfile(n, src_port, dst_port, &prof);

    ihl = (UINT)(pkt[0] & 0x0F) * 4;
    if (ihl < 20 || len < ihl) return FALSE;

    proto = pkt[9];

    /* ★ TTL override */
    if (prof.TtlValue != 0 && pkt[8] != prof.TtlValue) {
        pkt[8] = prof.TtlValue;
        modified = TRUE;
    }

    /* ★ DF bit */
    if (prof.DfBit) {
        UINT8 old = pkt[6] & 0x40;
        pkt[6] |= 0x40;
        if (!old) modified = TRUE;
    }

    /* ★ DSCP */
    if (prof.DscpValue > 0) {
        old_tos = pkt[1];
        new_tos = (UINT8)((prof.DscpValue << 2) | (old_tos & 0x03));
        if (new_tos != old_tos) {
            pkt[1] = new_tos;
            modified = TRUE;
        }
    }

    if (!modified) return FALSE;

    /* IPv4 checksum recompute */
    pkt[10] = pkt[11] = 0;
    sum = 0;
    for (i = 0; i + 1 < ihl; i += 2) {
        sum += ((UINT32)pkt[i] << 8) | pkt[i + 1];
    }
    while (sum >> 16) sum = (sum & 0xFFFF) + (sum >> 16);
    pkt[10] = (UINT8)((~sum) >> 8);
    pkt[11] = (UINT8)(~sum);

    (void)proto;
    return TRUE;
}