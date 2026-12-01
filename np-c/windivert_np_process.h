/*
 * windivert_np_process.h
 *
 * Per-process classification — می‌فهمد کدام پروسه صاحب flow است
 * و بر اساس آن tier و اولویت را تعیین می‌کند.
 *
 * از GetExtendedUdpTable استفاده می‌کند (API رسمی مایکروسافت).
 * هیچ hook یا injection — کاملاً passive.
 */

#ifndef __WINDIVERT_NP_PROCESS_H
#define __WINDIVERT_NP_PROCESS_H

#include "windivert_np.h"
#include "windivert_np_config.h"

#ifdef __cplusplus
extern "C" {
#endif

#define WDNP_PROC_MAX_NAMES    512u
#define WDNP_PROC_CACHE_TTL_MS 2000ULL

typedef enum {
    WDNP_PROC_UNKNOWN   = 0,
    WDNP_PROC_GAME      = 1,   /* FPS / competitive */
    WDNP_PROC_VOICE     = 2,   /* Discord, TeamSpeak */
    WDNP_PROC_STREAM    = 3,   /* Twitch, YouTube upload */
    WDNP_PROC_BROWSER   = 4,
    WDNP_PROC_DOWNLOAD  = 5,   /* qBittorrent, Steam */
    WDNP_PROC_SYSTEM    = 6,   /* svchost, system */
    WDNP_PROC_VPN       = 7,
    /* FIX (Valorant): Anti-cheat processes (Vanguard kernel driver,
     * Riot Client services). These MUST be forwarded with no QoS
     * modifications (no pacing, no ECN, no stealth, no duplicate,
     * no rate-limit) — any tampering risks a kick or permanent ban.
     * Priority 8 (above GAME) so they are never queued behind game
     * traffic. The QoS engine checks for this kind in wqe_core.c
     * and skips all policy modifications when set. */
    WDNP_PROC_ANTICHEAT = 8,
} WDNP_PROC_KIND;

typedef struct {
    UINT32          Pid;
    UINT32          SrcPort;     /* local port */
    WDNP_PROC_KIND  Kind;
    UINT8           Priority;    /* 0..7 */
    BOOL            IsGame;
    BOOL            IsVoice;
    char            ExeName[64];
    UINT64          LastSeenMs;
} WDNP_PROC_ENTRY;

typedef struct WDNP_PROC_CLASSIFIER {
    WDNP_CONFIG       *Cfg;

    /* port -> process map (reverse lookup) */
    WDNP_PROC_ENTRY    Entries[WDNP_PROC_MAX_NAMES];
    UINT32             Count;

    /* cache of currently running processes */
    UINT64             LastRefreshMs;

    /* counters */
    volatile LONG64    Lookups;
    volatile LONG64    CacheHits;
    volatile LONG64    GamesFound;

    CRITICAL_SECTION   Lock;
} WDNP_PROC_CLASSIFIER;

/* API */
BOOL   WdnpProcInit(WDNP_PROC_CLASSIFIER *p, WDNP_CONFIG *cfg);
VOID   WdnpProcDestroy(WDNP_PROC_CLASSIFIER *p);

/*
 * Refresh process table — هر 2 ثانیه از tick.
 * روی thread جدا اجرا می‌شود (GetExtendedUdpTable کند است).
 */
VOID   WdnpProcRefresh(WDNP_PROC_CLASSIFIER *p, UINT64 now_ms);

/*
 * Look up process kind by local port.
 * اگر پیدا نشد → WDNP_PROC_UNKNOWN.
 */
WDNP_PROC_KIND WdnpProcLookupByPort(WDNP_PROC_CLASSIFIER *p, UINT16 src_port);

/*
 * Get full entry.
 */
BOOL   WdnpProcGetEntry(WDNP_PROC_CLASSIFIER *p,
                         UINT16 src_port,
                         WDNP_PROC_ENTRY *out);

char  *WdnpProcStatsJson(WDNP_PROC_CLASSIFIER *p);

#ifdef __cplusplus
}
#endif
#endif