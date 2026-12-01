/*
 * windivert_np_plpmtud.c
 *
 * ★ DPLPMTUD — implementation ★
 *
 * State transitions:
 *
 *   BASE:
 *     - CurrentMtu = BaseMtu (1200)
 *     - اولین probe فرستاده می‌شه: ProbeSize = BaseMtu + step
 *     - بعد از ارسال، state → SEARCHING
 *
 *   SEARCHING:
 *     - هر probe نتیجه بده:
 *       - ACKed: SuccessCount++, FailCount=0
 *         اگه SuccessCount >= CONFIRM_COUNT:
 *           CurrentMtu = ProbeSize
 *           اگه ProbeSize >= MaxMtu → SEARCH_COMPLETE
 *           وگرنه ProbeSize += step جدید
 *       - Lost: SuccessCount=0, FailCount++
 *         اگه FailCount >= FAIL_COUNT:
 *           اگه ProbeSize > CurrentMtu:
 *             ProbeSize = CurrentMtu (retreat)
 *           وگرنه: probe همین size دوباره
 *
 *   SEARCH_COMPLETE:
 *     - دیگه probe نمی‌فرسته (مگه reset)
 *     - CurrentMtu = MaxMtu
 *
 *   ERROR:
 *     - state terminal — نیاز به reset
 */

#ifndef UNICODE
#define UNICODE
#endif

#include <winsock2.h>
#include <windows.h>
#include <stdio.h>

#include "windivert_np_plpmtud.h"
#include "config/windivert_control_center.h"

/* ============================================================ */
/* Helpers                                                       */
/* ============================================================ */

static UINT32 npplm_hash(UINT32 dst_ip, UINT32 mask)
{
    UINT32 h = dst_ip * 2654435761u;
    h ^= h >> 16;
    return h & mask;
}

static WDNP_PLPMTUD_FLOW *npplm_find(WDNP_PLPMTUD *p,
                                      UINT32 dst_ip,
                                      BOOL create)
{
    UINT32 mask = WDNP_PLPMTUD_BUCKETS - 1;
    UINT32 h    = npplm_hash(dst_ip, mask);
    UINT32 i;
    WDNP_PLPMTUD_FLOW *free_slot = NULL;
    WDNP_PLPMTUD_FLOW *lru       = NULL;

    for (i = 0; i < WDNP_PLPMTUD_PROBE_LIMIT; i++) {
        WDNP_PLPMTUD_FLOW *f = &p->Flows[(h + i) & mask];

        if (f->InUse && f->DstIP == dst_ip)
            return f;

        if (!f->InUse && !free_slot)
            free_slot = f;

        if (f->InUse && (!lru || f->LastSeenMs < lru->LastSeenMs))
            lru = f;
    }

    if (!create) return NULL;

    if (!free_slot) {
        if (!lru) return NULL;
        WdnpZero(lru, sizeof(*lru));
        free_slot = lru;
        if (p->Count > 0) p->Count--;
    }

    WdnpZero(free_slot, sizeof(*free_slot));
    free_slot->InUse       = TRUE;
    free_slot->DstIP       = dst_ip;
    free_slot->State       = WDNP_PLPMTUD_BASE;
    free_slot->BaseMtu     = p->BaseMtu;
    free_slot->CurrentMtu  = p->BaseMtu;
    free_slot->MaxMtu      = p->MaxMtu;
    free_slot->ProbeSize   = p->BaseMtu + WDNP_PLPMTUD_STEP_LARGE;
    if (free_slot->ProbeSize > p->MaxMtu)
        free_slot->ProbeSize = p->MaxMtu;
    free_slot->LastSeenMs  = WdnpNowMs();

    p->Count++;
    return free_slot;
}

/* محاسبه‌ی step بعدی بر اساس فاصله از max */
static UINT16 npplm_next_step(UINT16 probe_size, UINT16 max_mtu)
{
    UINT32 distance = (max_mtu > probe_size) ? (max_mtu - probe_size) : 0;
    if (distance < 200u)  return WDNP_PLPMTUD_STEP_SMALL;
    return WDNP_PLPMTUD_STEP_LARGE;
}

/* clamp size به بازه‌ی مجاز */
static UINT16 npplm_clamp(UINT16 size, UINT16 base, UINT16 max)
{
    if (size < base) return base;
    if (size > max)  return max;
    return size;
}

