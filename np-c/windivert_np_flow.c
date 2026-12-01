/*
 * windivert_np_flow.c
 */

#ifndef UNICODE
#define UNICODE
#endif

#include <winsock2.h>
#include <windows.h>

#include "windivert_np_flow.h"
#include "windivert_np_cpusteer.h"

#define WDNP_FLOW_CLEANUP_BUCKETS_PER_TICK 256u

/* ============================================================ */
/* Internal helpers                                              */
/* ============================================================ */

static WDNP_FLOW *npflow_alloc(WDNP_FLOW_TABLE *t)
{
    WDNP_FLOW *f = NULL;

    /* FreeList is shared by packet threads and the maintenance worker. */
    EnterCriticalSection(&t->Lock);
    if (t->FreeList) {
        f = t->FreeList;
        t->FreeList = f->Next;
        t->FreeCount--;
    }
    LeaveCriticalSection(&t->Lock);

    if (f) {
        WdnpZero(f, sizeof(*f));
        InitializeSRWLock(&f->PacketLock);
        return f;
    }

    f = (WDNP_FLOW *)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY,
                               sizeof(*f));
    if (f)
        InitializeSRWLock(&f->PacketLock);
    return f;
}

/* Caller must hold t->Lock. */
static VOID npflow_free(WDNP_FLOW_TABLE *t, WDNP_FLOW *f)
{
    if (!f) return;

    f->RefCount = 0;
    f->Retired = FALSE;
    if (t->FreeCount < t->Cfg->ConnectionCore.UdpMaxFreeFlows) {
        f->Next = t->FreeList;
        t->FreeList = f;
        t->FreeCount++;
    } else {
        HeapFree(GetProcessHeap(), 0, f);
    }
}

/* Caller must hold t->Lock. */
static VOID npflow_retire_locked(WDNP_FLOW_TABLE *t, WDNP_FLOW *f)
{
    if (!f) return;
    f->Retired = TRUE;
    if (f->RefCount == 0) {
        npflow_free(t, f);
    } else {
        f->Next = t->Retired;
        t->Retired = f;
    }
}

/* ============================================================ */
/* Host accounting                                               */
/* ============================================================ */

BOOL WdnpFlowIsGamePort(const WDNP_CONFIG *cfg, UINT16 port)
{
    /* Game port ranges are owned by the shared MT configuration, not by
     * WDNP_CFG_GAME_BUBBLE. Reuse the canonical MT lookup so configured
     * inbound/outbound game ranges remain effective without duplicating
     * configuration state in GameBubble. */
    if (cfg && WinDivertNpConfigIsGamePort(port))
        return TRUE;

    if ((port >= 27014 && port <= 27050) ||
        (port >= 7000 && port <= 8000) ||
        (port >= 54000 && port <= 54012) ||
        (port >= 27016 && port <= 27024) ||
        (port >= 5055 && port <= 5057))
        return TRUE;

    switch (port) {
    case 3074: case 3478: case 3479: case 3480:
    case 25565: case 3659: case 9339: case 10012:
    case 8088:
        return TRUE;
    default:
        return FALSE;
    }
}

static UINT32 npflow_host_hash(UINT32 src_ip, UINT32 table_size)
{
    UINT32 h = src_ip * 2654435761u;
    return h & (table_size - 1);
}

static struct WDNP_HOST_ENTRY *
npflow_host_find(WDNP_FLOW_TABLE *t, UINT32 src_ip, BOOL create)
{
    UINT32 table_size = (UINT32)(sizeof(t->Hosts) / sizeof(t->Hosts[0]));
    UINT32 mask = table_size - 1;
    UINT32 h = npflow_host_hash(src_ip, table_size);
    UINT32 i;
    struct WDNP_HOST_ENTRY *free_slot = NULL;

    for (i = 0; i < 32; i++) {
        struct WDNP_HOST_ENTRY *e = &t->Hosts[(h + i) & mask];

        if (e->InUse && e->SrcIP == src_ip)
            return e;

        if (!e->InUse) {
            if (!free_slot) free_slot = e;
        }
    }

    if (create && free_slot) {
        free_slot->InUse = TRUE;
        free_slot->SrcIP = src_ip;
        free_slot->FlowCount = 0;
        free_slot->HalfOpenCount = 0;
        free_slot->OrphanCount = 0;
        free_slot->LastSeenMs = 0;
        free_slot->RateTokens = 0;
        free_slot->RateLastRefillMs = WdnpNowMs();
        t->HostCount++;
        return free_slot;
    }
    return NULL;
}

