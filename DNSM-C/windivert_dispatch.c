/*
 * windivert_dispatch.c
 *
 * Central dispatcher — نقطه‌ی اجتماع همه‌ی موتورها.
 *
 * ★ ★ ★ تغییرات نسخه‌ی fix شده (2026-09) ★ ★ ★
 *
 *   1. Rate limiting از PPS به BPS تغییر کرد.
 *      قبلاً: 50000 پکت/ثانیه → با پکت ۴۰ بایتی می‌شد ۲ MB/s.
 *      حالا : 1 Gbps در هر جهت، byte-based token bucket.
 *
 *   2. Dedup برای UDP غیرفعال شد.
 *      دلیل: heartbeat/keepalive بازی‌ها با payload یکسان،
 *      در پنجره‌ی 100ms قبلی false-positive می‌دادن و DROP می‌شدن.
 *      TCP همچنان dedup می‌شه چون seq number داره.
 *
 *   3. Loop detection از تک‌اسلات به ring buffer 64 عنصری ارتقا یافت.
 *
 *   4. Refill rate limiter با atomic timestamp swap انجام می‌شه
 *      تا race بین چند thread از بین بره.
 *
 *   5. پنجره‌ی dedup از 100ms به 20ms کاهش یافت (فقط TCP).
 */

#include "windivert_dispatch.h"
#include "windivert_engine.h"

#include <winsock2.h>
#include <windows.h>
#include <string.h>

/* ============================================================ */
/* Configuration                                                */
/* ============================================================ */

#define WD_DEDUP_BITS        14
#define WD_DEDUP_SIZE        (1u << WD_DEDUP_BITS)
#define WD_DEDUP_MASK        (WD_DEDUP_SIZE - 1)
#define WD_DEDUP_WINDOW_MS   20       /* ★ از 100ms به 20ms */
#define WD_DEDUP_PROBE_MAX   16       /* ★ از 8 به 16 */

/* ★ byte-based rate limits */
#define WD_RATE_OUT_BPS      (1000ULL * 1024 * 1024)  /* 1 Gbps egress */
#define WD_RATE_IN_BPS       (1000ULL * 1024 * 1024)  /* 1 Gbps ingress */
#define WD_RATE_BURST_MS     100                       /* پنجره‌ی burst */
#define WD_RATE_MIN_BURST    (64ULL * 1024)            /* حداقل 64KB burst */

/* ★ loop detection ring */
#define WD_LOOP_RING_BITS    6
#define WD_LOOP_RING_SIZE    (1u << WD_LOOP_RING_BITS)
#define WD_LOOP_RING_MASK    (WD_LOOP_RING_SIZE - 1)
#define WD_LOOP_WINDOW_MS    50

/* ============================================================ */
/* Dedup Table                                                  */
/* ============================================================ */

typedef struct {
    UINT32  SrcIP;
    UINT32  DstIP;
    UINT16  SrcPort;
    UINT16  DstPort;
    UINT32  SeqNum;
    UINT32  PayloadHash;
    UINT64  Timestamp;
    volatile LONG Valid;
} WD_DEDUP_ENTRY;

static WD_DEDUP_ENTRY g_dedup[WD_DEDUP_SIZE];

/* ============================================================ */
/* Rate Limiter — byte-based                                    */
/* ============================================================ */

typedef struct {
    volatile LONG64 Tokens;       /* ★ bytes, نه packets */
    volatile LONG64 LastRefillMs;
    UINT64          RateBps;      /* ★ bytes/sec */
    UINT64          MaxTokens;    /* ★ burst سقف، bytes */
} WD_RATE_LIMIT;

static WD_RATE_LIMIT g_rate_out;
static WD_RATE_LIMIT g_rate_in;

/* ============================================================ */
/* Loop Detection — ring buffer                                 */
/* ============================================================ */