/* ============================================================ */
/* Init / Destroy                                                */
/* ============================================================ */

BOOL WdnpPlpmtudInit(WDNP_PLPMTUD *p, WDNP_CONFIG *cfg)
{
    if (!p || !cfg) return FALSE;

    WdnpZero(p, sizeof(*p));
    p->Cfg = cfg;

    if ((WDNP_PLPMTUD_BUCKETS & (WDNP_PLPMTUD_BUCKETS - 1)) != 0)
        return FALSE;

    /* اگه config مقدار داده، ازش استفاده کن */
    {
        UINT16 cfg_mtu = cfg->PacketUtils.UdpMtu;
        if (cfg_mtu < WDNP_PLPMTUD_BASE_MTU)
            cfg_mtu = WDNP_PLPMTUD_DEFAULT_MAX_MTU;
        if (cfg_mtu > WDNP_PLPMTUD_JUMBO_MAX_MTU)
            cfg_mtu = WDNP_PLPMTUD_JUMBO_MAX_MTU;
        p->MaxMtu = cfg_mtu;
    }

    p->BaseMtu = WDNP_PLPMTUD_BASE_MTU;
    p->Enabled = TRUE;

    InitializeCriticalSection(&p->Lock);

    WdxControlLogAt(CC_LOG_INFO,
        "PLPMTUD init: base=%u max=%u confirm=%u fail=%u probe_int=%llums\n",
        (unsigned)p->BaseMtu,
        (unsigned)p->MaxMtu,
        (unsigned)WDNP_PLPMTUD_CONFIRM_COUNT,
        (unsigned)WDNP_PLPMTUD_FAIL_COUNT,
        (unsigned long long)WDNP_PLPMTUD_PROBE_INTERVAL_MS);

    return TRUE;
}

VOID WdnpPlpmtudDestroy(WDNP_PLPMTUD *p)
{
    if (!p) return;
    DeleteCriticalSection(&p->Lock);
}

/* ============================================================ */
/* Next probe size                                               */
/* ============================================================ */

BOOL WdnpPlpmtudNextProbeSize(WDNP_PLPMTUD *p,
                               UINT32 dst_ip,
                               UINT16 *out_size,
                               UINT32 *out_probe_seq)
{
    WDNP_PLPMTUD_FLOW *f;
    UINT64 now_ms;
    BOOL result = FALSE;

    if (!p || !p->Enabled) return FALSE;
    if (out_size) *out_size = 0;
    if (out_probe_seq) *out_probe_seq = 0;

    now_ms = WdnpNowMs();

    EnterCriticalSection(&p->Lock);

    f = npplm_find(p, dst_ip, /*create=*/TRUE);
    if (!f) {
        LeaveCriticalSection(&p->Lock);
        return FALSE;
    }

    f->LastSeenMs = now_ms;

    /* state check */
    if (f->State == WDNP_PLPMTUD_DISABLED ||
        f->State == WDNP_PLPMTUD_ERROR ||
        f->State == WDNP_PLPMTUD_SEARCH_COMPLETE) {
        LeaveCriticalSection(&p->Lock);
        return FALSE;
    }

    /* اگه probe قبلی در جریانه، صبر کن */
    if (f->LastResult == WDNP_PLPMTUD_PROBE_PENDING &&
        (now_ms - f->ProbeSentMs) < WDNP_PLPMTUD_PROBE_TIMEOUT_MS) {
        LeaveCriticalSection(&p->Lock);
        return FALSE;
    }

    /* اگه timeout شده، خودمون نتیجه رو ثبت می‌کنیم */
    if (f->LastResult == WDNP_PLPMTUD_PROBE_PENDING &&
        (now_ms - f->ProbeSentMs) >= WDNP_PLPMTUD_PROBE_TIMEOUT_MS) {
        /* self-timeout — probe lost */
        f->LastResult = WDNP_PLPMTUD_PROBE_LOST;
        f->TotalProbesLost++;
        InterlockedIncrement64(&p->TotalProbesLost);
        f->FailCount++;
        f->SuccessCount = 0;

        if (f->FailCount >= WDNP_PLPMTUD_FAIL_COUNT) {
            /* retreat */
            if (f->ProbeSize > f->CurrentMtu) {
                f->ProbeSize = f->CurrentMtu;
                WdxControlLogAt(CC_LOG_INFO,
                    "PLPMTUD retreat: dst=%u.%u.%u.%u probe→%u current=%u\n",
                    (dst_ip >> 24) & 0xFF, (dst_ip >> 16) & 0xFF,
                    (dst_ip >>  8) & 0xFF,  dst_ip        & 0xFF,
                    (unsigned)f->ProbeSize, (unsigned)f->CurrentMtu);
            } else {
                /* حتی base هم رد می‌شه — مشکلی هست */
                f->State = WDNP_PLPMTUD_ERROR;
                WdxControlLogAt(CC_LOG_ERROR,
                    "PLPMTUD ERROR: dst=%u.%u.%u.%u even base fails\n",
                    (dst_ip >> 24) & 0xFF, (dst_ip >> 16) & 0xFF,
                    (dst_ip >>  8) & 0xFF,  dst_ip        & 0xFF);
            }
            f->FailCount = 0;
        }
    }

    /* اگه خیلی زود بعد از probe قبلی، صبر کن */
    if (f->LastProbeMs != 0 &&
        (now_ms - f->LastProbeMs) < WDNP_PLPMTUD_PROBE_INTERVAL_MS) {
        LeaveCriticalSection(&p->Lock);
        return FALSE;
    }

    /* ★★ FIX: تولید واقعی Probe Descriptor ★★ */
    f->ProbeSeq++;
    f->LastProbeMs = now_ms;
    f->ProbeSentMs = now_ms;
    f->LastResult = WDNP_PLPMTUD_PROBE_PENDING;
    
    InterlockedIncrement64(&p->TotalProbesSent);

    if (out_size) *out_size = f->ProbeSize;
    if (out_probe_seq) *out_probe_seq = f->ProbeSeq;
    
    result = TRUE;

    WdxControlLogAt(CC_LOG_TRACE,
        "PLPMTUD probe: dst=%u.%u.%u.%u size=%u seq=%u state=%u\n",
        (dst_ip >> 24) & 0xFF, (dst_ip >> 16) & 0xFF,
        (dst_ip >>  8) & 0xFF,  dst_ip        & 0xFF,
        (unsigned)f->ProbeSize, (unsigned)f->ProbeSeq, (unsigned)f->State);

    LeaveCriticalSection(&p->Lock);

    return result;
}