BOOL WdnpFlowTableAcquireHostSlot(WDNP_FLOW_TABLE *t,
                                   UINT32 src_ip,
                                   UINT64 now_ms,
                                   BOOL   is_half_open)
{
    struct WDNP_HOST_ENTRY *e;
    BOOL ok = FALSE;

    if (!t) return FALSE;

    EnterCriticalSection(&t->Lock);

    e = npflow_host_find(t, src_ip, /*create=*/TRUE);
    if (e) {
        e->LastSeenMs = now_ms;

        if (is_half_open) {
            if (e->HalfOpenCount < t->Cfg->ConnectionCore.UdpHalfOpenLimit) {
                e->HalfOpenCount++;
                ok = TRUE;
            }
        } else {
            if (e->FlowCount < t->Cfg->ConnectionCore.UdpMaxFlowsPerHost) {
                e->FlowCount++;
                ok = TRUE;
            }
        }
    }

    LeaveCriticalSection(&t->Lock);
    return ok;
}

VOID WdnpFlowTableReleaseHostSlot(WDNP_FLOW_TABLE *t, UINT32 src_ip,
                                  BOOL is_half_open)
{
    struct WDNP_HOST_ENTRY *e;

    if (!t) return;

    EnterCriticalSection(&t->Lock);

    e = npflow_host_find(t, src_ip, /*create=*/FALSE);
    if (e) {
        if (is_half_open) {
            if (e->HalfOpenCount > 0) e->HalfOpenCount--;
        } else {
            if (e->FlowCount > 0) e->FlowCount--;
        }
        e->LastSeenMs = WdnpNowMs();
    }

    LeaveCriticalSection(&t->Lock);
}

UINT32 WdnpFlowTableHostFlowCount(WDNP_FLOW_TABLE *t, UINT32 src_ip)
{
    struct WDNP_HOST_ENTRY *e;
    UINT32 n = 0;

    if (!t) return 0;

    EnterCriticalSection(&t->Lock);
    e = npflow_host_find(t, src_ip, /*create=*/FALSE);
    if (e) n = e->FlowCount;
    LeaveCriticalSection(&t->Lock);
    return n;
}

/* ============================================================ */
/* ★ NEW — per-host rate limiting                                */
/* ============================================================ */

BOOL WdnpFlowTableHostRateLimit(WDNP_FLOW_TABLE *t,
                                 UINT32 src_ip,
                                 UINT64 now_ms)
{
    struct WDNP_HOST_ENTRY *e;
    LONG64 tokens, max_tokens, refill;
    UINT64 elapsed;
    BOOL allowed = TRUE;

    if (!t) return TRUE;
    if (!t->Cfg->ConnectionCore.UdpConnectionRateLimiting) return TRUE;

    EnterCriticalSection(&t->Lock);
    e = npflow_host_find(t, src_ip, TRUE);
    if (!e) {
        LeaveCriticalSection(&t->Lock);
        return TRUE;
    }

    max_tokens = (LONG64)t->Cfg->ConnectionCore.UdpConnectionRateLimit;

    elapsed = now_ms - (UINT64)e->RateLastRefillMs;
    if (elapsed > 0) {
        refill = (LONG64)((elapsed * (UINT64)max_tokens) / 1000ULL);
        if (refill > 0) {
            tokens = InterlockedExchangeAdd64(&e->RateTokens, refill);
            tokens += refill;
            if (tokens > max_tokens)
                InterlockedExchange64(&e->RateTokens, max_tokens);
        }
        InterlockedExchange64(&e->RateLastRefillMs, (LONG64)now_ms);
    }

    tokens = InterlockedCompareExchange64(&e->RateTokens, 0, 0);
    if (tokens < 1) {
        allowed = FALSE;
    } else {
        InterlockedDecrement64(&e->RateTokens);
    }

    LeaveCriticalSection(&t->Lock);
    return allowed;
}

