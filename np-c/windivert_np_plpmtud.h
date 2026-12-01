/*
 * windivert_np_plpmtud.h
 *
 * ★ DPLPMTUD — Datagram Packetization Layer PMTU Discovery ★
 *   (RFC 8899)
 *
 * چرا این ماژول حیاتی است:
 *   - ICMP در ایران اغلب drop می‌شه → MTU manager فعلی کور می‌مونه
 *   - DPLPMTUD بدون ICMP کار می‌کنه — با probe فعال
 *   - Gateway می‌تونه probe بفرسته و از ACK/timeout نتیجه بگیره
 *
 * روش کار:
 *   - State machine: Disabled → Base → Searching → SearchComplete
 *   - BASE_PLPMTU = 1200 bytes (RFC 8899 — حداقل ایمن)
 *   - MAX_PLPMTU  = 1500 (یا بیشتر برای jumbo)
 *   - Probe sizes: تدریجی از base به max
 *   - هر probe باید N بار موفق بشه تا MTU جدید تأیید بشه
 *   - timeout → probe size ناموفق → ثابت بمون یا عقب‌نشینی
 *
 * تفاوت با MTU manager فعلی:
 *   MTU manager فعلی: passive (فقط ICMP واکنش)
 *   این ماژول: active (خودش probe می‌فرسته و نتیجه می‌گیره)
 *
 * چالش روی Gateway:
 *   - این ماژول فقط تصمیم‌گیره که چقدر probe بفرسته
 *   - خود core باید probe packet بسازه و از طرف flow بفرسته
 *   - ACK/timeout از RTT tracker یا reliability گرفته می‌شه
 *
 * Packet ownership: NONE
 */

#ifndef __WINDIVERT_NP_PLPMTUD_H
#define __WINDIVERT_NP_PLPMTUD_H

#include "windivert_np.h"
#include "windivert_np_config.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================ */
/* Constants (RFC 8899)                                          */
/* ============================================================ */

#define WDNP_PLPMTUD_BASE_MTU           1200u   /* حداقل ایمن برای IPv4/IPv6 */
#define WDNP_PLPMTUD_DEFAULT_MAX_MTU    1500u
#define WDNP_PLPMTUD_JUMBO_MAX_MTU      9000u
#define WDNP_PLPMTUD_MIN_PROBE_SIZE     1300u

/* درجه‌ی افزایش probe */
#define WDNP_PLPMTUD_STEP_SMALL         50u     /* نزدیک max */
#define WDNP_PLPMTUD_STEP_LARGE         200u    /* دور از max */

/* تعداد تأیید موفق برای ارتقا */
#define WDNP_PLPMTUD_CONFIRM_COUNT      3

/* تعداد شکست برای عقب‌نشینی */
#define WDNP_PLPMTUD_FAIL_COUNT         2

/* بازه‌ی probe (ms) */
#define WDNP_PLPMTUD_PROBE_INTERVAL_MS  2000ULL

/* timeout هر probe (ms) */
#define WDNP_PLPMTUD_PROBE_TIMEOUT_MS   3000ULL

#define WDNP_PLPMTUD_BUCKETS            2048u
#define WDNP_PLPMTUD_PROBE_LIMIT        24u

/* ============================================================ */
/* State machine                                                 */
/* ============================================================ */

typedef enum {
    WDNP_PLPMTUD_DISABLED         = 0,
    WDNP_PLPMTUD_BASE             = 1,   /* فقط base MTU استفاده می‌شه */
    WDNP_PLPMTUD_SEARCHING        = 2,   /* در حال probe */
    WDNP_PLPMTUD_SEARCH_COMPLETE  = 3,   /* max MTU پیدا شد */
    WDNP_PLPMTUD_ERROR            = 4,   /* خطای غیرقابل‌بازیابی */
} WDNP_PLPMTUD_STATE;

/* ============================================================ */
/* Probe result                                                  */
/* ============================================================ */

typedef enum {
    WDNP_PLPMTUD_PROBE_NONE       = 0,
    WDNP_PLPMTUD_PROBE_PENDING    = 1,
    WDNP_PLPMTUD_PROBE_ACKED      = 2,
    WDNP_PLPMTUD_PROBE_LOST       = 3,
    WDNP_PLPMTUD_PROBE_BLACKHOLE  = 4,   /* size خاصی رد می‌شه */
} WDNP_PLPMTUD_PROBE_RESULT;

/* ============================================================ */
/* Per-destination state                                         */
/* ============================================================ */

typedef struct {
    UINT32   DstIP;                       /* host order */
    BOOL     InUse;

    WDNP_PLPMTUD_STATE State;

    /* ---- MTU values ---- */
    UINT16   BaseMtu;                     /* حداقل تأیید شده */
    UINT16   CurrentMtu;                  /* MTU فعلی که استفاده می‌شه */
    UINT16   MaxMtu;                      /* سقف مطلق (config) */
    UINT16   ProbeSize;                   /* اندازه‌ی probe فعلی */

    /* ---- probe tracking ---- */
    UINT64   LastProbeMs;
    UINT64   ProbeSentMs;
    WDNP_PLPMTUD_PROBE_RESULT LastResult;
    UINT32   ProbeSeq;                    /* شناسه‌ی probe فعلی */

    /* ---- confirmation counters ---- */
    UINT8    SuccessCount;                /* تأییدهای موفق متوالی */
    UINT8    FailCount;                   /* شکست‌های متوالی */

    /* ---- آمار ---- */
    UINT64   TotalProbesSent;
    UINT64   TotalProbesAcked;
    UINT64   TotalProbesLost;
    UINT64   TotalBlackholes;
    UINT64   TotalMtuRaised;
    UINT64   TotalMtuLowered;

    /* ---- last successful probe ---- */
    UINT16   LastAckedSize;
    UINT64   LastAckedMs;

    UINT64   LastSeenMs;
} WDNP_PLPMTUD_FLOW;