/* ============================================================ */
/* On Probe Acked                                                */
/* ============================================================ */

VOID WdnpPlpmtudOnProbeAcked(WDNP_PLPMTUD *p,
                              UINT32 dst_ip,
                              UINT32 probe_seq,
                              UINT16 size,
                              UINT64 now_ms)
{
    WDNP_PLPMTUD_FLOW *f;

    if (!p) return;

    EnterCriticalSection(&p->Lock);

    f = npplm_find(p, dst_ip, /*create=*/FALSE);
    if (!f) {
        LeaveCriticalSection(&p->Lock);
        return;
    }

    /* probe قدیمی؟ */
    if (f->ProbeSeq != probe_seq) {
        LeaveCriticalSection(&p->Lock);
        return;
    }

    f->LastResult    = WDNP_PLPMTUD_PROBE_ACKED;
    f->LastAckedSize = size;
    f->LastAckedMs   = now_ms;
    f->SuccessCount++;
    f->FailCount     = 0;
    f->TotalProbesAcked++;
    InterlockedIncrement64(&p->TotalProbesAcked);

    /* ---- confirmation ---- */
    if (f->SuccessCount >= WDNP_PLPMTUD_CONFIRM_COUNT) {
        UINT16 old_mtu = f->CurrentMtu;

        if (size > f->CurrentMtu) {
            f->CurrentMtu = size;
            f->TotalMtuRaised++;
            InterlockedIncrement64(&p->TotalMtuChanges);

            WdxControlLogAt(CC_LOG_INFO,
                "PLPMTUD MTU RAISED: dst=%u.%u.%u.%u %u→%u\n",
                (dst_ip >> 24) & 0xFF,
                (dst_ip >> 16) & 0xFF,
                (dst_ip >>  8) & 0xFF,
                 dst_ip        & 0xFF,
                (unsigned)old_mtu,
                (unsigned)f->CurrentMtu);
        }

        f->SuccessCount = 0;

        /* ---- state transition ---- */
        if (f->CurrentMtu >= f->MaxMtu) {
            f->State = WDNP_PLPMTUD_SEARCH_COMPLETE;
            WdxControlLogAt(CC_LOG_INFO,
                "PLPMTUD SEARCH_COMPLETE: dst=%u.%u.%u.%u mtu=%u\n",
                (dst_ip >> 24) & 0xFF,
                (dst_ip >> 16) & 0xFF,
                (dst_ip >>  8) & 0xFF,
                 dst_ip        & 0xFF,
                (unsigned)f->CurrentMtu);
        } else {
            /* probe بعدی بزرگ‌تر */
            UINT16 step = npplm_next_step(f->CurrentMtu, f->MaxMtu);
            UINT16 next = (UINT16)(f->CurrentMtu + step);
            if (next > f->MaxMtu) next = f->MaxMtu;
            f->ProbeSize = next;
            f->State     = WDNP_PLPMTUD_SEARCHING;
        }
    }

    f->LastSeenMs = now_ms;

    LeaveCriticalSection(&p->Lock);
}