UINT32 WdnpFlowTableCleanupHosts(WDNP_FLOW_TABLE *t,
                                 UINT64 now_ms,
                                 UINT64 max_idle_ms)
{
    UINT32 table_size, i, removed = 0;

    if (!t) return 0;

    table_size = (UINT32)(sizeof(t->Hosts) / sizeof(t->Hosts[0]));

    EnterCriticalSection(&t->Lock);
    for (i = 0; i < table_size; i++) {
        struct WDNP_HOST_ENTRY *e = &t->Hosts[i];
        if (!e->InUse) continue;
        if (e->FlowCount > 0 || e->HalfOpenCount > 0) continue;
        if (e->LastSeenMs != 0 &&
            (now_ms - e->LastSeenMs) > max_idle_ms) {
            e->InUse = FALSE;
            e->SrcIP = 0;
            removed++;
            if (t->HostCount > 0) t->HostCount--;
        }
    }
    LeaveCriticalSection(&t->Lock);

    return removed;
}

/* ============================================================ */
/* Init / destroy                                                */
/* ============================================================ */

BOOL WdnpFlowTableInit(WDNP_FLOW_TABLE *t, WDNP_CONFIG *cfg)
{
    UINT32 table_size;

    if (!t || !cfg) return FALSE;

    WdnpZero(t, sizeof(*t));

    if ((WDNP_FLOW_BUCKETS & (WDNP_FLOW_BUCKETS - 1)) != 0)
        return FALSE;

    table_size = (UINT32)(sizeof(t->Hosts) / sizeof(t->Hosts[0]));
    if ((table_size & (table_size - 1)) != 0)
        return FALSE;

    t->Cfg = cfg;
    InitializeCriticalSection(&t->Lock);
    return TRUE;
}

VOID WdnpFlowTableDestroy(WDNP_FLOW_TABLE *t)
{
    UINT32 i;
    WDNP_FLOW *f, *next;

    if (!t) return;

    EnterCriticalSection(&t->Lock);

    for (i = 0; i < WDNP_FLOW_BUCKETS; i++) {
        f = t->Buckets[i];
        while (f) {
            next = f->Next;
            HeapFree(GetProcessHeap(), 0, f);
            f = next;
        }
        t->Buckets[i] = NULL;
    }

    f = t->FreeList;
    while (f) {
        next = f->Next;
        HeapFree(GetProcessHeap(), 0, f);
        f = next;
    }
    t->FreeList = NULL;

    f = t->Retired;
    while (f) {
        next = f->Next;
        HeapFree(GetProcessHeap(), 0, f);
        f = next;
    }
    t->Retired = NULL;
    t->FreeCount = 0;
    t->Count = 0;

    LeaveCriticalSection(&t->Lock);
    DeleteCriticalSection(&t->Lock);
}

/* ============================================================ */
/* Flow snapshot                                                 */
/* ============================================================ */

