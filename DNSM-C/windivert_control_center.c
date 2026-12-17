#ifndef UNICODE
#define UNICODE
#endif

#include <winsock2.h>
#include <windows.h>
#include <stdio.h>
#include <stdarg.h>
#include <string.h>

#include "config/windivert_control_center.h"

/* ── Log levels ── */
#define CC_LOG_OFF     0   /* هیچ لاگ زندهای — فقط SUMMARY آخر */
#define CC_LOG_ERROR   1   /* فقط CONFLICT و SEND FAIL */
#define CC_LOG_DROP    2   /* + همه DROP ها */
#define CC_LOG_INFO    3   /* + رویدادهای مهم (پیشفرض) */
#define CC_LOG_TRACE   4   /* همهچیز (floody) */

/* ── Globals ── */
static FILE *g_cc_log = NULL;
static CRITICAL_SECTION g_cc_lock;
static BOOL g_cc_lock_init = FALSE;
static volatile LONG g_cc_shutdown = 0;   /* ★ جدید: بعد از shutdown دیگه هیچ لاگی نوشته نشه */
static volatile LONG g_cc_level = CC_LOG_INFO;
static volatile LONG64 g_cc_seq = 0;

static volatile LONG64 g_cc_recv_kernel     = 0;
static volatile LONG64 g_cc_recv_glue       = 0;
static volatile LONG64 g_cc_recv_npcap      = 0;
static volatile LONG64 g_cc_send_kernel     = 0;
static volatile LONG64 g_cc_send_dropped    = 0;

static volatile LONG64 g_cc_decision_pass   = 0;
static volatile LONG64 g_cc_decision_drop   = 0;
static volatile LONG64 g_cc_decision_modify = 0;
static volatile LONG64 g_cc_decision_inject = 0;

static volatile LONG64 g_cc_hook_pass       = 0;
static volatile LONG64 g_cc_hook_drop       = 0;
static volatile LONG64 g_cc_hook_modify     = 0;

static volatile LONG64 g_cc_wg_should_route = 0;
static volatile LONG64 g_cc_wg_no_route     = 0;
static volatile LONG64 g_cc_wg_ifidx_zero   = 0;

static volatile LONG64 g_cc_relay_out       = 0;
static volatile LONG64 g_cc_relay_in        = 0;
static volatile LONG64 g_cc_relay_wg_out    = 0;
static volatile LONG64 g_cc_relay_wg_in     = 0;

static volatile LONG64 g_cc_mt_reader       = 0;
static volatile LONG64 g_cc_mt_lane_enq     = 0;
static volatile LONG64 g_cc_mt_lane_deq     = 0;
static volatile LONG64 g_cc_mt_table_push   = 0;
static volatile LONG64 g_cc_mt_table_pop    = 0;
static volatile LONG64 g_cc_mt_worker_call  = 0;

static volatile LONG64 g_cc_double_recv     = 0;
static volatile LONG64 g_cc_double_send     = 0;

/* ── Level API ── */
VOID WdxControlSetLevel(LONG level)
{
    if (level < CC_LOG_OFF)   level = CC_LOG_OFF;
    if (level > CC_LOG_TRACE) level = CC_LOG_TRACE;
    InterlockedExchange(&g_cc_level, level);
}

LONG WdxControlGetLevel(VOID)
{
    return InterlockedCompareExchange(&g_cc_level, 0, 0);
}

