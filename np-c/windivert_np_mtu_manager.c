/*
 * windivert_np_mtu_manager.c
 *
 * Path-MTU tracking per destination.
 *
 * States are open-addressed keyed by IPv4 dst address. Every entry
 * carries the last observed PMTU, a black-hole flag, and a "last
 * seen" timestamp for GC.
 *
 * The manager never shrinks an entry below WDNP_MIN_SAFE_MTU, and
 * rejects ICMP reports outside [MIN_REASONABLE_MTU, base_mtu].
 *
 * Packet ownership: NONE.
 */

#ifndef UNICODE
#define UNICODE
#endif

#include <winsock2.h>
#include <windows.h>

#include "windivert_np_mtu_manager.h"

/* ============================================================ */
/* Hashing                                                       */
/* ============================================================ */

static UINT32 npmtu_hash(UINT32 x, UINT32 mask)
{
    x *= 2654435761u;
    x ^= x >> 16;
    return x & mask;
}

/* ============================================================ */
/* State table                                                   */
/* ============================================================ */

static WDNP_MTU_STATE *npmtu_find(WDNP_MTU_MANAGER *m,
                                   UINT32 dst_ip,
                                   BOOL create)
{
    UINT32 mask = WDNP_MTU_BUCKETS - 1;
    UINT32 h = npmtu_hash(dst_ip, mask);
    UINT32 i;
    WDNP_MTU_STATE *free_slot = NULL;

    for (i = 0; i < WDNP_MTU_PROBE_LIMIT; i++) {
        WDNP_MTU_STATE *s = &m->States[(h + i) & mask];

        if (s->InUse && s->DstIP == dst_ip)
            return s;

        if (!s->InUse && !free_slot)
            free_slot = s;
    }

    if (create && free_slot) {
        UINT16 base = m->Cfg->PacketUtils.UdpMtu;
        if (base < WDNP_MIN_SAFE_MTU) base = WDNP_MIN_SAFE_MTU;

        free_slot->InUse             = TRUE;
        free_slot->DstIP             = dst_ip;
        free_slot->CurrentMtu        = base;
        free_slot->BlackHoleDetected = FALSE;
        free_slot->LastSeenMs        = 0;
        m->StateCount++;
        return free_slot;
    }
    return NULL;
}

/* ============================================================ */
/* Init / destroy                                                */
/* ============================================================ */

BOOL WdnpMtuInit(WDNP_MTU_MANAGER *m, WDNP_CONFIG *cfg)
{
    if (!m || !cfg) return FALSE;

    WdnpZero(m, sizeof(*m));
    m->Cfg = cfg;

    /* Bucket count must be a power of two. */
    if ((WDNP_MTU_BUCKETS & (WDNP_MTU_BUCKETS - 1)) != 0)
        return FALSE;

    InitializeCriticalSection(&m->Lock);
    return TRUE;
}

VOID WdnpMtuDestroy(WDNP_MTU_MANAGER *m)
{
    if (!m) return;
    DeleteCriticalSection(&m->Lock);
}

/* ============================================================ */
/* DF                                                             */
/* ============================================================ */

BOOL WdnpMtuShouldSetDf(WDNP_MTU_MANAGER *m)
{
    if (!m) return FALSE;
    return m->Cfg->PacketUtils.UdpPmtuDiscovery ? TRUE : FALSE;
}

/* ============================================================ */
/* Read                                                          */
/* ============================================================ */

UINT16 WdnpMtuGetEffective(WDNP_MTU_MANAGER *m, UINT32 dst_ip)
{
    UINT16 mtu;

    if (!m) return 1500;

    EnterCriticalSection(&m->Lock);
    {
        WDNP_MTU_STATE *s = npmtu_find(m, dst_ip, /*create=*/FALSE);
        if (s && s->InUse) {
            mtu = s->CurrentMtu;
        } else {
            mtu = m->Cfg->PacketUtils.UdpMtu;
            if (mtu < WDNP_MIN_SAFE_MTU) mtu = WDNP_MIN_SAFE_MTU;
        }
    }
    LeaveCriticalSection(&m->Lock);
    return mtu;
}

UINT WdnpMtuGetEffectiveMss(WDNP_MTU_MANAGER *m, UINT32 dst_ip)
{
    UINT16 mtu = WdnpMtuGetEffective(m, dst_ip);
    if (mtu <= 28) return 0;
    return (UINT)mtu - 28u;
}

UINT WdnpMtuClampPayload(WDNP_MTU_MANAGER *m,
                          UINT32 dst_ip,
                          UINT desired_size)
{
    UINT mss = WdnpMtuGetEffectiveMss(m, dst_ip);
    return (desired_size < mss) ? desired_size : mss;
}

/* ============================================================ */
/* ICMP handling                                                 */
/* ============================================================ */