static VOID npflow_apply_config(WDNP_FLOW *f, const WDNP_FLOW_KEY *k,
                                 const WDNP_CONFIG *cfg, UINT64 now_ms)
{
    f->Key             = *k;
    f->State           = WDNP_FLOW_ACTIVE;
    f->CreatedAtMs     = now_ms;
    f->LastActivityMs  = now_ms;
    f->FinWaitDeadlineMs      = 0;
    f->AbortDeadlineMs        = 0;
    f->PersistDeadlineMs      = 0;
    f->LingerDeadlineMs       = 0;
    f->UserTimeoutDeadlineMs  = 0;
    f->AbortTimeoutMs   = cfg->ConnectionCore.UdpAbortTimeout;
    f->PersistTimeoutMs = cfg->ConnectionCore.UdpPersistTimeout;
    f->LingerEnabled    = cfg->ConnectionCore.UdpEnableLingerOnClose;
    f->LingerTimeoutMs  = f->LingerEnabled ?
                          cfg->ConnectionCore.UdpLingerTimeout : 0;

    if (cfg->ConnectionCore.UdpEnableConnectionTimeout ||
        cfg->ConnectionCore.UdpUseUserTimeout) {
        f->State = WDNP_FLOW_CONNECTING;
    }

    f->ConnectTimeoutMs = cfg->ConnectionCore.UdpEnableConnectionTimeout ?
        cfg->ConnectionCore.UdpInitialConnectTimeout : 0;
    f->UserTimeoutMs = cfg->ConnectionCore.UdpUseUserTimeout ?
        cfg->ConnectionCore.UdpConnectTimeout : 0;

    f->ConnectDeadlineMs = f->ConnectTimeoutMs ?
        now_ms + f->ConnectTimeoutMs : 0;
    /* User timeout is a connection-establishment deadline, not a lifetime
     * for an already-active UDP flow. WdnpFlowTouch clears it on activation. */
    f->UserTimeoutDeadlineMs =
        (f->State == WDNP_FLOW_CONNECTING && f->UserTimeoutMs) ?
        now_ms + f->UserTimeoutMs : 0;

    f->TxSeq             = 0;
    f->RxSeq             = 0;
    f->HighestRx         = 0;
    f->Cwnd              = 10 * 1500;
    f->Ssthresh          = cfg->Congestion.UdpSsthresh;
    f->RttMs             = (double)cfg->CoreOnly.UdpBaseRttMs;
    f->LossCount         = 0;
    f->Retransmits       = 0;
    f->RetransmitTimeoutMs = (double)cfg->Retransmission.UdpInitialRto;

    f->ReliabilityEnabled  = cfg->EnableReliability;
    f->FecEnabled          = cfg->CoreOnly.UdpEnableFec;
    f->FecRatio            = cfg->CoreOnly.UdpFecRedundancy;
    f->AckInterval         = cfg->AckManager.UdpAckInterval;
    f->SndBufSize          = cfg->CoreOnly.UdpSndBufSize;
    f->RcvBufSize          = cfg->CoreOnly.UdpRcvBufSize;
    f->DynamicBufferScaling= cfg->CoreOnly.UdpDynamicBufferScaling;

    {
        UINT8 dscp = WinDivertNpConfigDscpForPort(cfg, k->DstPort);
        if (dscp == 0) dscp = WinDivertNpConfigDscpForPort(cfg, k->SrcPort);

        /* FIX: UdpDefaultDscp فقط روی پورت‌های Game اعمال شود.
         * قبلاً هر ترافیک غیر-Game (Steam TCP 443، Speedtest، وب)
         * با DSCP=EF(46) علامت می‌خورد و در برخی ISP/سرور Drop می‌شد.
         * CS2 سالم بود چون پورت 27015 در GamePorts است. */
        if (dscp == 0 &&
            (WdnpFlowIsGamePort(cfg, k->SrcPort) ||
             WdnpFlowIsGamePort(cfg, k->DstPort))) {
            dscp = cfg->CoreOnly.UdpDefaultDscp;
            if (dscp == 0) dscp = 40; /* CS5 fallback برای Game */
        }
        f->DscpValue = dscp;
    }

    f->DfBit     = cfg->CoreOnly.UdpDfSet;
    f->TtlValue  = cfg->CoreOnly.UdpTtlOverride;

    /* ★ NEW — MSS/MTU */
    f->Mtu = cfg->PacketUtils.UdpMtu  ? cfg->PacketUtils.UdpMtu : 1500;
    f->Mss = cfg->PacketUtils.UdpMss  ? cfg->PacketUtils.UdpMss
                                       : (UINT16)(f->Mtu - 28);

    /* ★ NEW — Pacing state */
    f->PacingTokens       = (LONG64)cfg->Congestion.UdpInitialBurst * 1500;
    f->PacingLastRefillMs = (LONG64)now_ms;

    /* ★ NEW — Rate limiting */
    f->RateTokens         = (LONG64)cfg->ConnectionCore.UdpConnectionRateLimit;
    f->RateLastRefillMs   = (LONG64)now_ms;

    /* ★ NEW — Process */
    f->OwnerProcessId   = 0;
    f->ProcessOptimized = FALSE;
	
	/* ★★ CPU Steering hint (default: unknown) */
    f->CpuClass = (WdnpFlowIsGamePort(cfg, k->SrcPort) ||
                   WdnpFlowIsGamePort(cfg, k->DstPort)) ?
                  WDNP_CPU_CLASS_GAMING : WDNP_CPU_CLASS_ANY;

    /* Abort/Persist/Linger are state deadlines. Arm them only when the
     * flow enters ABORTING/PERSIST/FIN_WAIT, not at flow creation. */
}

/* ============================================================ */
/* Lookup / create                                               */
/* ============================================================ */

