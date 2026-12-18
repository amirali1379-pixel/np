/*
 * windivert_dns_mux_core.c
 *
 * DnsMux Core — Lifecycle, config loader, public API dispatcher.
 */

#ifndef UNICODE
#define UNICODE
#endif

#include <winsock2.h>
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#include "config/dns_mux/windivert_dns_mux_core.h"
#include "config/dns_mux/windivert_dns_mux_control.h"
#include "config/dns_mux/windivert_dns_mux_policy.h"
#include "config/windivert_control_center.h"

#pragma comment(lib, "ws2_32.lib")

extern BOOL WinDivertConfigGetDllDir(char *out, UINT out_len);

/* ═══════════════════════════════════════════════════════════
 *  GLOBALS
 * ═══════════════════════════════════════════════════════════ */
static DNSMUX_CONFIG       g_cfg;
static CRITICAL_SECTION    g_core_lock;
static volatile LONG       g_core_ready  = 0;
static volatile LONG       g_core_init   = 0;

/* ═══════════════════════════════════════════════════════════
 *  HELPERS
 * ═══════════════════════════════════════════════════════════ */
static void core_trim(char *s)
{
    if (!s) return;
    char *p = s;
    while (*p == ' ' || *p == '\t') p++;
    if (p != s) memmove(s, p, strlen(p) + 1);
    size_t L = strlen(s);
    while (L && (s[L-1]=='\r' || s[L-1]=='\n' ||
                 s[L-1]==' '  || s[L-1]=='\t'))
        s[--L] = 0;
}

static UINT32 core_parse_ip(const char *s)
{
    unsigned a=0,b=0,c=0,d=0;
    if (!s || !s[0]) return 0;
    if (sscanf_s(s, "%u.%u.%u.%u", &a,&b,&c,&d) != 4) return 0;
    if (a>255||b>255||c>255||d>255) return 0;
    return (a<<24)|(b<<16)|(c<<8)|d;
}

static void core_split_csv(const char *val, char items[][128],
                            UINT32 max, UINT32 *count)
{
    if (!val || !count) return;
    char tmp[1024];
    strcpy_s(tmp, sizeof(tmp), val);
    char *ctx = NULL;
    char *tok = strtok_s(tmp, ",", &ctx);
    while (tok && *count < max) {
        core_trim(tok);
        if (*tok) {
            strcpy_s(items[*count], 128, tok);
            (*count)++;
        }
        tok = strtok_s(NULL, ",", &ctx);
    }
}

/* ═══════════════════════════════════════════════════════════
 *  CONFIG DEFAULTS
 * ═══════════════════════════════════════════════════════════ */
static void core_config_defaults(void)
{
    ZeroMemory(&g_cfg, sizeof(g_cfg));
    g_cfg.Enabled              = TRUE;
    g_cfg.Mode                 = 1;      /* merge */
    g_cfg.TimeoutMs            = 800;
    g_cfg.CacheSize            = 4096;
    g_cfg.DefaultTtl           = 3600;
    g_cfg.GameTtl              = 7200;

    g_cfg.CalibrationEnabled   = TRUE;
    g_cfg.CalibrationIntervalMs = 0;     /* only-once */
    g_cfg.CalibrationSamples   = 3;
    g_cfg.FlushDnsOnStartup    = TRUE;

    g_cfg.JitterWeight         = 0.6;
    g_cfg.LatencyWeight        = 0.4;
    g_cfg.MaxLatencyMs         = 150;
    g_cfg.RetryCount           = 2;

    g_cfg.MaxFailCount         = 3;
    g_cfg.FailCooldownMs       = 60000;
    g_cfg.PersistFailures      = TRUE;

    g_cfg.FragmentEnabled      = FALSE;
    g_cfg.FragmentSize         = 2;
    g_cfg.FragmentSynOnly      = TRUE;

    g_cfg.SplitRouting         = FALSE;
    g_cfg.AutoLearn            = TRUE;
    g_cfg.LearnTimeoutMs       = 5000;

    g_cfg.DbConfig.Type        = DNSMUX_STORAGE_INI;
    g_cfg.AutoSaveOnLearn      = TRUE;
    g_cfg.AutoSaveOnExpire     = FALSE;
    g_cfg.TransactionBatchSize = 100;
}