static volatile LONG64 g_loop_ring_hash[WD_LOOP_RING_SIZE];
static volatile LONG64 g_loop_ring_time[WD_LOOP_RING_SIZE];
static volatile LONG   g_loop_ring_idx = 0;

/* ============================================================ */
/* Stats                                                        */
/* ============================================================ */

static volatile LONG64 g_dispatch_total;
static volatile LONG64 g_dispatch_allowed;
static volatile LONG64 g_dispatch_dropped_dup;
static volatile LONG64 g_dispatch_dropped_rate;
static volatile LONG64 g_dispatch_dropped_loop;

/* ============================================================ */
/* State                                                        */
/* ============================================================ */

static BOOL g_dispatch_initialized = FALSE;
static CRITICAL_SECTION g_dispatch_lock;

/* ============================================================ */
/* Init / Shutdown                                              */
/* ============================================================ */

static VOID WdRateInit(WD_RATE_LIMIT *lim, UINT64 bps)
{
    lim->RateBps   = bps;
    lim->MaxTokens = (bps * WD_RATE_BURST_MS) / 1000ULL;
    if (lim->MaxTokens < WD_RATE_MIN_BURST)
        lim->MaxTokens = WD_RATE_MIN_BURST;
    lim->Tokens       = (LONG64)lim->MaxTokens;
    lim->LastRefillMs = (LONG64)GetTickCount64();
}

VOID WdDispatchInit(VOID)
{
    if (g_dispatch_initialized) return;

    InitializeCriticalSection(&g_dispatch_lock);

    WdRateInit(&g_rate_out, WD_RATE_OUT_BPS);
    WdRateInit(&g_rate_in,  WD_RATE_IN_BPS);

    ZeroMemory(g_dedup, sizeof(g_dedup));
    ZeroMemory((void *)g_loop_ring_hash, sizeof(g_loop_ring_hash));
    ZeroMemory((void *)g_loop_ring_time, sizeof(g_loop_ring_time));
    InterlockedExchange(&g_loop_ring_idx, 0);

    g_dispatch_initialized = TRUE;
}

VOID WdDispatchShutdown(VOID)
{
    if (!g_dispatch_initialized) return;
    DeleteCriticalSection(&g_dispatch_lock);
    g_dispatch_initialized = FALSE;
}

/* ============================================================ */
/* Helpers                                                      */
/* ============================================================ */

static __forceinline UINT32 WdBe32(const UINT8 *p)
{
    return ((UINT32)p[0] << 24) | ((UINT32)p[1] << 16) |
           ((UINT32)p[2] << 8)  | (UINT32)p[3];
}

static __forceinline UINT16 WdBe16(const UINT8 *p)
{
    return (UINT16)(((UINT16)p[0] << 8) | p[1]);
}

static __forceinline UINT32 WdHash32(UINT32 x)
{
    x ^= x >> 16;
    x *= 0x7feb352dU;
    x ^= x >> 15;
    x *= 0x846ca68bU;
    x ^= x >> 16;
    return x;
}

static __forceinline UINT64 WdNowMs(VOID)
{
    return GetTickCount64();
}

/* ============================================================ */
/* Fingerprint                                                  */
/* ============================================================ */

typedef struct {
    UINT32 SrcIP;
    UINT32 DstIP;
    UINT16 SrcPort;
    UINT16 DstPort;
    UINT32 SeqNum;
    UINT32 PayloadHash;
    UINT8  Proto;
} WD_FP;

