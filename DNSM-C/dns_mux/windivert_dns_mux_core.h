/*
 * windivert_dns_mux_core.h
 *
 * DnsMux Core — Entry point, capability registry, common types.
 */

#ifndef __WINDIVERT_DNS_MUX_CORE_H
#define __WINDIVERT_DNS_MUX_CORE_H

#include <windows.h>
#include <winsock2.h>
#include "config/windivert_control_center.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ═══════════════════════════════════════════════════════════
 *  LIMITS
 * ═══════════════════════════════════════════════════════════ */
#define DNSMUX_MAX_SERVERS        32
#define DNSMUX_MAX_IPS            8
#define DNSMUX_MAX_WHITELIST      32
#define DNSMUX_PORT_LOCK_MAX      128
#define DNSMUX_ROUTE_RULE_MAX     64
#define DNSMUX_MAX_GAME_DOMAINS   64
#define DNSMUX_MAX_GAME_RANGES    128
#define DNSMUX_MAX_PORT_DNS       128
#define DNSMUX_DOMAIN_MAX         256
#define DNSMUX_CAP_MAX            71

/* ═══════════════════════════════════════════════════════════
 *  CAPABILITY IDs  (۱ تا ۷۰)
 * ═══════════════════════════════════════════════════════════ */
typedef enum _DNSMUX_CAP_ID {
    /* ISP Bypass */
    CAP_DNS_FRAGMENT            = 1,
    CAP_DNS_POOL_GLOBAL         = 2,
    CAP_MULTI_DNS_RESOLUTION    = 3,
    CAP_POISONING_DETECTION     = 4,
    CAP_PORT53_BYPASS           = 5,
    CAP_NXDOMAIN_HANDLE         = 6,
    CAP_DOH                     = 7,
    CAP_DOT                     = 8,

    /* Sanctions */
    CAP_GLOBAL_POOL             = 9,
    CAP_GEO_PREFERENCE          = 10,
    CAP_FAKEIP_FILTER           = 11,
    CAP_FALLBACK_DNS            = 12,
    CAP_DOMAIN_WHITELIST        = 13,
    CAP_DOMAIN_BLACKLIST        = 14,
    CAP_CDN_AWARE               = 15,

    /* Gaming */
    CAP_ONETIME_CALIBRATION     = 16,
    CAP_JITTER_MEASUREMENT      = 17,
    CAP_LATENCY_MEASUREMENT     = 18,
    CAP_SCORE_SELECTION         = 19,
    CAP_PERSISTENT_CACHE        = 20,
    CAP_GAME_TTL                = 21,
    CAP_DEFAULT_TTL             = 22,
    CAP_ZERO_RUNTIME_WORK       = 23,
    CAP_PER_PORT_DNS            = 24,
    CAP_PER_DOMAIN_DNS          = 25,
    CAP_PREWARM_CACHE           = 26,
    CAP_CACHE_FLUSH_ONCE        = 27,
    CAP_GAME_DOMAIN_LIST        = 28,
    CAP_GAME_PORT_RANGE         = 29,

    /* Resilience */
    CAP_AUTO_FAILOVER           = 30,
    CAP_COOLDOWN_TRACKING       = 31,
    CAP_RETRY_COUNT             = 32,
    CAP_ADAPTIVE_TIMEOUT        = 33,
    CAP_STATE_PERSIST           = 34,
    CAP_MULTISAMPLE_TEST        = 35,
    CAP_DEAD_DNS_DETECTION      = 36,
    CAP_RECOVERY_DETECTION      = 37,

    /* Monitoring */
    CAP_PER_DNS_STATS           = 38,
    CAP_LATENCY_LOG             = 39,
    CAP_HITMISS_COUNTER         = 40,
    CAP_FAIL_COUNTER            = 41,
    CAP_SCORE_LOG               = 42,
    CAP_CALIBRATION_REPORT      = 43,

    /* Control */
    CAP_ENABLE_DISABLE          = 44,
    CAP_LOG_LEVEL               = 45,
    CAP_CACHE_SIZE_LIMIT        = 46,
    CAP_TTL_LIMITS              = 47,
    CAP_TIMEOUT_LIMITS          = 48,
    CAP_WEIGHT_CONFIG           = 49,
    CAP_MAX_LATENCY_THRESHOLD   = 50,

    /* Advanced */
    CAP_QUERY_COALESCING        = 51,
    CAP_STAMPEDE_PROTECTION     = 52,
    CAP_RESPONSE_VALIDATION     = 53,
    CAP_CNAME_CHAIN             = 54,
    CAP_NEGATIVE_CACHE          = 55,
    CAP_STALE_FALLBACK          = 56,
    CAP_TCP_FALLBACK            = 57,
    CAP_EDNS0                   = 58,
    CAP_COMPRESSION_VALIDATION  = 59,
    CAP_RRSET_AWARE             = 60,
    CAP_IPV4_IPV6_POLICY        = 61,
    CAP_RETRY_DEDUP             = 62,
    CAP_UPSTREAM_CONN_REUSE     = 63,
    CAP_MEMORY_BUDGET           = 64,
    CAP_HOT_RELOAD              = 65,
    CAP_POLICY_PRECEDENCE       = 66,
    CAP_SPLIT_HORIZON           = 67,
    CAP_QUERY_COHERENCY         = 68,
    CAP_NEGATIVE_VALIDATION     = 69,
    CAP_PERSIST_VALIDATION      = 70
} DNSMUX_CAP_ID;