/* ═══════════════════════════════════════════════════════════
 *  PARSE [game_ports]
 * ═══════════════════════════════════════════════════════════ */
static void core_parse_game_range(const char *val)
{
    if (!val || g_cfg.GameRangeCount >= DNSMUX_MAX_GAME_RANGES) return;

    char tmp[256];
    strcpy_s(tmp, sizeof(tmp), val);

    char *pipe = strchr(tmp, '|');
    if (!pipe) return;
    *pipe = 0;

    char *dash = strchr(tmp, '-');
    if (!dash) return;
    *dash = 0;

    DNSMUX_GAME_RANGE *r = &g_cfg.GameRanges[g_cfg.GameRangeCount];
    r->StartPort = (UINT16)atoi(tmp);
    r->EndPort   = (UINT16)atoi(dash + 1);
    strcpy_s(r->GameName, sizeof(r->GameName), pipe + 1);
    core_trim(r->GameName);

    if (r->StartPort && r->EndPort && r->StartPort <= r->EndPort) {
        g_cfg.GameRangeCount++;
    }
}

/* ═══════════════════════════════════════════════════════════
 *  PARSE [port_dns]
 * ═══════════════════════════════════════════════════════════ */
static void core_parse_port_dns(const char *line)
{
    if (!line || g_cfg.PortDnsCount >= DNSMUX_MAX_PORT_DNS) return;
    char tmp[128];
    strcpy_s(tmp, sizeof(tmp), line);
    char *eq = strchr(tmp, '=');
    if (!eq) return;
    *eq = 0;

    DNSMUX_PORT_DNS *p = &g_cfg.PortDns[g_cfg.PortDnsCount];
    p->Port   = (UINT16)atoi(tmp);
    p->DnsIdx = (UINT32)atoi(eq + 1);

    if (p->Port) g_cfg.PortDnsCount++;
}

/* ═══════════════════════════════════════════════════════════
 *  PARSE [domain_dns]
 * ═══════════════════════════════════════════════════════════ */
static void core_parse_domain_dns(const char *line)
{
    if (!line || g_cfg.DomainDnsCount >= 64) return;
    char tmp[256];
    strcpy_s(tmp, sizeof(tmp), line);
    char *eq = strchr(tmp, '=');
    if (!eq) return;
    *eq = 0;

    DNSMUX_DOMAIN_DNS *d = &g_cfg.DomainDns[g_cfg.DomainDnsCount];
    strcpy_s(d->Domain, sizeof(d->Domain), tmp);
    core_trim(d->Domain);
    d->DnsIdx = (UINT32)atoi(eq + 1);

    if (d->Domain[0]) g_cfg.DomainDnsCount++;
}

/* ═══════════════════════════════════════════════════════════
 *  PARSE [game_domains]
 * ═══════════════════════════════════════════════════════════ */
static void core_parse_game_domain(const char *line)
{
    if (!line || g_cfg.GameDomainCount >= DNSMUX_MAX_GAME_DOMAINS) return;
    char tmp[128];
    strcpy_s(tmp, sizeof(tmp), line);
    core_trim(tmp);
    if (!tmp[0]) return;

    strcpy_s(g_cfg.GameDomains[g_cfg.GameDomainCount], 128, tmp);
    g_cfg.GameDomainCount++;
}

/* ★ FIX: پارس [capabilities] — name → DNSMUX_CAP_ID lookup → SetEnabled */
static void core_parse_capability(const char *key, const char *val)
{
    if (!key || !val) return;

    BOOL v = (atoi(val) != 0);

    /* name رو به DNSMUX_CAP_ID تبدیل کن و DnsMuxCapSetEnabled صدا بزن.
     * DnsMuxCapSetEnabled با ID کار می‌کنه، نه name. پس یه lookup ساده. */
    for (UINT32 id = 1; id < DNSMUX_CAP_MAX; id++) {
        const char *n = DnsMuxCapName((DNSMUX_CAP_ID)id);
        if (n && _stricmp(n, key) == 0) {
            DnsMuxCapSetEnabled((DNSMUX_CAP_ID)id, v);
            return;
        }
    }

    WdxControlLogAt(CC_LOG_ERROR,
        "DNSMUX-CORE: unknown capability '%s' in config\n", key);
}