static BOOL WdMakeFingerprint(const UINT8 *pkt, UINT len, WD_FP *fp)
{
    UINT ihl;
    UINT8 proto;

    if (!pkt || !fp || len < 20) return FALSE;
    if ((pkt[0] >> 4) != 4) return FALSE;

    ihl = (UINT)(pkt[0] & 0x0F) * 4;
    if (ihl < 20 || len < ihl) return FALSE;

    proto = pkt[9];
    if (proto != 6 && proto != 17) return FALSE;
    if (len < ihl + 8) return FALSE;

    ZeroMemory(fp, sizeof(*fp));
    fp->Proto   = proto;
    fp->SrcIP   = WdBe32(pkt + 12);
    fp->DstIP   = WdBe32(pkt + 16);
    fp->SrcPort = WdBe16(pkt + ihl);
    fp->DstPort = WdBe16(pkt + ihl + 2);

    if (proto == 6) {
        if (len < ihl + 20) return FALSE;
        fp->SeqNum = WdBe32(pkt + ihl + 4);
    } else {
        UINT off = ihl + 8;
        UINT32 h = 0;
        UINT j;
        for (j = off; j < len && j < off + 64; j++) {
            h = h * 31 + pkt[j];
        }
        fp->SeqNum = h;
    }

    {
        UINT32 h = 0x811C9DC5;
        UINT j;
        UINT start = (proto == 6) ? ihl + 20 : ihl + 8;
        for (j = start; j < len && j < start + 128; j++) {
            h ^= pkt[j];
            h *= 0x01000193;
        }
        fp->PayloadHash = h;
    }

    return TRUE;
}

static UINT32 WdFpHash(const WD_FP *fp)
{
    UINT32 h = fp->SrcIP;
    h ^= WdHash32(fp->DstIP);
    h ^= ((UINT32)fp->SrcPort << 16) | fp->DstPort;
    h ^= WdHash32(fp->SeqNum);
    h ^= WdHash32(fp->PayloadHash);
    h ^= fp->Proto;
    return WdHash32(h) & WD_DEDUP_MASK;
}

/* ============================================================ */
/* Dedup Check — TCP-only                                       */
/* ============================================================ */

static BOOL WdIsDuplicateInternal(const WD_FP *fp)
{
    UINT32 h;
    UINT32 i;
    UINT64 now;
    BOOL is_dup = FALSE;

    /* ★★★ UDP → dedup نمی‌شه (heartbeat false-positive) */
    if (fp->Proto != 6) return FALSE;

    h   = WdFpHash(fp);
    now = WdNowMs();

    EnterCriticalSection(&g_dispatch_lock);

    /* First pass: exact match in window */
    for (i = 0; i < WD_DEDUP_PROBE_MAX; i++) {
        WD_DEDUP_ENTRY *e = &g_dedup[(h + i) & WD_DEDUP_MASK];

        if (!e->Valid) break;

        if ((now - e->Timestamp) > WD_DEDUP_WINDOW_MS)
            continue;

        if (e->SrcIP   == fp->SrcIP   &&
            e->DstIP   == fp->DstIP   &&
            e->SrcPort == fp->SrcPort &&
            e->DstPort == fp->DstPort &&
            e->SeqNum  == fp->SeqNum  &&
            e->PayloadHash == fp->PayloadHash)
        {
            e->Timestamp = now;
            is_dup = TRUE;
            goto done;
        }
    }

    /* Second pass: insert */
    for (i = 0; i < WD_DEDUP_PROBE_MAX; i++) {
        WD_DEDUP_ENTRY *e = &g_dedup[(h + i) & WD_DEDUP_MASK];

        if (!e->Valid || (now - e->Timestamp) > WD_DEDUP_WINDOW_MS) {
            e->SrcIP       = fp->SrcIP;
            e->DstIP       = fp->DstIP;
            e->SrcPort     = fp->SrcPort;
            e->DstPort     = fp->DstPort;
            e->SeqNum      = fp->SeqNum;
            e->PayloadHash = fp->PayloadHash;
            e->Timestamp   = now;
            _ReadWriteBarrier();
            InterlockedExchange(&e->Valid, 1);
            is_dup = FALSE;
            goto done;
        }
    }

    /* Table full — allow (never drop legitimate traffic) */
    is_dup = FALSE;

done:
    LeaveCriticalSection(&g_dispatch_lock);
    return is_dup;
}

/* ============================================================ */
/* Rate Limit — byte-based, race-free refill                    */
/* ============================================================ */