/* ============================================================ */
/* On Probe Lost                                                 */
/* ============================================================ */

VOID WdnpPlpmtudOnProbeLost(WDNP_PLPMTUD *p,
                             UINT32 dst_ip,
                             UINT32 probe_seq,
                             UINT64 now_ms)
{
    WDNP_PLPMTUD_FLOW *f;

    if (!p) return;

    EnterCriticalSection(&p->Lock);

    f = npplm_find(p, dst_ip, /*create=*/FALSE);
    if (!f) {
        LeaveCriticalSection(&p->Lock);
        return;
    }

    if (f->ProbeSeq != probe_seq) {
        LeaveCriticalSection(&p->Lock);
        return;
    }

    f->LastResult = WDNP_PLPMTUD_PROBE_LOST;
    f->TotalProbesLost++;
    InterlockedIncrement64(&p->TotalProbesLost);
    f->FailCount++;
    f->SuccessCount = 0;
    f->LastSeenMs   = now_ms;

    /* ---- blackhole detection ---- */
    if (f->ProbeSize > f->CurrentMtu) {
        f->TotalBlackholes++;
        WdxControlLogAt(CC_LOG_TRACE,
            "PLPMTUD blackhole: dst=%u.%u.%u.%u size=%u current=%u fail=%u\n",
            (dst_ip >> 24) & 0xFF,
            (dst_ip >> 16) & 0xFF,
            (dst_ip >>  8) & 0xFF,
             dst_ip        & 0xFF,
            (unsigned)f->ProbeSize,
            (unsigned)f->CurrentMtu,
            (unsigned)f->FailCount);
    }

    /* ---- retreat ---- */
    if (f->FailCount >= WDNP_PLPMTUD_FAIL_COUNT) {
        if (f->ProbeSize > f->CurrentMtu) {
            f->ProbeSize = f->CurrentMtu;
            WdxControlLogAt(CC_LOG_INFO,
                "PLPMTUD retreat: dst=%u.%u.%u.%u probe→%u\n",
                (dst_ip >> 24) & 0xFF,
                (dst_ip >> 16) & 0xFF,
                (dst_ip >>  8) & 0xFF,
                 dst_ip        & 0xFF,
                (unsigned)f->ProbeSize);
        } else if (f->State == WDNP_PLPMTUD_SEARCHING) {
            /* حتی current هم رد می‌شه — برگرد به base */
            if (f->CurrentMtu > f->BaseMtu) {
                f->CurrentMtu = f->BaseMtu;
                f->ProbeSize  = f->BaseMtu;
                f->TotalMtuLowered++;
                InterlockedIncrement64(&p->TotalMtuChanges);
                WdxControlLogAt(CC_LOG_INFO,
                    "PLPMTUD MTU LOWERED: dst=%u.%u.%u.%u →base=%u\n",
                    (dst_ip >> 24) & 0xFF,
                    (dst_ip >> 16) & 0xFF,
                    (dst_ip >>  8) & 0xFF,
                     dst_ip        & 0xFF,
                    (unsigned)f->BaseMtu);
            } else {
                /* حتی base هم fail → ERROR */
                f->State = WDNP_PLPMTUD_ERROR;
                WdxControlLogAt(CC_LOG_ERROR,
                    "PLPMTUD ERROR: dst=%u.%u.%u.%u base=%u fails\n",
                    (dst_ip >> 24) & 0xFF,
                    (dst_ip >> 16) & 0xFF,
                    (dst_ip >>  8) & 0xFF,
                     dst_ip        & 0xFF,
                    (unsigned)f->BaseMtu);
            }
        }
        f->FailCount = 0;
    }

    LeaveCriticalSection(&p->Lock);
}