/* ═══════════════════════════════════════════════════════════
 *  PARSE [dns_mux]
 * ═══════════════════════════════════════════════════════════ */
static void core_parse_key(const char *key, const char *val)
{
    if (_stricmp(key, "enabled") == 0)
        g_cfg.Enabled = (atoi(val) != 0);
    else if (_stricmp(key, "mode") == 0) {
        if (_stricmp(val, "off") == 0)     g_cfg.Mode = 0;
        else if (_stricmp(val, "strict") == 0) g_cfg.Mode = 2;
        else g_cfg.Mode = 1;
    }
    else if (_stricmp(key, "timeout_ms") == 0)
        g_cfg.TimeoutMs = (UINT32)atoi(val);
    else if (_stricmp(key, "cache_size") == 0)
        g_cfg.CacheSize = (UINT32)atoi(val);
    else if (_stricmp(key, "default_ttl") == 0)
        g_cfg.DefaultTtl = (UINT32)atoi(val);
    else if (_stricmp(key, "game_ttl") == 0)
        g_cfg.GameTtl = (UINT32)atoi(val);

    else if (_stricmp(key, "calibration_enabled") == 0)
        g_cfg.CalibrationEnabled = (atoi(val) != 0);
    else if (_stricmp(key, "calibration_interval_ms") == 0)
        g_cfg.CalibrationIntervalMs = (UINT32)atoi(val);
    else if (_stricmp(key, "calibration_samples") == 0)
        g_cfg.CalibrationSamples = (UINT32)atoi(val);
    else if (_stricmp(key, "flush_dns_on_startup") == 0)
        g_cfg.FlushDnsOnStartup = (atoi(val) != 0);

    else if (_stricmp(key, "jitter_weight") == 0)
        g_cfg.JitterWeight = atof(val);
    else if (_stricmp(key, "latency_weight") == 0)
        g_cfg.LatencyWeight = atof(val);
    else if (_stricmp(key, "max_latency_ms") == 0)
        g_cfg.MaxLatencyMs = (UINT32)atoi(val);
    else if (_stricmp(key, "retry_count") == 0)
        g_cfg.RetryCount = (UINT32)atoi(val);

    else if (_stricmp(key, "max_fail_count") == 0)
        g_cfg.MaxFailCount = (UINT32)atoi(val);
    else if (_stricmp(key, "fail_cooldown_ms") == 0)
        g_cfg.FailCooldownMs = (UINT32)atoi(val);
    else if (_stricmp(key, "persist_failures") == 0)
        g_cfg.PersistFailures = (atoi(val) != 0);

    else if (_stricmp(key, "fragment_enabled") == 0)
        g_cfg.FragmentEnabled = (atoi(val) != 0);
    else if (_stricmp(key, "fragment_size") == 0)
        g_cfg.FragmentSize = (UINT32)atoi(val);
    else if (_stricmp(key, "fragment_syn_only") == 0)
        g_cfg.FragmentSynOnly = (atoi(val) != 0);

    else if (_stricmp(key, "split_routing") == 0)
        g_cfg.SplitRouting = (atoi(val) != 0);
    else if (_stricmp(key, "auto_learn") == 0)
        g_cfg.AutoLearn = (atoi(val) != 0);
    else if (_stricmp(key, "learn_timeout_ms") == 0)
        g_cfg.LearnTimeoutMs = (UINT32)atoi(val);

    else if (_stricmp(key, "auto_save_on_learn") == 0)
        g_cfg.AutoSaveOnLearn = (atoi(val) != 0);
    else if (_stricmp(key, "auto_save_on_expire") == 0)
        g_cfg.AutoSaveOnExpire = (atoi(val) != 0);

    /* ─── DNS Servers ─── */
    else if (_strnicmp(key, "dns", 3) == 0 &&
             g_cfg.ServerCount < DNSMUX_MAX_SERVERS) {
        /* فرمت: نام | IP | پورت | اولویت */
        char tmp[256];
        strcpy_s(tmp, sizeof(tmp), val);
        char *p1 = strchr(tmp, '|'); if (!p1) return; *p1 = 0;
        char *p2 = strchr(p1 + 1, '|');
        char *p3 = p2 ? strchr(p2 + 1, '|') : NULL;
        if (p2) *p2 = 0;
        if (p3) *p3 = 0;

        DNSMUX_SERVER *s = &g_cfg.Servers[g_cfg.ServerCount];
        strcpy_s(s->Name, sizeof(s->Name), tmp);
        core_trim(s->Name);
        s->IP       = core_parse_ip(p1 + 1);
        s->Port     = p2 ? (UINT16)atoi(p2 + 1) : 53;
        s->Priority = p3 ? (UINT32)atoi(p3 + 1) : 10;

        if (s->IP) {
            s->State = 0;
            s->PingMs = 0xFFFFFFFF;
            g_cfg.ServerCount++;
        }
    }

    /* ─── Whitelist / Blacklist ─── */
    else if (_stricmp(key, "web_whitelist") == 0) {
        char items[DNSMUX_MAX_WHITELIST][128];
        UINT32 n = 0;
        core_split_csv(val, items, DNSMUX_MAX_WHITELIST, &n);
        for (UINT32 i = 0; i < n; i++)
            strcpy_s(g_cfg.WebWhitelist[i], 128, items[i]);
        g_cfg.WebWhitelistCount = n;
    }
    else if (_stricmp(key, "web_blacklist") == 0) {
        char items[DNSMUX_MAX_WHITELIST][128];
        UINT32 n = 0;
        core_split_csv(val, items, DNSMUX_MAX_WHITELIST, &n);
        for (UINT32 i = 0; i < n; i++)
            strcpy_s(g_cfg.WebBlacklist[i], 128, items[i]);
        g_cfg.WebBlacklistCount = n;
    }
    else if (_stricmp(key, "port_whitelist") == 0) {
        char items[64][128];
        UINT32 n = 0;
        core_split_csv(val, items, 64, &n);
        for (UINT32 i = 0; i < n; i++)
            g_cfg.PortWhitelist[i] = (UINT16)atoi(items[i]);
        g_cfg.PortWhitelistCount = n;
    }
    else if (_stricmp(key, "ip_whitelist") == 0) {
        char items[64][128];
        UINT32 n = 0;
        core_split_csv(val, items, 64, &n);
        for (UINT32 i = 0; i < n; i++)
            g_cfg.IpWhitelist[i] = core_parse_ip(items[i]);
        g_cfg.IpWhitelistCount = n;
    }
    else if (_stricmp(key, "fake_ips") == 0) {
        char items[16][128];
        UINT32 n = 0;
        core_split_csv(val, items, 16, &n);
        for (UINT32 i = 0; i < n; i++)
            g_cfg.FakeIPs[i] = core_parse_ip(items[i]);
        g_cfg.FakeIPCount = n;
    }
}