WDNP_FLOW *WdnpFlowLookupOrCreate(WDNP_FLOW_TABLE *t,
                                   const WDNP_FLOW_KEY *k)
{
    UINT32 h;
    WDNP_FLOW *f, *newflow;
    UINT64 now_ms;

    if (!t || !k) return NULL;

    /* ★ UdpMaxUserPort */
    if (t->Cfg->ConnectionCore.UdpMaxUserPort > 0 &&
        k->SrcPort > t->Cfg->ConnectionCore.UdpMaxUserPort)
        return NULL;

    /* ★ UdpConnectionRateLimiting */
    if (t->Cfg->ConnectionCore.UdpConnectionRateLimiting) {
        now_ms = WdnpNowMs();
        if (!WdnpFlowTableHostRateLimit(t, k->SrcIP[0], now_ms))
            return NULL;
    }

    h = WdnpKeyHash(k) & (WDNP_FLOW_BUCKETS - 1);
    now_ms = WdnpNowMs();

    /* ---- fast path: existing flow ---- */
    EnterCriticalSection(&t->Lock);

    for (f = t->Buckets[h]; f; f = f->Next) {
        if (WdnpKeyEqual(&f->Key, k)) {
            InterlockedExchange64((volatile LONG64 *)&f->LastActivityMs,
                                  (LONG64)now_ms);
            f->RefCount++;
            LeaveCriticalSection(&t->Lock);
            return f;
        }
    }

    /* ---- global limit ---- */
    if (t->Count >= t->Cfg->ConnectionCore.UdpMaxFlows) {
        LeaveCriticalSection(&t->Lock);
        return NULL;
    }
    if (t->Cfg->ConnectionCore.UdpEndpointLimit > 0 &&
        t->Count >= t->Cfg->ConnectionCore.UdpEndpointLimit) {
        LeaveCriticalSection(&t->Lock);
        return NULL;
    }
    if (t->Cfg->ConnectionCore.UdpConnectionLimit > 0 &&
        t->Count >= t->Cfg->ConnectionCore.UdpConnectionLimit) {
        LeaveCriticalSection(&t->Lock);
        return NULL;
    }

    LeaveCriticalSection(&t->Lock);

    /* ---- host limits ---- */
    if (!WdnpFlowTableAcquireHostSlot(t, k->SrcIP[0], now_ms,
                                       /*is_half_open=*/TRUE)) {
        return NULL;
    }

    /* ---- allocate + insert ---- */
    newflow = npflow_alloc(t);
    if (!newflow) {
        WdnpFlowTableReleaseHostSlot(t, k->SrcIP[0], TRUE);
        return NULL;
    }

    npflow_apply_config(newflow, k, t->Cfg, now_ms);

    EnterCriticalSection(&t->Lock);

    for (f = t->Buckets[h]; f; f = f->Next) {
        if (WdnpKeyEqual(&f->Key, k)) {
            npflow_free(t, newflow);
            f->LastActivityMs = now_ms;
            f->RefCount++;
            LeaveCriticalSection(&t->Lock);
            WdnpFlowTableReleaseHostSlot(t, k->SrcIP[0], TRUE);
            return f;
        }
    }

    /* Re-check global limits under the insertion lock. The first check is
     * only an allocation fast-path; concurrent creators may have filled the
     * table while this thread reserved its host slot and allocated memory. */
    if (t->Count >= t->Cfg->ConnectionCore.UdpMaxFlows ||
        (t->Cfg->ConnectionCore.UdpEndpointLimit > 0 &&
         t->Count >= t->Cfg->ConnectionCore.UdpEndpointLimit) ||
        (t->Cfg->ConnectionCore.UdpConnectionLimit > 0 &&
         t->Count >= t->Cfg->ConnectionCore.UdpConnectionLimit)) {
        npflow_free(t, newflow);
        LeaveCriticalSection(&t->Lock);
        WdnpFlowTableReleaseHostSlot(t, k->SrcIP[0], TRUE);
        return NULL;
    }

    newflow->RefCount = 1; /* caller owns the first reference */
    newflow->Next = t->Buckets[h];
    t->Buckets[h] = newflow;
    t->Count++;
    if (t->Count > t->PeakCount) t->PeakCount = t->Count;

    /* Convert half-open reservation atomically with insertion so cleanup
     * cannot remove the just-inserted flow before its host slot is promoted. */
    {
        struct WDNP_HOST_ENTRY *e =
            npflow_host_find(t, k->SrcIP[0], /*create=*/FALSE);
        if (e) {
            if (e->HalfOpenCount > 0) e->HalfOpenCount--;
            e->FlowCount++;
        }
    }
    LeaveCriticalSection(&t->Lock);
    return newflow;
}

/* ============================================================ */
/* Remove                                                        */
/* ============================================================ */