/* ============================================================ */
/* ★★ Passive observation                                        */
/* ============================================================ */

VOID WdnpPlpmtudOnPacketObserved(WDNP_PLPMTUD *p,
                                  UINT32 dst_ip,
                                  UINT16 pkt_size,
                                  BOOL   acked)
{
    WDNP_PLPMTUD_FLOW *f;

    if (!p || !p->Enabled) return;
    if (pkt_size < WDNP_PLPMTUD_BASE_MTU) return;

    EnterCriticalSection(&p->Lock);

    f = npplm_find(p, dst_ip, /*create=*/TRUE);
    if (!f) { LeaveCriticalSection(&p->Lock); return; }

    f->LastSeenMs = WdnpNowMs();

    if (acked) {
        /* موفق — کاندیدای ارتقا */
        if (pkt_size > f->CurrentMtu && pkt_size <= f->MaxMtu) {
            f->SuccessCount++;
            f->LastAckedSize = pkt_size;
            f->LastAckedMs   = f->LastSeenMs;

            if (f->SuccessCount >= WDNP_PLPMTUD_CONFIRM_COUNT) {
                UINT16 old = f->CurrentMtu;
                f->CurrentMtu = pkt_size;
                f->SuccessCount = 0;
                f->TotalMtuRaised++;
                InterlockedIncrement64(&p->TotalMtuChanges);

                WdxControlLogAt(CC_LOG_INFO,
                    "PLPMTUD PASSIVE raise: dst=%u.%u.%u.%u %u→%u (observed ACK)\n",
                    (dst_ip >> 24) & 0xFF, (dst_ip >> 16) & 0xFF,
                    (dst_ip >>  8) & 0xFF,  dst_ip        & 0xFF,
                    (unsigned)old, (unsigned)f->CurrentMtu);
            }
        } else if (pkt_size == f->CurrentMtu) {
            /* تأیید مجدد */
            f->SuccessCount = 0;
        }
    } else {
        /* ناموفق — عقب‌نشینی */
        if (pkt_size >= f->CurrentMtu) {
            f->FailCount++;

            if (f->FailCount >= WDNP_PLPMTUD_FAIL_COUNT) {
                if (f->CurrentMtu > f->BaseMtu) {
                    UINT16 old = f->CurrentMtu;
                    UINT16 new_m = (UINT16)((f->CurrentMtu * 90) / 100);
                    if (new_m < f->BaseMtu) new_m = f->BaseMtu;

                    f->CurrentMtu = new_m;
                    f->TotalMtuLowered++;
                    InterlockedIncrement64(&p->TotalMtuChanges);

                    WdxControlLogAt(CC_LOG_INFO,
                        "PLPMTUD PASSIVE lower: dst=%u.%u.%u.%u %u→%u (observed loss)\n",
                        (dst_ip >> 24) & 0xFF, (dst_ip >> 16) & 0xFF,
                        (dst_ip >>  8) & 0xFF,  dst_ip        & 0xFF,
                        (unsigned)old, (unsigned)f->CurrentMtu);
                }
                f->FailCount = 0;
            }
        }
    }

    LeaveCriticalSection(&p->Lock);
}

/* ============================================================ */
/* Query                                                         */
/* ============================================================ */

UINT16 WdnpPlpmtudGetCurrentMtu(WDNP_PLPMTUD *p, UINT32 dst_ip)
{
    WDNP_PLPMTUD_FLOW *f;
    UINT16 mtu;

    if (!p) return WDNP_PLPMTUD_DEFAULT_MAX_MTU;

    EnterCriticalSection(&p->Lock);
    f = npplm_find(p, dst_ip, /*create=*/FALSE);
    if (f && f->InUse) {
        mtu = f->CurrentMtu;
    } else {
        /* No destination-specific probe result means no discovered
         * constraint: retain the configured interface/path ceiling. */
        mtu = p->MaxMtu;
    }
    LeaveCriticalSection(&p->Lock);
    return mtu;
}