static BOOL WdRateCheck(WD_RATE_LIMIT *lim, UINT bytes)
{
    UINT64 now = WdNowMs();
    LONG64 tokens;

    if (bytes == 0) bytes = 1;

    /* ★ Refill با atomic timestamp swap — بدون race */
    for (;;) {
        LONG64 last = InterlockedCompareExchange64(&lim->LastRefillMs, 0, 0);
        UINT64 elapsed = now - (UINT64)last;

        if (elapsed == 0) break;

        if (InterlockedCompareExchange64(&lim->LastRefillMs,
                                          (LONG64)now, last) == last) {
            UINT64 add = (elapsed * lim->RateBps) / 1000ULL;
            if (add > 0) {
                LONG64 prev = InterlockedExchangeAdd64(&lim->Tokens,
                                                        (LONG64)add);
                LONG64 cur = prev + (LONG64)add;
                if ((UINT64)cur > lim->MaxTokens)
                    InterlockedExchange64(&lim->Tokens,
                                          (LONG64)lim->MaxTokens);
            }
            break;
        }
    }

    /* ★ Consume `bytes` tokens */
    for (;;) {
        tokens = InterlockedCompareExchange64(&lim->Tokens, 0, 0);
        if (tokens < (LONG64)bytes) return FALSE;
        if (InterlockedCompareExchange64(&lim->Tokens,
                                          tokens - (LONG64)bytes,
                                          tokens) == tokens)
            return TRUE;
    }
}

/* ============================================================ */
/* Loop Detection — ring buffer                                 */
/* ============================================================ */

static BOOL WdIsLoopInternal(const WD_FP *fp)
{
    UINT32 h = WdHash32(fp->SrcIP ^ fp->DstIP ^
                        ((UINT32)fp->SrcPort << 16) ^
                        fp->DstPort ^ fp->SeqNum);
    UINT64 now = WdNowMs();
    LONG idx;
    UINT32 i;

    idx = InterlockedCompareExchange(&g_loop_ring_idx, 0, 0);

    for (i = 0; i < WD_LOOP_RING_SIZE; i++) {
        UINT32 slot = ((UINT32)idx - 1u - i) & WD_LOOP_RING_MASK;
        LONG64 stored_h = g_loop_ring_hash[slot];
        LONG64 stored_t = g_loop_ring_time[slot];

        if (stored_t == 0) break;
        if ((now - (UINT64)stored_t) > WD_LOOP_WINDOW_MS) break;
        if ((UINT32)stored_h == h) return TRUE;
    }
    return FALSE;
}

static VOID WdNoteSentInternal(const WD_FP *fp)
{
    UINT32 h = WdHash32(fp->SrcIP ^ fp->DstIP ^
                        ((UINT32)fp->SrcPort << 16) ^
                        fp->DstPort ^ fp->SeqNum);
    UINT64 now = WdNowMs();
    LONG idx;
    UINT32 slot;

    idx  = InterlockedIncrement(&g_loop_ring_idx) - 1;
    slot = (UINT32)idx & WD_LOOP_RING_MASK;

    g_loop_ring_time[slot] = (LONG64)now;
    _ReadWriteBarrier();
    g_loop_ring_hash[slot] = (LONG64)h;
}

/* ============================================================ */
/* Decision helpers                                             */
/* ============================================================ */

typedef enum {
    WD_DECISION_ALLOW = 0,
    WD_DECISION_DROP_DUP,
    WD_DECISION_DROP_RATE,
    WD_DECISION_DROP_LOOP,
} WD_DECISION;