/* ═══════════════════════════════════════════════════════════
 *  CONFIG LOADER
 * ═══════════════════════════════════════════════════════════ */
static BOOL core_config_load(const char *path)
{
    FILE *f = NULL;
    if (fopen_s(&f, path, "r") != 0 || !f) {
        WdxControlLogAt(CC_LOG_ERROR, "DNSMUX-CORE config open FAIL: %s\n", path);
        return FALSE;
    }

    char line[1024];
    char section[64] = "";

    while (fgets(line, sizeof(line), f)) {
        core_trim(line);
        if (!line[0] || line[0] == ';' || line[0] == '#') continue;

        /* Section header */
        if (line[0] == '[') {
            char *end = strchr(line, ']');
            if (end) {
                *end = 0;
                strncpy_s(section, sizeof(section), line + 1, _TRUNCATE);
                core_trim(section);
            }
            continue;
        }

        /* key=value */
        char *eq = strchr(line, '=');

        /* ★ FIX: dnsN در هر section‌ای که value شامل '|' باشد پارس شود */
        if (eq) {
            char key_only[64];
            size_t klen = (size_t)(eq - line);
            if (klen < sizeof(key_only)) {
                memcpy(key_only, line, klen);
                key_only[klen] = 0;
                core_trim(key_only);

                if (_strnicmp(key_only, "dns", 3) == 0 &&
                    key_only[3] >= '0' && key_only[3] <= '9' &&
                    g_cfg.ServerCount < DNSMUX_MAX_SERVERS) {
                    char val_only[512];
                    strcpy_s(val_only, sizeof(val_only), eq + 1);
                    core_trim(val_only);
                    if (strchr(val_only, '|')) {
                        core_parse_key(key_only, val_only);
                        continue;
                    }
                }
            }
        }

        if (_stricmp(section, "dns_mux") == 0 && eq) {
            *eq = 0;
            char key[64], val[512];
            strcpy_s(key, sizeof(key), line);
            strcpy_s(val, sizeof(val), eq + 1);
            core_trim(key); core_trim(val);
            core_parse_key(key, val);
        }
        else if (_stricmp(section, "game_ports") == 0) {
            core_parse_game_range(line);
        }
        else if (_stricmp(section, "port_dns") == 0) {
            core_parse_port_dns(line);
        }
        else if (_stricmp(section, "domain_dns") == 0) {
            core_parse_domain_dns(line);
        }
        else if (_stricmp(section, "game_domains") == 0) {
            core_parse_game_domain(line);
        }
        else if (_stricmp(section, "capabilities") == 0 && eq) {
            *eq = 0;
            char key[64], val[512];
            strcpy_s(key, sizeof(key), line);
            strcpy_s(val, sizeof(val), eq + 1);
            core_trim(key); core_trim(val);
            core_parse_capability(key, val);
        }
    }

    fclose(f);
    return TRUE;
}