UINT16 WdnpPlpmtudGetCurrentMss(WDNP_PLPMTUD *p, UINT32 dst_ip)
{
    UINT16 mtu = WdnpPlpmtudGetCurrentMtu(p, dst_ip);
    if (mtu <= 28) return 0;
    return (UINT16)(mtu - 28u);
}

/* ============================================================ */
/* Tunnel overhead                                               */
/* ============================================================ */

static UINT16 g_tunnel_overhead = 0;

VOID WdnpPlpmtudSetTunnelOverhead(WDNP_PLPMTUD *p, UINT16 overhead_bytes)
{
    (VOID)p;
    if (overhead_bytes > 200) overhead_bytes = 200;
    g_tunnel_overhead = overhead_bytes;
    WdxControlLogAt(CC_LOG_INFO,
        "PLPMTUD tunnel overhead set: %u bytes\n",
        (unsigned)overhead_bytes);
}

UINT16 WdnpPlpmtudGetTunnelOverhead(WDNP_PLPMTUD *p)
{
    (VOID)p;
    return g_tunnel_overhead;
}

UINT16 WdnpPlpmtudGetEffectiveMtu(WDNP_PLPMTUD *p, UINT32 dst_ip)
{
    UINT16 mtu = WdnpPlpmtudGetCurrentMtu(p, dst_ip);
    if (g_tunnel_overhead >= mtu) return WDNP_PLPMTUD_BASE_MTU;
    return (UINT16)(mtu - g_tunnel_overhead);
}

/* ============================================================ */
/* Cleanup                                                       */
/* ============================================================ */

VOID WdnpPlpmtudRemoveFlow(WDNP_PLPMTUD *p, UINT32 dst_ip)
{
    WDNP_PLPMTUD_FLOW *f;

    if (!p) return;

    EnterCriticalSection(&p->Lock);
    f = npplm_find(p, dst_ip, /*create=*/FALSE);
    if (f) {
        f->InUse = FALSE;
        if (p->Count > 0) p->Count--;
    }
    LeaveCriticalSection(&p->Lock);
}

UINT32 WdnpPlpmtudCleanupStale(WDNP_PLPMTUD *p,
                                UINT64 now_ms,
                                UINT64 max_idle_ms)
{
    UINT32 i, removed = 0;

    if (!p) return 0;

    EnterCriticalSection(&p->Lock);
    for (i = 0; i < WDNP_PLPMTUD_BUCKETS; i++) {
        WDNP_PLPMTUD_FLOW *f = &p->Flows[i];
        if (!f->InUse) continue;
        if (f->LastSeenMs != 0 &&
            (now_ms - f->LastSeenMs) > max_idle_ms) {
            f->InUse = FALSE;
            if (p->Count > 0) p->Count--;
            removed++;
        }
    }
    LeaveCriticalSection(&p->Lock);
    return removed;
}

/* ============================================================ */
/* Reset all                                                     */
/* ============================================================ */

VOID WdnpPlpmtudResetAll(WDNP_PLPMTUD *p)
{
    UINT32 i;

    if (!p) return;

    EnterCriticalSection(&p->Lock);
    for (i = 0; i < WDNP_PLPMTUD_BUCKETS; i++) {
        WDNP_PLPMTUD_FLOW *f = &p->Flows[i];
        if (!f->InUse) continue;
        f->State      = WDNP_PLPMTUD_BASE;
        f->CurrentMtu = f->BaseMtu;
        f->ProbeSize  = f->BaseMtu + WDNP_PLPMTUD_STEP_LARGE;
        if (f->ProbeSize > f->MaxMtu) f->ProbeSize = f->MaxMtu;
        f->SuccessCount = 0;
        f->FailCount    = 0;
        f->LastResult   = WDNP_PLPMTUD_PROBE_NONE;
    }
    LeaveCriticalSection(&p->Lock);

    WdxControlLogAt(CC_LOG_INFO, "PLPMTUD reset all flows\n");
}

/* ============================================================ */
/* JSON                                                          */
/* ============================================================ */