/* ============================================================ */
/* Controller                                                    */
/* ============================================================ */

typedef struct WDNP_PLPMTUD {
    WDNP_CONFIG     *Cfg;

    WDNP_PLPMTUD_FLOW Flows[WDNP_PLPMTUD_BUCKETS];
    UINT32           Count;

    /* ---- global config ---- */
    UINT16           BaseMtu;
    UINT16           MaxMtu;
    BOOL             Enabled;

    /* ---- counters ---- */
    volatile LONG64  TotalProbesSent;
    volatile LONG64  TotalProbesAcked;
    volatile LONG64  TotalProbesLost;
    volatile LONG64  TotalMtuChanges;

    CRITICAL_SECTION Lock;
} WDNP_PLPMTUD;

/* ============================================================ */
/* API                                                           */
/* ============================================================ */

BOOL   WdnpPlpmtudInit(WDNP_PLPMTUD *p, WDNP_CONFIG *cfg);
VOID   WdnpPlpmtudDestroy(WDNP_PLPMTUD *p);

/*
 * تعیین اندازه‌ی probe بعدی برای یک مقصد.
 *
 * Returns:
 *   TRUE  → *out_size معنی‌دار است، باید probe بفرستی
 *   FALSE → الان وقت probe نیست (cooldown یا search complete)
 *
 * این تابع خودش state machine رو advance نمی‌کنه — فقط تصمیم می‌گیره.
 * بعد از نتیجه (WdnpPlpmtudOnProbeAcked یا OnProbeLost) state advance می‌شه.
 */
BOOL   WdnpPlpmtudNextProbeSize(WDNP_PLPMTUD *p,
                                 UINT32 dst_ip,
                                 UINT16 *out_size,
                                 UINT32 *out_probe_seq);

/*
 * نتیجه‌ی probe موفق.
 *   dst_ip  : مقصد
 *   probe_seq : همون seq که از NextProbeSize گرفته شد
 *   size    : اندازه‌ی probe تأیید شده
 */
VOID   WdnpPlpmtudOnProbeAcked(WDNP_PLPMTUD *p,
                                UINT32 dst_ip,
                                UINT32 probe_seq,
                                UINT16 size,
                                UINT64 now_ms);

/*
 * نتیجه‌ی probe ناموفق (timeout یا loss).
 */
VOID   WdnpPlpmtudOnProbeLost(WDNP_PLPMTUD *p,
                               UINT32 dst_ip,
                               UINT32 probe_seq,
                               UINT64 now_ms);

/*
 * ★★ Passive observation — بدون probe فرستادن.
 *
 * روی Gateway هیچ‌وقت نمی‌تونیم پکت دلخواه inject کنیم،
 * ولی می‌تونیم پکت‌های عبوری رو رصد کنیم:
 *   - اگه پکت به اندازه X موفق شد (ACK گرفت) → می‌تونیم MTU رو بالا ببریم
 *   - اگه پکت به اندازه X timeout شد → نمی‌تونیم از X استفاده کنیم
 *
 * core از این تابع استفاده می‌کنه برای هر ACK/timeout.
 */
VOID   WdnpPlpmtudOnPacketObserved(WDNP_PLPMTUD *p,
                                    UINT32 dst_ip,
                                    UINT16 pkt_size,
                                    BOOL   acked);

/*
 * گرفتن MTU فعلی برای یک مقصد.
 * اگه flow نداشته باشیم، base یا config پیش‌فرض برمی‌گرده.
 */
UINT16 WdnpPlpmtudGetCurrentMtu(WDNP_PLPMTUD *p, UINT32 dst_ip);

/*
 * گرفتن MSS فعلی (MTU - 28 برای IPv4 UDP).
 */
UINT16 WdnpPlpmtudGetCurrentMss(WDNP_PLPMTUD *p, UINT32 dst_ip);

/*
 * افزودن overhead تونل به MTU محاسبه‌شده.
 * مثلاً اگه WireGuard 60 بایت overhead داشته باشه،
 * MTU مؤثر = CurrentMtu - 60.
 */
VOID   WdnpPlpmtudSetTunnelOverhead(WDNP_PLPMTUD *p, UINT16 overhead_bytes);
UINT16 WdnpPlpmtudGetTunnelOverhead(WDNP_PLPMTUD *p);

/*
 * گرفتن MTU مؤثر شامل overhead تونل.
 */
UINT16 WdnpPlpmtudGetEffectiveMtu(WDNP_PLPMTUD *p, UINT32 dst_ip);

/* Cleanup */
VOID   WdnpPlpmtudRemoveFlow(WDNP_PLPMTUD *p, UINT32 dst_ip);
UINT32 WdnpPlpmtudCleanupStale(WDNP_PLPMTUD *p,
                                UINT64 now_ms,
                                UINT64 max_idle_ms);

/* Reset — وقتی مسیر عوض می‌شه */
VOID   WdnpPlpmtudResetAll(WDNP_PLPMTUD *p);

/* JSON + tick */
char  *WdnpPlpmtudStatsJson(WDNP_PLPMTUD *p);
VOID   WdnpPlpmtudTick(WDNP_PLPMTUD *p, UINT64 now_ms);

#ifdef __cplusplus
}
#endif
#endif /* __WINDIVERT_NP_PLPMTUD_H */