/* ═══════════════════════════════════════════════════════════
 *  LIFECYCLE
 * ═══════════════════════════════════════════════════════════ */
BOOL DnsMuxCoreInit(const char *ini_path)
{
    if (InterlockedCompareExchange(&g_core_init, 1, 0) != 0) {
        WdxControlLogAt(CC_LOG_INFO, "DNSMUX-CORE already initialized\n");
        return TRUE;
    }

    InitializeCriticalSection(&g_core_lock);
    core_config_defaults();

    /* ─── پیدا کردن مسیر ini ─── */
    if (ini_path && ini_path[0]) {
        strcpy_s(g_cfg.IniPath, sizeof(g_cfg.IniPath), ini_path);
    } else {
        char dll_dir[MAX_PATH] = {0};
        if (!WinDivertConfigGetDllDir(dll_dir, sizeof(dll_dir))) {
            WdxControlLogAt(CC_LOG_ERROR, "DNSMUX-CORE: cannot find dll dir\n");
            DeleteCriticalSection(&g_core_lock);
            InterlockedExchange(&g_core_init, 0);
            return FALSE;
        }
        _snprintf_s(g_cfg.IniPath, sizeof(g_cfg.IniPath), _TRUNCATE,
                    "%s\\PacketConfig\\dns_mux.ini", dll_dir);
    }

    /* ذخیره dir */
    strcpy_s(g_cfg.IniDir, sizeof(g_cfg.IniDir), g_cfg.IniPath);
    char *p = strrchr(g_cfg.IniDir, '\\');
    if (p) *p = 0;

    /* ─── Init WSA ─── */
    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
        WdxControlLogAt(CC_LOG_ERROR, "DNSMUX-CORE: WSAStartup failed\n");
        DeleteCriticalSection(&g_core_lock);
        InterlockedExchange(&g_core_init, 0);
        return FALSE;
    }

    /* ─── Init Control (اول — چون بقیه بهش وابسته) ─── */
    DnsMuxControlInit();

    /* ─── Load config ─── */
    if (!core_config_load(g_cfg.IniPath)) {
        WdxControlLogAt(CC_LOG_ERROR, "DNSMUX-CORE: config load FAIL\n");
        /* ادامه با defaults */
    }

    WdxControlLogAt(CC_LOG_INFO,
        "DNSMUX-CORE config loaded: servers=%u ranges=%u porthdns=%u domdns=%u gamedom=%u\n",
        g_cfg.ServerCount, g_cfg.GameRangeCount, g_cfg.PortDnsCount,
        g_cfg.DomainDnsCount, g_cfg.GameDomainCount);

    /* ★ FIX: اگر Enabled=0 یا Mode=off، فقط control را نگه دار و برگرد */
    if (!g_cfg.Enabled || g_cfg.Mode == 0) {
        WdxControlLogAt(CC_LOG_INFO,
            "DNSMUX-CORE disabled by config (enabled=%d mode=%u)\n",
            (int)g_cfg.Enabled, g_cfg.Mode);
        InterlockedExchange(&g_core_ready, 1);
        return TRUE;
    }

    /* ─── Init ماژول‌ها به ترتیب وابستگی ─── */
    if (!DnsMuxParseInit()) {
        WdxControlLogAt(CC_LOG_ERROR, "DNSMUX-PARSE init FAIL\n");
    }
    if (!DnsMuxCacheInit(&g_cfg)) {
        WdxControlLogAt(CC_LOG_ERROR, "DNSMUX-CACHE init FAIL\n");
    }
    if (!DnsMuxPolicyInit(&g_cfg)) {
        WdxControlLogAt(CC_LOG_ERROR, "DNSMUX-POLICY init FAIL\n");
    }
    if (!DnsMuxResolverInit(&g_cfg)) {
        WdxControlLogAt(CC_LOG_ERROR, "DNSMUX-RESOLVER init FAIL\n");
    }
    if (!DnsMuxCalibInit(&g_cfg)) {
        WdxControlLogAt(CC_LOG_ERROR, "DNSMUX-CALIB init FAIL\n");
    }

    InterlockedExchange(&g_core_ready, 1);
    WdxControlLogAt(CC_LOG_INFO, "DNSMUX-CORE READY ✅\n");
    return TRUE;
}