/* ═══════════════════════════════════════════════════════════
 *  COMMON TYPES
 * ═══════════════════════════════════════════════════════════ */
typedef enum _DNSMUX_STORAGE_TYPE {
    DNSMUX_STORAGE_INI      = 0,
    DNSMUX_STORAGE_SQLITE   = 1,
    DNSMUX_STORAGE_REGISTRY = 2
} DNSMUX_STORAGE_TYPE;

typedef enum _DNSMUX_ROUTE_ACTION {
    ROUTE_DIRECT = 0,
    ROUTE_TUNNEL = 1,
    ROUTE_BLOCK  = 2
} DNSMUX_ROUTE_ACTION;

typedef struct _DNSMUX_SERVER {
    char   Name[32];
    UINT32 IP;              /* network order */
    UINT16 Port;
    UINT32 Priority;
    /* runtime */
    volatile LONG State;    /* 0=NEW, 1=GOOD, 2=BAD */
    DWORD  PingMs;
    DWORD  JitterMs;
    DWORD  Score;
    DWORD  CooldownUntil;
    DWORD  LastSuccessAt;
} DNSMUX_SERVER;

typedef struct _DNSMUX_GAME_RANGE {
    UINT16 StartPort;
    UINT16 EndPort;
    char   GameName[64];
} DNSMUX_GAME_RANGE;

typedef struct _DNSMUX_PORT_DNS {
    UINT16 Port;
    UINT32 DnsIdx;          /* 0 = auto, 1..N = index */
} DNSMUX_PORT_DNS;

typedef struct _DNSMUX_DOMAIN_DNS {
    char   Domain[128];
    UINT32 DnsIdx;
} DNSMUX_DOMAIN_DNS;

typedef struct _DNSMUX_DB_CONFIG {
    DNSMUX_STORAGE_TYPE Type;
    char    Path[MAX_PATH];
    BOOL    CachePersist;
    BOOL    CompressEntries;
    UINT32  SyncIntervalMs;
    UINT32  MaxDbSizeMb;
} DNSMUX_DB_CONFIG;

typedef struct _DNSMUX_PORT_LOCK {
    UINT16        Port;
    UINT32        DnsIdx;
    DWORD         LastSuccessAt;
    volatile LONG Valid;
} DNSMUX_PORT_LOCK;

/* ═══════════════════════════════════════════════════════════
 *  MAIN CONFIG
 * ═══════════════════════════════════════════════════════════ */
typedef struct _DNSMUX_CONFIG {
    /* ─── General ─── */
    BOOL   Enabled;
    UINT32 Mode;                    /* 0=off, 1=merge, 2=strict */
    UINT32 TimeoutMs;
    UINT32 CacheSize;
    UINT32 DefaultTtl;
    UINT32 GameTtl;

    /* ─── Calibration ─── */
    BOOL   CalibrationEnabled;
    UINT32 CalibrationIntervalMs;   /* 0 = only-once */
    UINT32 CalibrationSamples;
    BOOL   FlushDnsOnStartup;

    /* ─── Gaming ─── */
    DOUBLE JitterWeight;
    DOUBLE LatencyWeight;
    UINT32 MaxLatencyMs;
    UINT32 RetryCount;

    /* ─── Retry / Failure ─── */
    UINT32 MaxFailCount;
    UINT32 FailCooldownMs;
    BOOL   PersistFailures;

    /* ─── DPI / Fragment ─── */
    BOOL   FragmentEnabled;
    UINT32 FragmentSize;
    BOOL   FragmentSynOnly;

    /* ─── Split Routing ─── */
    BOOL   SplitRouting;
    BOOL   AutoLearn;
    UINT32 LearnTimeoutMs;

    /* ─── DNS Servers ─── */
    DNSMUX_SERVER Servers[DNSMUX_MAX_SERVERS];
    UINT32        ServerCount;

    /* ─── Game Domains ─── */
    char   GameDomains[DNSMUX_MAX_GAME_DOMAINS][128];
    UINT32 GameDomainCount;

    /* ─── Game Port Ranges ─── */
    DNSMUX_GAME_RANGE GameRanges[DNSMUX_MAX_GAME_RANGES];
    UINT32            GameRangeCount;

    /* ─── Per-Port DNS ─── */
    DNSMUX_PORT_DNS PortDns[DNSMUX_MAX_PORT_DNS];
    UINT32          PortDnsCount;

    /* ─── Per-Domain DNS ─── */
    DNSMUX_DOMAIN_DNS DomainDns[64];
    UINT32            DomainDnsCount;

    /* ─── Whitelist / Blacklist ─── */
    char    WebWhitelist[DNSMUX_MAX_WHITELIST][128];
    UINT32  WebWhitelistCount;
    char    WebBlacklist[DNSMUX_MAX_WHITELIST][128];
    UINT32  WebBlacklistCount;
    UINT16  PortWhitelist[64];
    UINT32  PortWhitelistCount;
    UINT32  IpWhitelist[64];
    UINT32  IpWhitelistCount;

    /* ─── Fake IPs ─── */
    UINT32 FakeIPs[16];
    UINT32 FakeIPCount;

    /* ─── Database ─── */
    DNSMUX_DB_CONFIG DbConfig;
    BOOL   AutoSaveOnLearn;
    BOOL   AutoSaveOnExpire;
    UINT32 TransactionBatchSize;

    /* ─── INI dir ─── */
    char   IniDir[MAX_PATH];
    char   IniPath[MAX_PATH * 2];
} DNSMUX_CONFIG;