/* ── Init ── */
VOID WdxControlInit(VOID)
{
    /* ★ اگه shutdown شده، دیگه init نکن */
    if (InterlockedCompareExchange(&g_cc_shutdown, 0, 0)) return;
    if (g_cc_lock_init) return;

    InitializeCriticalSection(&g_cc_lock);
    g_cc_lock_init = TRUE;

    char path[MAX_PATH];

    HMODULE hSelf = NULL;
    GetModuleHandleExA(
        GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
        GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
        (LPCSTR)&WdxControlInit,
        &hSelf);

    if (!hSelf || !GetModuleFileNameA(hSelf, path, MAX_PATH)) {
        GetModuleFileNameA(NULL, path, MAX_PATH);
    }

    char *p = strrchr(path, '\\');
    if (p) *(p + 1) = 0;

    /* ★ خوندن سطح لاگ از control_center.ini */
    {
        char ini_path[MAX_PATH * 2];
        _snprintf_s(ini_path, sizeof(ini_path), _TRUNCATE,
                    "%sPacketConfig\\control_center.ini", path);

        if (GetFileAttributesA(ini_path) != INVALID_FILE_ATTRIBUTES) {
            UINT lvl = GetPrivateProfileIntA("Log", "Level",
                                             CC_LOG_INFO, ini_path);
            WdxControlSetLevel((LONG)lvl);
        }
    }

    /* ★ باز کردن فایل لاگ کنار DLL */
    strcat_s(path, MAX_PATH, "control_center.log");
    fopen_s(&g_cc_log, path, "w");

    if (g_cc_log) {
        fprintf(g_cc_log, "=== WinDivert Control Center ===\n");
        fprintf(g_cc_log, "Log file: %s\n", path);
        fprintf(g_cc_log, "PID: %lu\n", GetCurrentProcessId());
        fprintf(g_cc_log, "Level: %ld\n", WdxControlGetLevel());
        fflush(g_cc_log);
    }
}

/* ── Log (internal) ── */
static VOID WdxControlLogAtImpl(LONG level, const char *fmt, va_list ap)
{
    /* ★ اگه shutdown شده، هیچی ننویس */
    if (InterlockedCompareExchange(&g_cc_shutdown, 0, 0)) return;

    if (InterlockedCompareExchange(&g_cc_level, 0, 0) < level) return;
    if (!g_cc_lock_init) WdxControlInit();
    if (!g_cc_log) return;

    /* ★ دوباره چک کن — ممکنه بین init و اینجا shutdown شده باشه */
    if (InterlockedCompareExchange(&g_cc_shutdown, 0, 0)) return;

    EnterCriticalSection(&g_cc_lock);

    /* ★ داخل critical section هم چک کن */
    if (g_cc_log) {
        SYSTEMTIME st;
        GetLocalTime(&st);

        LONG64 seq = InterlockedIncrement64(&g_cc_seq);

        fprintf(g_cc_log, "[%03llu] [%02d:%02d:%02d.%03d] ",
                (unsigned long long)seq,
                st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);

        vfprintf(g_cc_log, fmt, ap);

        fflush(g_cc_log);
    }

    LeaveCriticalSection(&g_cc_lock);
}

VOID WdxControlLogAt(LONG level, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    WdxControlLogAtImpl(level, fmt, ap);
    va_end(ap);
}

VOID WdxControlLog(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    WdxControlLogAtImpl(CC_LOG_TRACE, fmt, ap);
    va_end(ap);
}

/* ── Recv ── */
VOID WdxControlRecv(HANDLE handle, UINT len, DWORD source,
                    const WINDIVERT_ADDRESS *addr, const UINT8 *pkt)
{
    if (source == 1) InterlockedIncrement64(&g_cc_recv_kernel);
    else if (source == 2) InterlockedIncrement64(&g_cc_recv_glue);
    else if (source == 3) InterlockedIncrement64(&g_cc_recv_npcap);

    if (!pkt || len < 20) return;
    if ((pkt[0] >> 4) != 4) return;

    UINT ihl = (pkt[0] & 0x0F) * 4;
    UINT32 src = ((UINT32)pkt[12] << 24) | ((UINT32)pkt[13] << 16) |
                 ((UINT32)pkt[14] << 8) | pkt[15];
    UINT32 dst = ((UINT32)pkt[16] << 24) | ((UINT32)pkt[17] << 16) |
                 ((UINT32)pkt[18] << 8) | pkt[19];
    UINT8 proto = pkt[9];
    UINT16 sp = 0, dp = 0;
    if ((proto == 6 || proto == 17) && len >= ihl + 4) {
        sp = ((UINT16)pkt[ihl] << 8) | pkt[ihl + 1];
        dp = ((UINT16)pkt[ihl + 2] << 8) | pkt[ihl + 3];
    }

    const char *src_name = (source == 1) ? "KERNEL" :
                           (source == 2) ? "GLUE" : "NPCAP";

    WdxControlLogAt(CC_LOG_TRACE,
                  "RECV [%s] h=%p len=%u ifidx=%u out=%u in=%u "
                  "proto=%u src=%u.%u.%u.%u:%u dst=%u.%u.%u.%u:%u\n",
                  src_name, handle, len,
                  addr ? addr->Network.IfIdx : 0,
                  addr ? addr->Outbound : 0,
                  addr ? addr->Inbound : 0,
                  proto,
                  (src >> 24) & 0xFF, (src >> 16) & 0xFF,
                  (src >> 8) & 0xFF, src & 0xFF, sp,
                  (dst >> 24) & 0xFF, (dst >> 16) & 0xFF,
                  (dst >> 8) & 0xFF, dst & 0xFF, dp);
}