VOID WdnpMtuOnIcmpNeedFragment(WDNP_MTU_MANAGER *m,
                                UINT32 dst_ip,
                                UINT16 next_hop_mtu)
{
    UINT16 base_mtu;
    UINT16 new_mtu;
    BOOL   suspicious;
    UINT64 now_ms;

    if (!m) return;

    base_mtu = m->Cfg->PacketUtils.UdpMtu;
    if (base_mtu < WDNP_MIN_SAFE_MTU) base_mtu = WDNP_MIN_SAFE_MTU;

    /* ── Validate incoming value ── */
    if (next_hop_mtu < WDNP_MIN_REASONABLE_MTU) return;
    if (next_hop_mtu > base_mtu) return;

    now_ms = WdnpNowMs();

    EnterCriticalSection(&m->Lock);

    {
        WDNP_MTU_STATE *s = npmtu_find(m, dst_ip, /*create=*/TRUE);
        if (!s) {
            LeaveCriticalSection(&m->Lock);
            return;
        }

        s->LastSeenMs = now_ms;

        /*
         * Black-hole heuristic: an MTU below the IPv4 safe floor is
         * almost always an intermediate device that can't fragment.
         * Only treated as a black hole when explicitly enabled.
         */
        suspicious = (next_hop_mtu < WDNP_MIN_SAFE_MTU) &&
                     m->Cfg->PacketUtils.UdpPmtuBhDetect;

        if (suspicious) {
            s->BlackHoleDetected = TRUE;
            new_mtu = WDNP_MIN_SAFE_MTU;
        } else {
            new_mtu = next_hop_mtu;
        }

        /* Clamp both ways. */
        if (new_mtu < WDNP_MIN_SAFE_MTU) new_mtu = WDNP_MIN_SAFE_MTU;
        if (new_mtu > base_mtu)         new_mtu = base_mtu;

        s->CurrentMtu = new_mtu;
    }

    LeaveCriticalSection(&m->Lock);
}

/* ============================================================ */
/* Probe handling                                                */
/* ============================================================ */

VOID WdnpMtuOnProbeAcked(WDNP_MTU_MANAGER *m,
                          UINT32 dst_ip,
                          UINT16 probed_mtu)
{
    UINT16 base_mtu;
    UINT64 now_ms;

    if (!m) return;

    base_mtu = m->Cfg->PacketUtils.UdpMtu;
    if (base_mtu < WDNP_MIN_SAFE_MTU) base_mtu = WDNP_MIN_SAFE_MTU;

    /* Reject implausible probe values. */
    if (probed_mtu < WDNP_MIN_REASONABLE_MTU) return;
    if (probed_mtu > base_mtu) return;

    now_ms = WdnpNowMs();

    EnterCriticalSection(&m->Lock);

    {
        WDNP_MTU_STATE *s = npmtu_find(m, dst_ip, /*create=*/TRUE);
        if (!s) {
            LeaveCriticalSection(&m->Lock);
            return;
        }

        s->LastSeenMs = now_ms;

        /* Only raise, never lower. */
        if (probed_mtu > s->CurrentMtu) {
            s->CurrentMtu = probed_mtu;
            if (probed_mtu >= WDNP_MIN_SAFE_MTU)
                s->BlackHoleDetected = FALSE;
        }
    }

    LeaveCriticalSection(&m->Lock);
}

/* ============================================================ */
/* Status / cleanup                                              */
/* ============================================================ */

VOID WdnpMtuGetStatus(WDNP_MTU_MANAGER *m,
                       UINT32 dst_ip,
                       UINT16 *out_mtu,
                       BOOL   *out_blackhole,
                       BOOL   *out_cached)
{
    UINT16 mtu = 1500;
    BOOL bh = FALSE, cached = FALSE;

    if (m) {
        EnterCriticalSection(&m->Lock);
        {
            WDNP_MTU_STATE *s = npmtu_find(m, dst_ip, /*create=*/FALSE);
            if (s && s->InUse) {
                mtu    = s->CurrentMtu;
                bh     = s->BlackHoleDetected;
                cached = TRUE;
            } else {
                mtu = m->Cfg->PacketUtils.UdpMtu;
                if (mtu < WDNP_MIN_SAFE_MTU) mtu = WDNP_MIN_SAFE_MTU;
            }
        }
        LeaveCriticalSection(&m->Lock);
    }

    if (out_mtu)       *out_mtu       = mtu;
    if (out_blackhole) *out_blackhole = bh;
    if (out_cached)    *out_cached    = cached;
}

VOID WdnpMtuCleanup(WDNP_MTU_MANAGER *m, UINT32 dst_ip)
{
    if (!m) return;

    EnterCriticalSection(&m->Lock);
    {
        WDNP_MTU_STATE *s = npmtu_find(m, dst_ip, /*create=*/FALSE);
        if (s && s->InUse) {
            s->InUse = FALSE;
            s->DstIP = 0;
            if (m->StateCount > 0) m->StateCount--;
        }
    }
    LeaveCriticalSection(&m->Lock);
}

UINT32 WdnpMtuCleanupStale(WDNP_MTU_MANAGER *m,
                            UINT64 now_ms,
                            UINT64 max_idle_ms)
{
    UINT32 i, removed = 0;

    if (!m) return 0;

    EnterCriticalSection(&m->Lock);
    for (i = 0; i < WDNP_MTU_BUCKETS; i++) {
        WDNP_MTU_STATE *s = &m->States[i];
        if (!s->InUse) continue;
        if (s->LastSeenMs != 0 &&
            (now_ms - s->LastSeenMs) > max_idle_ms) {
            s->InUse = FALSE;
            s->DstIP = 0;
            if (m->StateCount > 0) m->StateCount--;
            removed++;
        }
    }
    LeaveCriticalSection(&m->Lock);
    return removed;
}

UINT32 WdnpMtuTrackedCount(WDNP_MTU_MANAGER *m)
{
    UINT32 n;
    if (!m) return 0;
    EnterCriticalSection(&m->Lock);
    n = m->StateCount;
    LeaveCriticalSection(&m->Lock);
    return n;
}