/* ═══════════════════════════════════════════════════════════
 *  PARSED DNS (خروجی parser)
 * ═══════════════════════════════════════════════════════════ */
typedef struct _DNSMUX_PARSED {
    char    Domain[DNSMUX_DOMAIN_MAX];
    UINT32  IPv4[DNSMUX_MAX_IPS];
    UINT32  IPv4Count;
    UINT32  TTL;
    UINT16  QueryId;
    UINT16  Flags;
    BOOL    IsNegative;     /* NXDOMAIN / NODATA */
    BOOL    HasCNAME;
    char    CNAME[DNSMUX_DOMAIN_MAX];
    BOOL    IsFake;
    BOOL    IsPoisoned;
} DNSMUX_PARSED;

/* ═══════════════════════════════════════════════════════════
 *  STATS
 * ═══════════════════════════════════════════════════════════ */
typedef struct _DNSMUX_STATS {
    UINT64 TotalQueries;
    UINT64 CacheHits;
    UINT64 CacheMisses;
    UINT64 Learned;
    UINT64 PoisonedFiltered;
    UINT64 ServersQueried;
    UINT64 Timeouts;
    UINT64 Failovers;
    UINT64 FragmentsSent;
    UINT64 RoutedTunnel;
    UINT64 RoutedDirect;
} DNSMUX_STATS;

/* ═══════════════════════════════════════════════════════════
 *  CORE API
 * ═══════════════════════════════════════════════════════════ */

/* Lifecycle */
BOOL DnsMuxCoreInit(const char *ini_path);
VOID DnsMuxCoreShutdown(VOID);
BOOL DnsMuxCoreIsReady(VOID);

/* Config access */
DNSMUX_CONFIG *DnsMuxCoreGetConfig(VOID);

/* ═══════════════════════════════════════════════════════════
 *  PUBLIC API (برای relay_core.c)
 * ═══════════════════════════════════════════════════════════ */

/* Resolve — جایگزین DnsMuxQueryDomain */
BOOL DnsMuxResolveDomain(
    const char *domain, UINT16 port,
    UINT32 *ips_out, UINT32 *ip_count_out, UINT32 *ttl_out);

/* بررسی گیم بودن دامنه */
BOOL DnsMuxIsGameDomain(const char *domain);

/* بررسی گیم بودن پورت */
BOOL DnsMuxIsGamePort(UINT16 port, const char **game_name_out);

/* Route decision */
DNSMUX_ROUTE_ACTION DnsMuxEvaluateRoute(
    UINT32 src_ip, UINT32 dst_ip,
    UINT16 src_port, UINT16 dst_port,
    UINT8 protocol, UINT32 *out_dns_idx);

/* Fragment */
BOOL DnsMuxFragmentPacket(BYTE *packet, UINT packet_len,
                           void *addr, void *w_handle);

/* Hooks */
VOID DnsMuxNoteSuccess(UINT32 ip, UINT16 port);
VOID DnsMuxNoteFail(UINT32 ip, UINT16 port);

/* Invalidate */
VOID DnsMuxInvalidateByIp(UINT32 ip_net_order);

/* Stats */
VOID DnsMuxGetStats(DNSMUX_STATS *out);

/* ═══════════════════════════════════════════════════════════
 *  MODULE ENTRY POINTS
 * ═══════════════════════════════════════════════════════════ */
BOOL DnsMuxControlInit(VOID);
VOID DnsMuxControlShutdown(VOID);
VOID DnsMuxControlSummary(VOID);

BOOL DnsMuxParseInit(VOID);
VOID DnsMuxParseShutdown(VOID);

BOOL DnsMuxCacheInit(const DNSMUX_CONFIG *cfg);
VOID DnsMuxCacheShutdown(VOID);

BOOL DnsMuxPolicyInit(const DNSMUX_CONFIG *cfg);
VOID DnsMuxPolicyShutdown(VOID);

BOOL DnsMuxResolverInit(const DNSMUX_CONFIG *cfg);
VOID DnsMuxResolverShutdown(VOID);

BOOL DnsMuxCalibInit(const DNSMUX_CONFIG *cfg);
VOID DnsMuxCalibShutdown(VOID);

#ifdef __cplusplus
}
#endif
#endif /* __WINDIVERT_DNS_MUX_CORE_H */