char *WdnpPlpmtudStatsJson(WDNP_PLPMTUD *p)
{
    char *buf;
    SIZE_T cap = 1024;
    int n;
    UINT32 flows;
    UINT32 i;
    UINT32 raised = 0, searching = 0, complete = 0, error = 0;

    if (!p) return NULL;

    EnterCriticalSection(&p->Lock);
    flows = p->Count;
    for (i = 0; i < WDNP_PLPMTUD_BUCKETS; i++) {
        WDNP_PLPMTUD_FLOW *f = &p->Flows[i];
        if (!f->InUse) continue;
        switch (f->State) {
        case WDNP_PLPMTUD_BASE:
        case WDNP_PLPMTUD_SEARCHING:  searching++; break;
        case WDNP_PLPMTUD_SEARCH_COMPLETE: complete++; break;
        case WDNP_PLPMTUD_ERROR:       error++; break;
        default: break;
        }
        if (f->CurrentMtu > f->BaseMtu) raised++;
    }
    LeaveCriticalSection(&p->Lock);

    buf = (char *)HeapAlloc(GetProcessHeap(), 0, cap);
    if (!buf) return NULL;

    n = _snprintf_s(buf, cap, _TRUNCATE,
        "{"
        "\"enabled\":%s,"
        "\"base_mtu\":%u,"
        "\"max_mtu\":%u,"
        "\"tunnel_overhead\":%u,"
        "\"flows_tracked\":%u,"
        "\"flows_raised\":%u,"
        "\"flows_searching\":%u,"
        "\"flows_complete\":%u,"
        "\"flows_error\":%u,"
        "\"total_probes_sent\":%lld,"
        "\"total_probes_acked\":%lld,"
        "\"total_probes_lost\":%lld,"
        "\"total_mtu_changes\":%lld"
        "}",
        p->Enabled ? "true" : "false",
        (unsigned)p->BaseMtu,
        (unsigned)p->MaxMtu,
        (unsigned)g_tunnel_overhead,
        (unsigned)flows,
        (unsigned)raised,
        (unsigned)searching,
        (unsigned)complete,
        (unsigned)error,
        (long long)InterlockedCompareExchange64(&p->TotalProbesSent, 0, 0),
        (long long)InterlockedCompareExchange64(&p->TotalProbesAcked, 0, 0),
        (long long)InterlockedCompareExchange64(&p->TotalProbesLost, 0, 0),
        (long long)InterlockedCompareExchange64(&p->TotalMtuChanges, 0, 0));

    if (n < 0) {
        HeapFree(GetProcessHeap(), 0, buf);
        return NULL;
    }
    return buf;
}

/* ============================================================ */
/* Tick                                                          */
/* ============================================================ */

VOID WdnpPlpmtudTick(WDNP_PLPMTUD *p, UINT64 now_ms)
{
    static UINT64 last_log_ms = 0;
    UINT32 i;
    UINT32 flows;
    UINT32 raised_count = 0;

    if (!p) return;

    /* periodic stats refresh + auto-timeout */
    EnterCriticalSection(&p->Lock);

    for (i = 0; i < WDNP_PLPMTUD_BUCKETS; i++) {
        WDNP_PLPMTUD_FLOW *f = &p->Flows[i];
        if (!f->InUse) continue;

        /* auto-timeout برای probe معلق */
        if (f->LastResult == WDNP_PLPMTUD_PROBE_PENDING &&
            (now_ms - f->ProbeSentMs) >= WDNP_PLPMTUD_PROBE_TIMEOUT_MS) {
            /* اینجا نمی‌تونیم OnProbeLost صدا بزنیم چون lock داریم */
            /* فقط flag می‌کنیم — در tick بعدی NextProbeSize خودش handle می‌کنه */
        }

        if (f->CurrentMtu > f->BaseMtu) raised_count++;
    }
    flows = p->Count;
    LeaveCriticalSection(&p->Lock);

    if (last_log_ms != 0 && (now_ms - last_log_ms) < 30000ULL)
        return;
    last_log_ms = now_ms;

    if (flows == 0) return;

    WdxControlLogAt(CC_LOG_INFO,
        "PLPMTUD tick: flows=%u raised=%u probes_sent=%lld acked=%lld "
        "lost=%lld mtu_changes=%lld overhead=%u\n",
        (unsigned)flows,
        (unsigned)raised_count,
        (long long)InterlockedCompareExchange64(&p->TotalProbesSent, 0, 0),
        (long long)InterlockedCompareExchange64(&p->TotalProbesAcked, 0, 0),
        (long long)InterlockedCompareExchange64(&p->TotalProbesLost, 0, 0),
        (long long)InterlockedCompareExchange64(&p->TotalMtuChanges, 0, 0),
        (unsigned)g_tunnel_overhead);
}
