#ifndef __WINDIVERT_DNS_CACHE_H
#define __WINDIVERT_DNS_CACHE_H

#include <windows.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    UINT32  Enabled;
    UINT32  MaxEntries;
    UINT32  DefaultTtlSecs;
    UINT32  CacheDelayMs;
} WINDIVERT_DNS_CONFIG;

typedef struct {
    UINT64  Entries;
    UINT64  Hits;
    UINT64  Misses;
    UINT64  Inserted;
    UINT64  Expired;
    UINT64  Dropped;
} WINDIVERT_DNS_STATS;

/* Lifecycle */
BOOL WinDivertDnsInit(const WINDIVERT_DNS_CONFIG *cfg);
void WinDivertDnsShutdown(void);
void WinDivertDnsUpdateConfig(const WINDIVERT_DNS_CONFIG *cfg);

/*
 * Lookup + ساخت پاسخ.
 * return TRUE = cache hit (پاسخ توی out_pkt ساخته شد)
 *        FALSE = cache miss
 */
BOOL WinDivertDnsLookupAndBuildReply(
    const UINT8 *query_pkt, UINT query_len,
    UINT8 *out_pkt, UINT out_cap, UINT *out_len);

/*
 * Insert پاسخ از پکت response.
 */
/* Register an outbound A/IN query that is about to be NAT-forwarded.
 * translated_client_ip is the IPv4 source address after Relay NAT. */
BOOL WinDivertDnsTrackQuery(const UINT8 *query_pkt, UINT query_len,
                            UINT32 translated_client_ip);

/* Learn only a response matching one live pending transaction. */
void WinDivertDnsInsertResponse(const UINT8 *resp_pkt, UINT resp_len);

/* Stats */
BOOL WinDivertDnsGetStats(WINDIVERT_DNS_STATS *out);

#ifdef __cplusplus
}
#endif
#endif