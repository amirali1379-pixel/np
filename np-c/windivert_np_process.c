#include "windivert_np_process.h"
#include <iphlpapi.h>
#include <psapi.h>

#pragma comment(lib, "iphlpapi.lib")
#pragma comment(lib, "psapi.lib")

/* ============================================================ */
/* Game process name whitelist                                   */
/* ============================================================ */

static const struct {
    const char *name;
    WDNP_PROC_KIND kind;
} g_proc_rules[] = {
    /* FIX (Valorant): Anti-cheat processes — MUST be tagged before
     * anything else so the QoS engine can bypass all modifications.
     * Vanguard (vgc.exe = user-mode service, vgk.exe = kernel driver)
     * sends integrity-check heartbeats every few seconds on TCP 8443.
     * Riot Client services handle login and launcher orchestration.
     * If we apply pacing/ECN/stealth/duplicate/rate-limit to these,
     * Vanguard detects tampering and either kicks or bans the account. */
    {"vgc.exe",                     WDNP_PROC_ANTICHEAT},
    {"vgk.exe",                     WDNP_PROC_ANTICHEAT},
    {"RiotClientServices.exe",      WDNP_PROC_ANTICHEAT},
    {"RiotClient.exe",              WDNP_PROC_ANTICHEAT},
    {"RiotClientUx.exe",            WDNP_PROC_ANTICHEAT},
    /* League of Legends client (uses same Vanguard on some setups) */
    {"LeagueClient.exe",            WDNP_PROC_ANTICHEAT},
    {"LeagueClientUx.exe",          WDNP_PROC_ANTICHEAT},

    /* Competitive FPS */
    {"valorant.exe",        WDNP_PROC_GAME},
    {"cs2.exe",             WDNP_PROC_GAME},
    {"csgo.exe",            WDNP_PROC_GAME},
    {"overwatch.exe",       WDNP_PROC_GAME},
    {"r5apex.exe",          WDNP_PROC_GAME},
    {"rainbowsix.exe",      WDNP_PROC_GAME},
    {"fortnite.exe",        WDNP_PROC_GAME},
    {"pubg.exe",            WDNP_PROC_GAME},
    {"dota2.exe",           WDNP_PROC_GAME},
    {"league of legends.exe", WDNP_PROC_GAME},
    {"rocketleague.exe",    WDNP_PROC_GAME},
    {"genshinimpact.exe",   WDNP_PROC_GAME},
    {"eldenring.exe",       WDNP_PROC_GAME},

    /* Voice */
    {"discord.exe",         WDNP_PROC_VOICE},
    {"teamspeak3.exe",      WDNP_PROC_VOICE},
    {"ts3client_win64.exe", WDNP_PROC_VOICE},
    {"mumble.exe",          WDNP_PROC_VOICE},

    /* Streaming */
    {"obs64.exe",           WDNP_PROC_STREAM},
    {"obs32.exe",           WDNP_PROC_STREAM},
    {"streamlabs obs.exe",  WDNP_PROC_STREAM},

    /* Browsers */
    {"chrome.exe",          WDNP_PROC_BROWSER},
    {"msedge.exe",          WDNP_PROC_BROWSER},
    {"firefox.exe",         WDNP_PROC_BROWSER},

    /* Downloads */
    {"qbittorrent.exe",     WDNP_PROC_DOWNLOAD},
    {"utorrent.exe",        WDNP_PROC_DOWNLOAD},
    {"steam.exe",           WDNP_PROC_DOWNLOAD},
    {"steamwebhelper.exe",  WDNP_PROC_DOWNLOAD},
    {"epicgameslauncher.exe", WDNP_PROC_DOWNLOAD},

    /* VPN */
    {"openvpn.exe",         WDNP_PROC_VPN},
    {"wireguard.exe",       WDNP_PROC_VPN},
    {"nordvpn.exe",         WDNP_PROC_VPN},

    {NULL, WDNP_PROC_UNKNOWN}
};

/* ============================================================ */
/* Helpers                                                       */
/* ============================================================ */

static WDNP_PROC_KIND npproc_classify_name(const char *exe)
{
    int i;
    for (i = 0; g_proc_rules[i].name; i++) {
        if (_stricmp(exe, g_proc_rules[i].name) == 0)
            return g_proc_rules[i].kind;
    }
    return WDNP_PROC_UNKNOWN;
}

static UINT8 npproc_priority_of(WDNP_PROC_KIND kind)
{
    switch (kind) {
    case WDNP_PROC_ANTICHEAT: return 8;   /* FIX (Valorant): above GAME */
    case WDNP_PROC_GAME:      return 7;
    case WDNP_PROC_VOICE:     return 6;
    case WDNP_PROC_STREAM:    return 4;
    case WDNP_PROC_VPN:       return 5;
    case WDNP_PROC_BROWSER:   return 2;
    case WDNP_PROC_DOWNLOAD:  return 1;
    case WDNP_PROC_SYSTEM:    return 3;
    default:                  return 2;
    }
}

static void npproc_get_exe_name(UINT32 pid, char *out, size_t out_len)
{
    HANDLE h;
    char buf[MAX_PATH] = {0};
    DWORD size = sizeof(buf);

    out[0] = '\0';

    h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!h) return;

    if (QueryFullProcessImageNameA(h, 0, buf, &size)) {
        char *slash = strrchr(buf, '\\');
        const char *name = slash ? slash + 1 : buf;
        strncpy_s(out, out_len, name, _TRUNCATE);
    }

    CloseHandle(h);
}