VOID WdnpFlowRemove(WDNP_FLOW_TABLE *t, const WDNP_FLOW_KEY *k)
{
    UINT32 h;
    WDNP_FLOW *f, *prev = NULL;

    if (!t || !k) return;

    h = WdnpKeyHash(k) & (WDNP_FLOW_BUCKETS - 1);

    EnterCriticalSection(&t->Lock);

    f = t->Buckets[h];
    while (f) {
        if (WdnpKeyEqual(&f->Key, k)) {
            if (prev) prev->Next = f->Next;
            else      t->Buckets[h] = f->Next;

            {
                UINT32 src_ip = f->Key.SrcIP[0];
                t->Count--;
                npflow_retire_locked(t, f);
                LeaveCriticalSection(&t->Lock);
                WdnpFlowTableReleaseHostSlot(t, src_ip, FALSE);
            }
            return;
        }
        prev = f;
        f = f->Next;
    }

    LeaveCriticalSection(&t->Lock);
}

/* ============================================================ */
/* Expiry                                                        */
/* ============================================================ */

static BOOL npflow_is_expired(const WDNP_FLOW *f,
                              const WDNP_CONFIG *cfg,
                              UINT64 now_ms)
{
    UINT64 timeout_ms;
    LONG state;
    UINT64 deadline;

    /* Cleanup runs under the table lock. A non-zero reference means a packet
     * worker still owns this flow; leave it linked until that worker exits. */
    if (f->RefCount > 0)
        return FALSE;

    state = InterlockedCompareExchange((volatile LONG *)&f->State, 0, 0);

    if (!cfg->ConnectionCore.UdpDisableFlowTimeout) {
        UINT64 last_activity = (UINT64)InterlockedCompareExchange64(
            (volatile LONG64 *)&f->LastActivityMs, 0, 0);
        timeout_ms = (UINT64)cfg->ConnectionCore.UdpFlowTimeout * 1000ULL;
        if (timeout_ms > 0 && now_ms >= last_activity &&
            (now_ms - last_activity) > timeout_ms)
            return TRUE;
    }

    if (state == WDNP_FLOW_ABORTING) {
        deadline = (UINT64)InterlockedCompareExchange64(
            (volatile LONG64 *)&f->AbortDeadlineMs, 0, 0);
        if (deadline && now_ms >= deadline) return TRUE;
    }
    if (state == WDNP_FLOW_CONNECTING) {
        deadline = (UINT64)InterlockedCompareExchange64(
            (volatile LONG64 *)&f->ConnectDeadlineMs, 0, 0);
        if (deadline && now_ms >= deadline) return TRUE;
        deadline = (UINT64)InterlockedCompareExchange64(
            (volatile LONG64 *)&f->UserTimeoutDeadlineMs, 0, 0);
        if (deadline && now_ms >= deadline) return TRUE;
    }
    if (state == WDNP_FLOW_FIN_WAIT) {
        deadline = (UINT64)InterlockedCompareExchange64(
            (volatile LONG64 *)&f->LingerDeadlineMs, 0, 0);
        if (deadline && now_ms >= deadline) return TRUE;
    }
    if (state == WDNP_FLOW_PERSIST) {
        deadline = (UINT64)InterlockedCompareExchange64(
            (volatile LONG64 *)&f->PersistDeadlineMs, 0, 0);
        if (deadline && now_ms >= deadline) return TRUE;
    }
    return FALSE;
}

UINT32 WdnpFlowCleanupExpired(WDNP_FLOW_TABLE *t, UINT64 now_ms)
{
    UINT32 i, n, removed = 0;
    WDNP_FLOW *f, *prev, *next;

    if (!t) return 0;

    EnterCriticalSection(&t->Lock);

    /* Bound lock hold time; a full 16K-bucket sweep completes in 64 ticks. */
    for (n = 0; n < WDNP_FLOW_CLEANUP_BUCKETS_PER_TICK; n++) {
        i = t->CleanupCursor;
        t->CleanupCursor = (t->CleanupCursor + 1u) & (WDNP_FLOW_BUCKETS - 1u);
        prev = NULL;
        f = t->Buckets[i];
        while (f) {
            next = f->Next;

            if (npflow_is_expired(f, t->Cfg, now_ms)) {
                if (prev) prev->Next = next;
                else      t->Buckets[i] = next;

                t->Count--;
                removed++;

                WdnpFlowTableReleaseHostSlot(t, f->Key.SrcIP[0], FALSE);
                npflow_retire_locked(t, f);
            } else {
                prev = f;
            }
            f = next;
        }
    }

    LeaveCriticalSection(&t->Lock);
    return removed;
}