/* ── Decision ── */
VOID WdxControlDecision(HANDLE handle, UINT decision, const char *reason)
{
    switch (decision) {
    case 0: InterlockedIncrement64(&g_cc_decision_pass);   break;
    case 1: InterlockedIncrement64(&g_cc_decision_drop);   break;
    case 2: InterlockedIncrement64(&g_cc_decision_modify); break;
    case 3: InterlockedIncrement64(&g_cc_decision_inject); break;
    }

    if (decision == 1) {
        WdxControlLogAt(CC_LOG_DROP,
                      "DECISION [DROP] h=%p reason=%s\n",
                      handle, reason ? reason : "-");
    } else {
        const char *name =
            (decision == 0) ? "PASS" :
            (decision == 2) ? "MODIFY" :
            (decision == 3) ? "INJECT" : "???";
        WdxControlLogAt(CC_LOG_TRACE,
                      "DECISION [%s] h=%p reason=%s\n",
                      name, handle, reason ? reason : "-");
    }
}

/* ── Send ── */
VOID WdxControlSend(HANDLE handle, UINT len, BOOL ok,
                    const WINDIVERT_ADDRESS *addr, const char *why)
{
    if (ok) InterlockedIncrement64(&g_cc_send_kernel);
    else    InterlockedIncrement64(&g_cc_send_dropped);

    WdxControlLogAt(ok ? CC_LOG_TRACE : CC_LOG_ERROR,
                  "SEND [%s] h=%p len=%u ifidx=%u out=%u in=%u why=%s\n",
                  ok ? "OK" : "FAIL", handle, len,
                  addr ? addr->Network.IfIdx : 0,
                  addr ? addr->Outbound : 0,
                  addr ? addr->Inbound : 0,
                  why ? why : "-");
}

/* ── Hook ── */
VOID WdxControlHook(UINT result, const UINT8 *pkt, UINT len)
{
    switch (result) {
    case 0: InterlockedIncrement64(&g_cc_hook_pass);   break;
    case 1: InterlockedIncrement64(&g_cc_hook_drop);   break;
    case 2: InterlockedIncrement64(&g_cc_hook_modify); break;
    }

    if (!pkt || len < 20) return;
    if ((pkt[0] >> 4) != 4) return;

    UINT ihl = (pkt[0] & 0x0F) * 4;
    UINT32 src = ((UINT32)pkt[12] << 24) | ((UINT32)pkt[13] << 16) |
                 ((UINT32)pkt[14] << 8) | pkt[15];
    UINT32 dst = ((UINT32)pkt[16] << 24) | ((UINT32)pkt[17] << 16) |
                 ((UINT32)pkt[18] << 8) | pkt[19];
    UINT8 proto = pkt[9];
    UINT16 sp = 0, dp = 0;
    if ((proto == 6 || proto == 17) && len >= ihl + 4) {
        sp = ((UINT16)pkt[ihl] << 8) | pkt[ihl + 1];
        dp = ((UINT16)pkt[ihl + 2] << 8) | pkt[ihl + 3];
    }

    if (result == 1) {
        WdxControlLogAt(CC_LOG_DROP,
                      "HOOK [DROP] proto=%u src=%u.%u.%u.%u:%u "
                      "dst=%u.%u.%u.%u:%u\n",
                      proto,
                      (src >> 24) & 0xFF, (src >> 16) & 0xFF,
                      (src >> 8) & 0xFF, src & 0xFF, sp,
                      (dst >> 24) & 0xFF, (dst >> 16) & 0xFF,
                      (dst >> 8) & 0xFF, dst & 0xFF, dp);
    } else {
        const char *name = (result == 0) ? "PASS" :
                           (result == 2) ? "MODIFY" : "???";
        WdxControlLogAt(CC_LOG_TRACE,
                      "HOOK [%s] proto=%u src=%u.%u.%u.%u:%u "
                      "dst=%u.%u.%u.%u:%u\n",
                      name, proto,
                      (src >> 24) & 0xFF, (src >> 16) & 0xFF,
                      (src >> 8) & 0xFF, src & 0xFF, sp,
                      (dst >> 24) & 0xFF, (dst >> 16) & 0xFF,
                      (dst >> 8) & 0xFF, dst & 0xFF, dp);
    }
}