static VOID WdRecordInfo(const WD_FP *fp, UINT len, BOOL is_outbound,
                          WE_ENGINE expected_engine, UINT32 flags)
{
    WE_PACKET_INFO info;

    ZeroMemory(&info, sizeof(info));
    info.SrcIP     = fp->SrcIP;
    info.DstIP     = fp->DstIP;
    info.SrcPort   = fp->SrcPort;
    info.DstPort   = fp->DstPort;
    info.Protocol  = fp->Proto;
    info.Length    = len;
    info.Direction = is_outbound ? 1 : 0;
    info.Engine    = WE_ENGINE_WINDIVERT;
    info.Layer     = WE_LAYER_L3;
    info.Flags     = flags;

    if (expected_engine == WE_ENGINE_XDP ||
        expected_engine == WE_ENGINE_NPCAP) {
        info.FallbackFrom = expected_engine;
        info.Flags       |= WE_FLAG_FALLBACK;
    } else {
        info.FallbackFrom = WE_ENGINE_NONE;
    }

    WePacketInfoRecord(&info);
}

static WD_DECISION WdDispatchDecide(const UINT8 *pkt, UINT len,
                                     BOOL is_outbound,
                                     WE_ENGINE expected_engine)
{
    WD_FP fp;
    UINT16 check_port;

    if (!g_dispatch_initialized) return WD_DECISION_ALLOW;

    InterlockedIncrement64(&g_dispatch_total);

    if (!WdMakeFingerprint(pkt, len, &fp)) {
        InterlockedIncrement64(&g_dispatch_allowed);
        return WD_DECISION_ALLOW;
    }

    check_port = is_outbound ? fp.DstPort : fp.SrcPort;

    /* ── Critical ports (DNS/mDNS/DHCP/NTP) — bypass everything ── */
    if (WeIsCriticalPort(check_port, fp.Proto)) {
        InterlockedIncrement64(&g_dispatch_allowed);
        WdRecordInfo(&fp, len, is_outbound, expected_engine,
                     WE_FLAG_CRITICAL);
        return WD_DECISION_ALLOW;
    }

    /* ── Gaming bypass ── */
    if (WeIsGamingBypass(check_port, fp.Proto, is_outbound)) {
        InterlockedIncrement64(&g_dispatch_allowed);
        WdRecordInfo(&fp, len, is_outbound, expected_engine,
                     WE_FLAG_BYPASS_DEDUP |
                     WE_FLAG_BYPASS_RATE  |
                     WE_FLAG_BYPASS_LOOP  |
                     WE_FLAG_BYPASS_CAKE);
        return WD_DECISION_ALLOW;
    }

    /* ── Dedup ── */
    if (!WeShouldBypassDedup(check_port, fp.Proto)) {
        if (WdIsDuplicateInternal(&fp)) {
            InterlockedIncrement64(&g_dispatch_dropped_dup);
            WdRecordInfo(&fp, len, is_outbound, expected_engine,
                         WE_FLAG_DROPPED);
            return WD_DECISION_DROP_DUP;
        }
    }

    /* ── Rate limit (byte-based) ── */
    if (!WeShouldBypassRate(check_port, fp.Proto)) {
        WD_RATE_LIMIT *lim = is_outbound ? &g_rate_out : &g_rate_in;
        if (!WdRateCheck(lim, len)) {
            InterlockedIncrement64(&g_dispatch_dropped_rate);
            WdRecordInfo(&fp, len, is_outbound, expected_engine,
                         WE_FLAG_DROPPED);
            return WD_DECISION_DROP_RATE;
        }
    }

    /* ── Loop detection ── */
    if (!WeShouldBypassLoop(check_port, fp.Proto)) {
        if (WdIsLoopInternal(&fp)) {
            InterlockedIncrement64(&g_dispatch_dropped_loop);
            WdRecordInfo(&fp, len, is_outbound, expected_engine,
                         WE_FLAG_DROPPED);
            return WD_DECISION_DROP_LOOP;
        }
    }

    /* ── Allowed ── */
    InterlockedIncrement64(&g_dispatch_allowed);

    {
        UINT32 flags = 0;
        if (WeShouldBypassDedup(check_port, fp.Proto))
            flags |= WE_FLAG_BYPASS_DEDUP;
        if (WeShouldBypassRate(check_port, fp.Proto))
            flags |= WE_FLAG_BYPASS_RATE;
        if (WeShouldBypassLoop(check_port, fp.Proto))
            flags |= WE_FLAG_BYPASS_LOOP;
        if (WeShouldBypassCake(check_port, fp.Proto))
            flags |= WE_FLAG_BYPASS_CAKE;

        WdRecordInfo(&fp, len, is_outbound, expected_engine, flags);
    }

    WdNoteSentInternal(&fp);
    return WD_DECISION_ALLOW;
}