/* ============================================================ */
/* Refresh — GetExtendedUdpTable                                 */
/* ============================================================ */

VOID WdnpProcRefresh(WDNP_PROC_CLASSIFIER *p, UINT64 now_ms)
{
    MIB_UDPTABLE_OWNER_PID *table = NULL;
    DWORD size = 0;
    DWORD result;
    UINT32 i;

    if (!p) return;

    /* Throttle: هر 2 ثانیه */
    if ((now_ms - p->LastRefreshMs) < WDNP_PROC_CACHE_TTL_MS) return;

    /* Get table size */
    result = GetExtendedUdpTable(NULL, &size, FALSE,
                                  AF_INET, UDP_TABLE_OWNER_PID, 0);
    if (result != ERROR_INSUFFICIENT_BUFFER) return;

    table = (MIB_UDPTABLE_OWNER_PID *)HeapAlloc(
        GetProcessHeap(), 0, size);
    if (!table) return;

    result = GetExtendedUdpTable(table, &size, FALSE,
                                  AF_INET, UDP_TABLE_OWNER_PID, 0);
    if (result != NO_ERROR) {
        HeapFree(GetProcessHeap(), 0, table);
        return;
    }

    EnterCriticalSection(&p->Lock);

    /* Reset entries */
    WdnpZero(p->Entries, sizeof(p->Entries));
    p->Count = 0;

    /* Build reverse map */
    for (i = 0; i < table->dwNumEntries && p->Count < WDNP_PROC_MAX_NAMES; i++) {
        MIB_UDPROW_OWNER_PID *row = &table->table[i];
        UINT16 port = (UINT16)ntohs((u_short)row->dwLocalPort);
        UINT32 pid  = row->dwOwningPid;

        WDNP_PROC_ENTRY *e = &p->Entries[p->Count];
        e->Pid        = pid;
        e->SrcPort    = port;
        e->LastSeenMs = now_ms;

        npproc_get_exe_name(pid, e->ExeName, sizeof(e->ExeName));
        e->Kind       = npproc_classify_name(e->ExeName);
        e->Priority   = npproc_priority_of(e->Kind);
        e->IsGame     = (e->Kind == WDNP_PROC_GAME);
        e->IsVoice    = (e->Kind == WDNP_PROC_VOICE);

        if (e->IsGame) InterlockedIncrement64(&p->GamesFound);

        p->Count++;
    }

    p->LastRefreshMs = now_ms;

    LeaveCriticalSection(&p->Lock);

    HeapFree(GetProcessHeap(), 0, table);
}

/* ============================================================ */
/* Lookup                                                        */
/* ============================================================ */

WDNP_PROC_KIND WdnpProcLookupByPort(WDNP_PROC_CLASSIFIER *p, UINT16 src_port)
{
    UINT32 i;
    WDNP_PROC_KIND result = WDNP_PROC_UNKNOWN;

    if (!p) return WDNP_PROC_UNKNOWN;

    InterlockedIncrement64(&p->Lookups);

    EnterCriticalSection(&p->Lock);
    for (i = 0; i < p->Count; i++) {
        if (p->Entries[i].SrcPort == src_port) {
            result = p->Entries[i].Kind;
            InterlockedIncrement64(&p->CacheHits);
            break;
        }
    }
    LeaveCriticalSection(&p->Lock);

    return result;
}

BOOL WdnpProcGetEntry(WDNP_PROC_CLASSIFIER *p,
                       UINT16 src_port,
                       WDNP_PROC_ENTRY *out)
{
    UINT32 i;
    BOOL ok = FALSE;
    if (!p || !out) return FALSE;

    EnterCriticalSection(&p->Lock);
    for (i = 0; i < p->Count; i++) {
        if (p->Entries[i].SrcPort == src_port) {
            *out = p->Entries[i];
            ok = TRUE;
            break;
        }
    }
    LeaveCriticalSection(&p->Lock);
    return ok;
}

/* ============================================================ */
/* Init / Destroy                                                */
/* ============================================================ */

BOOL WdnpProcInit(WDNP_PROC_CLASSIFIER *p, WDNP_CONFIG *cfg)
{
    if (!p || !cfg) return FALSE;
    WdnpZero(p, sizeof(*p));
    p->Cfg = cfg;
    InitializeCriticalSection(&p->Lock);
    return TRUE;
}

VOID WdnpProcDestroy(WDNP_PROC_CLASSIFIER *p)
{
    if (!p) return;
    DeleteCriticalSection(&p->Lock);
}

char *WdnpProcStatsJson(WDNP_PROC_CLASSIFIER *p)
{
    char *buf;
    SIZE_T cap = 512;
    int n;

    if (!p) return NULL;

    buf = (char *)HeapAlloc(GetProcessHeap(), 0, cap);
    if (!buf) return NULL;

    EnterCriticalSection(&p->Lock);
    n = _snprintf_s(buf, cap, _TRUNCATE,
        "{\"enabled\":%s,\"tracked\":%u,\"lookups\":%lld,\"games\":%lld}",
        p->Cfg->Process.Enabled ? "true" : "false",
        (unsigned)p->Count,
        (long long)InterlockedCompareExchange64(&p->Lookups, 0, 0),
        (long long)InterlockedCompareExchange64(&p->GamesFound, 0, 0));
    LeaveCriticalSection(&p->Lock);

    if (n < 0) { HeapFree(GetProcessHeap(), 0, buf); return NULL; }
    return buf;
}