/* ── WG ── */
VOID WdxControlWg(UINT32 dst, UINT16 dport, BOOL should, const char *why)
{
    if (should) InterlockedIncrement64(&g_cc_wg_should_route);
    else        InterlockedIncrement64(&g_cc_wg_no_route);

    WdxControlLogAt(CC_LOG_INFO,
                  "WG should=%d dst=%u.%u.%u.%u:%u why=%s\n",
                  should ? 1 : 0,
                  (dst >> 24) & 0xFF, (dst >> 16) & 0xFF,
                  (dst >> 8) & 0xFF, dst & 0xFF, dport,
                  why ? why : "-");
}

/* ── Relay ── */
VOID WdxControlRelay(const char *side, const char *action, UINT len)
{
    if (strcmp(side, "OUT") == 0) InterlockedIncrement64(&g_cc_relay_out);
    if (strcmp(side, "IN") == 0)  InterlockedIncrement64(&g_cc_relay_in);

    WdxControlLogAt(CC_LOG_INFO,
                  "RELAY [%s] %s len=%u\n", side, action, len);
}

VOID WdxControlRelayWg(const char *side, UINT32 dst, UINT16 dport)
{
    if (strcmp(side, "OUT") == 0) InterlockedIncrement64(&g_cc_relay_wg_out);
    if (strcmp(side, "IN") == 0)  InterlockedIncrement64(&g_cc_relay_wg_in);

    WdxControlLogAt(CC_LOG_INFO,
                  "RELAY-WG [%s] dst=%u.%u.%u.%u:%u\n",
                  side,
                  (dst >> 24) & 0xFF, (dst >> 16) & 0xFF,
                  (dst >> 8) & 0xFF, dst & 0xFF, dport);
}

/* ── MT ── */
VOID WdxControlMt(const char *what, UINT len, UINT32 extra)
{
    if      (strcmp(what, "reader") == 0)     InterlockedIncrement64(&g_cc_mt_reader);
    else if (strcmp(what, "lane_enq") == 0)   InterlockedIncrement64(&g_cc_mt_lane_enq);
    else if (strcmp(what, "lane_deq") == 0)   InterlockedIncrement64(&g_cc_mt_lane_deq);
    else if (strcmp(what, "table_push") == 0) InterlockedIncrement64(&g_cc_mt_table_push);
    else if (strcmp(what, "table_pop") == 0)  InterlockedIncrement64(&g_cc_mt_table_pop);
    else if (strcmp(what, "worker") == 0)     InterlockedIncrement64(&g_cc_mt_worker_call);

    WdxControlLogAt(CC_LOG_TRACE,
                  "MT [%s] len=%u extra=%u\n", what, len, extra);
}

/* ── Conflict ── */
VOID WdxControlConflict(const char *what, const char *detail)
{
    if (strcmp(what, "double_recv") == 0) InterlockedIncrement64(&g_cc_double_recv);
    if (strcmp(what, "double_send") == 0) InterlockedIncrement64(&g_cc_double_send);

    WdxControlLogAt(CC_LOG_ERROR,
                  "!!! CONFLICT [%s] %s\n", what, detail ? detail : "-");
}