/* ============================================================ */
/* Public API                                                   */
/* ============================================================ */

BOOL WdShouldAllow(const UINT8 *pkt, UINT len, BOOL is_outbound)
{
    WE_ENGINE expected;
    UINT16 check_port;
    WD_FP fp;
    WD_DECISION d;

    if (!g_dispatch_initialized) return TRUE;
    if (!WeIsEnabled()) return TRUE;

    if (!WdMakeFingerprint(pkt, len, &fp))
        return TRUE;

    check_port = is_outbound ? fp.DstPort : fp.SrcPort;
    expected   = WeGetEngineForPort(check_port, fp.Proto);

    d = WdDispatchDecide(pkt, len, is_outbound, expected);
    return (d == WD_DECISION_ALLOW) ? TRUE : FALSE;
}

BOOL WdDispatchIsDuplicate(const UINT8 *pkt, UINT len, BOOL is_outbound)
{
    WD_FP fp;
    (void)is_outbound;
    if (!g_dispatch_initialized) return FALSE;
    if (!WdMakeFingerprint(pkt, len, &fp)) return FALSE;
    return WdIsDuplicateInternal(&fp);
}

BOOL WdDispatchIsLoop(const UINT8 *pkt, UINT len, BOOL is_outbound)
{
    WD_FP fp;
    (void)is_outbound;
    if (!g_dispatch_initialized) return FALSE;
    if (!WdMakeFingerprint(pkt, len, &fp)) return FALSE;
    return WdIsLoopInternal(&fp);
}

VOID WdDispatchRecord(const UINT8 *pkt, UINT len,
                       BOOL is_outbound, WE_ENGINE owner)
{
    WD_FP fp;
    UINT16 check_port;
    UINT32 flags = 0;

    if (!g_dispatch_initialized) return;
    if (!WdMakeFingerprint(pkt, len, &fp)) return;

    check_port = is_outbound ? fp.DstPort : fp.SrcPort;

    if (WeShouldBypassDedup(check_port, fp.Proto))
        flags |= WE_FLAG_BYPASS_DEDUP;
    if (WeShouldBypassRate(check_port, fp.Proto))
        flags |= WE_FLAG_BYPASS_RATE;
    if (WeShouldBypassLoop(check_port, fp.Proto))
        flags |= WE_FLAG_BYPASS_LOOP;
    if (WeShouldBypassCake(check_port, fp.Proto))
        flags |= WE_FLAG_BYPASS_CAKE;

    WdRecordInfo(&fp, len, is_outbound, owner, flags);
    WdNoteSentInternal(&fp);
}

/* ============================================================ */
/* Stats                                                        */
/* ============================================================ */

VOID WdGetDispatchStats(WD_DISPATCH_STATS *out)
{
    if (!out) return;
    ZeroMemory(out, sizeof(*out));
    out->Total       = (UINT64)InterlockedCompareExchange64(&g_dispatch_total, 0, 0);
    out->Allowed     = (UINT64)InterlockedCompareExchange64(&g_dispatch_allowed, 0, 0);
    out->DroppedDup  = (UINT64)InterlockedCompareExchange64(&g_dispatch_dropped_dup, 0, 0);
    out->DroppedRate = (UINT64)InterlockedCompareExchange64(&g_dispatch_dropped_rate, 0, 0);
    out->DroppedLoop = (UINT64)InterlockedCompareExchange64(&g_dispatch_dropped_loop, 0, 0);
}