/* ============================================================ */
/* Packet-path reference release                                 */
/* ============================================================ */

VOID WdnpFlowRelease(WDNP_FLOW_TABLE *t, WDNP_FLOW *f)
{
    WDNP_FLOW **pp;

    if (!t || !f) return;

    EnterCriticalSection(&t->Lock);
    if (f->RefCount > 0)
        f->RefCount--;

    if (f->Retired && f->RefCount == 0) {
        pp = &t->Retired;
        while (*pp && *pp != f)
            pp = &(*pp)->Next;
        if (*pp == f) {
            *pp = f->Next;
            npflow_free(t, f);
        }
    }
    LeaveCriticalSection(&t->Lock);
}

/* ============================================================ */
/* Small helpers                                                 */
/* ============================================================ */

UINT32 WdnpFlowCount(WDNP_FLOW_TABLE *t)
{
    UINT32 n;
    if (!t) return 0;
    EnterCriticalSection(&t->Lock);
    n = t->Count;
    LeaveCriticalSection(&t->Lock);
    return n;
}

VOID WdnpFlowTouch(WDNP_FLOW *f, UINT64 now_ms)
{
    LONG state;
    if (!f) return;

    InterlockedExchange64((volatile LONG64 *)&f->LastActivityMs,
                          (LONG64)now_ms);
    state = InterlockedCompareExchange((volatile LONG *)&f->State, 0, 0);
    /* Preserve the original two-packet UDP connect semantics: the first
     * observed packet starts the deadline; a subsequent packet activates
     * the flow. PacketLock serializes this counter even for queued packets. */
    if (state == WDNP_FLOW_CONNECTING && f->PacketsObserved > 0) {
        InterlockedExchange((volatile LONG *)&f->State, WDNP_FLOW_ACTIVE);
        InterlockedExchange64((volatile LONG64 *)&f->ConnectDeadlineMs, 0);
        InterlockedExchange64((volatile LONG64 *)&f->UserTimeoutDeadlineMs, 0);
    }
    f->PacketsObserved++;
}

VOID WdnpFlowArmConnectDeadline(WDNP_FLOW *f, UINT64 now_ms)
{
    if (!f) return;
    InterlockedExchange64((volatile LONG64 *)&f->ConnectDeadlineMs,
        f->ConnectTimeoutMs ? (LONG64)(now_ms + f->ConnectTimeoutMs) : 0);
    InterlockedExchange64((volatile LONG64 *)&f->UserTimeoutDeadlineMs,
        f->UserTimeoutMs ? (LONG64)(now_ms + f->UserTimeoutMs) : 0);
    InterlockedExchange((volatile LONG *)&f->State, WDNP_FLOW_CONNECTING);
}

/* ============================================================ */
/* ★ NEW — Deadline armers                                       */
/* ============================================================ */

VOID WdnpFlowArmAbortDeadline(WDNP_FLOW *f, UINT64 now_ms)
{
    if (!f) return;
    {
        UINT64 timeout = f->AbortTimeoutMs;
        InterlockedExchange64((volatile LONG64 *)&f->AbortDeadlineMs,
                              timeout ? (LONG64)(now_ms + timeout) : 0);
    }
    InterlockedExchange((volatile LONG *)&f->State, WDNP_FLOW_ABORTING);
}

VOID WdnpFlowArmPersistDeadline(WDNP_FLOW *f, UINT64 now_ms)
{
    if (!f) return;
    InterlockedExchange64((volatile LONG64 *)&f->PersistDeadlineMs,
        f->PersistTimeoutMs ? (LONG64)(now_ms + f->PersistTimeoutMs) : 0);
    InterlockedExchange((volatile LONG *)&f->State, WDNP_FLOW_PERSIST);
}

VOID WdnpFlowArmLingerDeadline(WDNP_FLOW *f, UINT64 now_ms)
{
    if (!f) return;
    InterlockedExchange64((volatile LONG64 *)&f->LingerDeadlineMs,
        (f->LingerEnabled && f->LingerTimeoutMs) ?
        (LONG64)(now_ms + f->LingerTimeoutMs) : 0);
    InterlockedExchange((volatile LONG *)&f->State, WDNP_FLOW_FIN_WAIT);
}