VOID DnsMuxCoreShutdown(VOID)
{
    if (!InterlockedCompareExchange(&g_core_ready, 0, 0)) {
        WdxControlLogAt(CC_LOG_INFO, "DNSMUX-CORE not running\n");
        return;
    }

    WdxControlLogAt(CC_LOG_INFO, "DNSMUX-CORE shutting down...\n");

    /* ─── Shutdown به ترتیب معکوس ─── */
    DnsMuxCalibShutdown();
    DnsMuxResolverShutdown();
    DnsMuxPolicyShutdown();
    DnsMuxCacheShutdown();
    DnsMuxParseShutdown();

    /* ─── Summary نهایی ─── */
    DnsMuxControlSummary();

    DnsMuxControlShutdown();

    WSACleanup();

    DeleteCriticalSection(&g_core_lock);

    InterlockedExchange(&g_core_ready, 0);
    InterlockedExchange(&g_core_init, 0);

    WdxControlLogAt(CC_LOG_INFO, "DNSMUX-CORE shutdown done\n");
}

BOOL DnsMuxCoreIsReady(VOID)
{
    return InterlockedCompareExchange(&g_core_ready, 0, 0) != 0;
}

DNSMUX_CONFIG *DnsMuxCoreGetConfig(VOID)
{
    return &g_cfg;
}

/* ═══════════════════════════════════════════════════════════
 *  PUBLIC API — wrappers
 * ═══════════════════════════════════════════════════════════ */

BOOL DnsMuxIsGameDomain(const char *domain)
{
    /* Keep the public/core query consistent with the policy capability and
     * its label-boundary-aware domain matching. */
    return DnsMuxPolicyIsGameDomain(domain);
}

BOOL DnsMuxIsGamePort(UINT16 port, const char **game_name_out)
{
    if (game_name_out) *game_name_out = NULL;
    for (UINT32 i = 0; i < g_cfg.GameRangeCount; i++) {
        DNSMUX_GAME_RANGE *r = &g_cfg.GameRanges[i];
        if (port >= r->StartPort && port <= r->EndPort) {
            if (game_name_out) *game_name_out = r->GameName;
            return TRUE;
        }
    }
    return FALSE;
}

/* wrapper — پیاده‌سازی واقعی توی resolver.c */
BOOL DnsMuxResolveDomain(const char *domain, UINT16 port,
                          UINT32 *ips_out, UINT32 *ip_count_out,
                          UINT32 *ttl_out)
{
    if (!DnsMuxCoreIsReady()) return FALSE;
    if (!g_cfg.Enabled || g_cfg.ServerCount == 0) return FALSE;
    return DnsMuxResolverResolve(domain, port, ips_out, ip_count_out, ttl_out);
}