/* ── CAKE stats (called from cake tick) ── */
VOID WdxControlCakeStats(UINT64 enq, UINT64 deq, UINT64 drop,
                          UINT64 paced, UINT32 qdepth, UINT64 bw_bps)
{
    WdxControlLogAt(CC_LOG_INFO,
        "CAKE enq=%llu deq=%llu drop=%llu paced=%llu qdepth=%u bw=%llu bps "
        "[%s]\n",
        (unsigned long long)enq,
        (unsigned long long)deq,
        (unsigned long long)drop,
        (unsigned long long)paced,
        qdepth,
        (unsigned long long)bw_bps,
        (enq > deq + 1000) ? "STUCK" :
        (drop > enq / 10) ? "DROPPING" : "OK");
}

/* ── CAKE drop event (rate-limited by caller) ── */
VOID WdxControlCakeDrop(const char *reason, UINT32 qdepth)
{
    WdxControlLogAt(CC_LOG_DROP,
        "CAKE DROP reason=%s qdepth=%u\n",
        reason ? reason : "-", qdepth);
}

/* ── Shutdown ── */
VOID WdxControlShutdown(VOID)
{
    /* ★ علامت shutdown — دیگه هیچ لاگی نوشته نشه */
    if (InterlockedExchange(&g_cc_shutdown, 1)) return;

    if (!g_cc_lock_init) return;

    EnterCriticalSection(&g_cc_lock);

    if (g_cc_log) {
        /* ★ SUMMARY کامل — همه چیز اینجا نوشته میشه */
        fprintf(g_cc_log, "\n=== SUMMARY (level was %ld) ===\n",
                WdxControlGetLevel());
        fprintf(g_cc_log, "RECV kernel=%lld glue=%lld npcap=%lld\n",
                (long long)g_cc_recv_kernel,
                (long long)g_cc_recv_glue,
                (long long)g_cc_recv_npcap);
        fprintf(g_cc_log, "SEND ok=%lld dropped=%lld\n",
                (long long)g_cc_send_kernel,
                (long long)g_cc_send_dropped);
        fprintf(g_cc_log, "DECISION pass=%lld drop=%lld modify=%lld inject=%lld\n",
                (long long)g_cc_decision_pass,
                (long long)g_cc_decision_drop,
                (long long)g_cc_decision_modify,
                (long long)g_cc_decision_inject);
        fprintf(g_cc_log, "HOOK pass=%lld drop=%lld modify=%lld\n",
                (long long)g_cc_hook_pass,
                (long long)g_cc_hook_drop,
                (long long)g_cc_hook_modify);
        fprintf(g_cc_log, "WG should=%lld no_route=%lld ifidx_zero=%lld\n",
                (long long)g_cc_wg_should_route,
                (long long)g_cc_wg_no_route,
                (long long)g_cc_wg_ifidx_zero);
        fprintf(g_cc_log, "RELAY out=%lld in=%lld wg_out=%lld wg_in=%lld\n",
                (long long)g_cc_relay_out,
                (long long)g_cc_relay_in,
                (long long)g_cc_relay_wg_out,
                (long long)g_cc_relay_wg_in);
        fprintf(g_cc_log, "MT reader=%lld lane_enq=%lld lane_deq=%lld "
                          "table_push=%lld table_pop=%lld worker=%lld\n",
                (long long)g_cc_mt_reader,
                (long long)g_cc_mt_lane_enq,
                (long long)g_cc_mt_lane_deq,
                (long long)g_cc_mt_table_push,
                (long long)g_cc_mt_table_pop,
                (long long)g_cc_mt_worker_call);
        fprintf(g_cc_log, "CONFLICT double_recv=%lld double_send=%lld\n",
                (long long)g_cc_double_recv,
                (long long)g_cc_double_send);
        fprintf(g_cc_log, "=== END OF LOG ===\n");
        fflush(g_cc_log);

        fclose(g_cc_log);
        g_cc_log = NULL;
    }

    LeaveCriticalSection(&g_cc_lock);
    /* ★ DeleteCriticalSection نمیکنیم — threadها ممکنه بعداً WdxControlLog صدا بزنن
     *   ولی چون g_cc_shutdown=1 هست، سریع برمیگردن. */
}