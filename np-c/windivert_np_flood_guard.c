/*
 * windivert_np_flood_guard.c
 */

#ifndef UNICODE
#define UNICODE
#endif

#include <winsock2.h>
#include <windows.h>

#include "windivert_np_flood_guard.h"

/* ============================================================ */
/* Hashing                                                       */
/* ============================================================ */

static UINT32 npfg_hash_u32(UINT32 x, UINT32 mask)
{
    x *= 2654435761u;
    x ^= x >> 16;
    return x & mask;
}

/* ============================================================ */
/* Local IP check — flood guard نباید client خودمون رو بلاک کنه */
/* ============================================================ */

static BOOL npfg_is_local_ip(UINT32 ip_host_order)
{
    UINT8 b0 = (UINT8)((ip_host_order >> 24) & 0xFF);
    UINT8 b1 = (UINT8)((ip_host_order >> 16) & 0xFF);

    /* 127.0.0.0/8 — loopback */
    if (b0 == 127) return TRUE;

    /* 10.0.0.0/8 — private */
    if (b0 == 10) return TRUE;

    /* 192.168.0.0/16 — private */
    if (b0 == 192 && b1 == 168) return TRUE;

    /* 172.16.0.0/12 — private */
    if (b0 == 172 && b1 >= 16 && b1 <= 31) return TRUE;

    /* 169.254.0.0/16 — link-local (APIPA) */
    if (b0 == 169 && b1 == 254) return TRUE;

    return FALSE;
}

/* ============================================================ */
/* FIX (Valorant): Trusted game-server IP whitelist.            */
/*                                                              */
/* Riot Direct (AS6507) and CloudFront-fronted game servers     */
/* send periodic integrity-check spikes (Vanguard heartbeats,   */
/* matchmaking bursts, scoreboard updates). Without a whitelist  */
/* these legitimate bursts would trip the per-host flood guard  */
/* and get the game server blocked, disconnecting the player.   */
/*                                                              */
/* The list below is the publicly-documented Riot Direct CIDRs   */
/* plus CloudFront ranges that Riot uses for game-data relays.   */
/* It is intentionally coarse — we whitelist whole /16s and a   */
/* few /18s — because Riot rotates IPs within these blocks.      */
/*                                                              */
/* NOTE: host-order input (big-endian byte 0 is the MSB).       */
/*                                                              */
/* This function is non-static (extern) so the anti-cheat       */
/* bypass in windivert_np_core.c can reuse the same whitelist    */
/* to decide which TCP 5222/5223/2099/8393-8400 flows get the   */
/* bypass treatment (only Riot Direct peers, not random hosts).  */
/* ============================================================ */

BOOL npfg_is_trusted_game_server(UINT32 ip_host_order)
{
    UINT8 b0 = (UINT8)((ip_host_order >> 24) & 0xFF);
    UINT8 b1 = (UINT8)((ip_host_order >> 16) & 0xFF);
    UINT8 b2 = (UINT8)((ip_host_order >>  8) & 0xFF);

    /* Riot Direct AS6507 — primary game-data ranges.
     * These are the well-known Riot Direct allocations used for
     * Valorant / LoL / TFT game servers in NA/EU/AP regions. */
    if (b0 == 104 && b1 == 255) return TRUE;   /* 104.255.0.0/16 */
    if (b0 == 64 && b1 >= 124 && b1 <= 125) return TRUE;  /* 64.124.0.0/15ish */
    if (b0 == 23 && b1 == 92) return TRUE;     /* 23.92.0.0/16 — old Riot */
    if (b0 == 162 && b1 == 249) return TRUE;   /* 162.249.0.0/16 — Riot */
    if (b0 == 185 && b1 == 40) return TRUE;    /* 185.40.0.0/16 — Riot EU */

    /* CloudFront (Riot serves some game content via CloudFront).
     * These ranges are documented in AWS's CloudFront IP list.
     * We whitelist the /16 prefixes that Riot's CNAMES resolve
     * to most often. Coarse but safe. */
    if (b0 == 13 && b1 == 224) return TRUE;    /* 13.224.0.0/16 */
    if (b0 == 13 && b1 == 225) return TRUE;    /* 13.225.0.0/16 */
    if (b0 == 18 && b1 == 165) return TRUE;    /* 18.165.0.0/16 */
    if (b0 == 52 && b1 == 84) return TRUE;     /* 52.84.0.0/16 */
    if (b0 == 52 && b1 == 85) return TRUE;     /* 52.85.0.0/16 */
    if (b0 == 99 && b1 == 86) return TRUE;     /* 99.86.0.0/16 */
    if (b0 == 108 && b1 == 138) return TRUE;   /* 108.138.0.0/16 */
    if (b0 == 108 && b1 == 139) return TRUE;   /* 108.139.0.0/16 */
    if (b0 == 205 && b1 == 251) return TRUE;  /* 205.251.0.0/16 */
    if (b0 == 99 && b1 == 84) return TRUE;     /* 99.84.0.0/16 */
    if (b0 == 13 && b1 == 226) return TRUE;    /* 13.226.0.0/16 */
    if (b0 == 18 && b1 == 160) return TRUE;    /* 18.160.0.0/16 */
    if (b0 == 18 && b1 == 161) return TRUE;    /* 18.161.0.0/16 */

    /* Vanguard anti-cheat heartbeat endpoints (Riot auth
     * infrastructure). These can spike with integrity checks. */
    if (b0 == 52 && b1 == 94) return TRUE;     /* 52.94.0.0/16ish — Riot auth */
    if (b0 == 54 && b1 == 230) return TRUE;    /* 54.230.0.0/16 — CloudFront */
    if (b0 == 54 && b1 == 231) return TRUE;    /* 54.231.0.0/16 — CloudFront */

    (VOID)b2; /* currently unused; kept for future /18 granularity */
    return FALSE;
}

/* ============================================================ */
/* Hosts table                                                   */
/* ============================================================ */

static WDNP_FLOOD_HOST *npfg_host_find(WDNP_FLOOD_GUARD *g,
                                        UINT32 src_ip,
                                        BOOL create)
{
    UINT32 mask = WDNP_FLOOD_HOST_BUCKETS - 1;
    UINT32 h = npfg_hash_u32(src_ip, mask);
    UINT32 i;
    WDNP_FLOOD_HOST *free_slot = NULL;

    for (i = 0; i < WDNP_FLOOD_PROBE_LIMIT; i++) {
        WDNP_FLOOD_HOST *e = &g->Hosts[(h + i) & mask];

        if (e->InUse && e->SrcIP == src_ip)
            return e;

        if (!e->InUse && !free_slot)
            free_slot = e;
    }

    if (create && free_slot) {
        free_slot->InUse        = TRUE;
        free_slot->SrcIP        = src_ip;
        free_slot->PacketCount  = 0;
        free_slot->ByteCount    = 0;
        free_slot->WindowStartMs= 0;
        free_slot->LastSeenMs   = 0;
        g->HostCount++;
        return free_slot;
    }
    return NULL;
}

/* ============================================================ */
/* Blocks table                                                  */
/* ============================================================ */

static WDNP_FLOOD_BLOCK *npfg_block_find(WDNP_FLOOD_GUARD *g,
                                          UINT32 src_ip,
                                          BOOL create)
{
    UINT32 mask = WDNP_FLOOD_BLOCK_BUCKETS - 1;
    UINT32 h = npfg_hash_u32(src_ip, mask);
    UINT32 i;
    WDNP_FLOOD_BLOCK *free_slot = NULL;

    for (i = 0; i < WDNP_FLOOD_PROBE_LIMIT; i++) {
        WDNP_FLOOD_BLOCK *b = &g->Blocks[(h + i) & mask];

        if (b->InUse && b->SrcIP == src_ip)
            return b;

        if (!b->InUse && !free_slot)
            free_slot = b;
    }

    if (create && free_slot) {
        free_slot->InUse       = TRUE;
        free_slot->SrcIP       = src_ip;
        free_slot->BlockedAtMs = 0;
        g->BlockCount++;
        return free_slot;
    }
    return NULL;
}

static VOID npfg_block_remove(WDNP_FLOOD_GUARD *g, UINT32 src_ip)
{
    WDNP_FLOOD_BLOCK *b = npfg_block_find(g, src_ip, /*create=*/FALSE);
    if (b) {
        b->InUse = FALSE;
        b->SrcIP = 0;
        if (g->BlockCount > 0) g->BlockCount--;
    }
}

/* ============================================================ */
/* Init / destroy                                                */
/* ============================================================ */

BOOL WdnpFloodGuardInit(WDNP_FLOOD_GUARD *g, WDNP_CONFIG *cfg)
{
    if (!g || !cfg) return FALSE;

    WdnpZero(g, sizeof(*g));
    g->Cfg = cfg;

    if ((WDNP_FLOOD_HOST_BUCKETS  & (WDNP_FLOOD_HOST_BUCKETS  - 1)) != 0)
        return FALSE;
    if ((WDNP_FLOOD_BLOCK_BUCKETS & (WDNP_FLOOD_BLOCK_BUCKETS - 1)) != 0)
        return FALSE;

    /* ★ از config خونده می‌شه — دیگه هارد-کد نیست */
    g->MaxPktsPerSec   = cfg->ConnectionCore.UdpFloodPps  ?
                          cfg->ConnectionCore.UdpFloodPps  : 500000u;
    g->MaxBytesPerSec  = cfg->ConnectionCore.UdpFloodBps ?
                          cfg->ConnectionCore.UdpFloodBps : 1250000000ULL;
    g->BlockDurationSec= cfg->ConnectionCore.UdpBlockDurationSec;
    if (g->BlockDurationSec == 0)
        g->BlockDurationSec = 60;

    InitializeCriticalSection(&g->Lock);
    return TRUE;
}

VOID WdnpFloodGuardDestroy(WDNP_FLOOD_GUARD *g)
{
    if (!g) return;
    DeleteCriticalSection(&g->Lock);
}

/* ============================================================ */
/* Check                                                         */
/* ============================================================ */

BOOL WdnpFloodGuardCheck(WDNP_FLOOD_GUARD *g,
                          UINT32 src_ip,
                          SIZE_T payload_len,
                          UINT64 now_ms,
                          const char **out_reason)
{
    BOOL allowed = TRUE;
    BOOL over_pps = FALSE;
    BOOL over_bps = FALSE;
    const char *reason = NULL;
    BOOL should_block = FALSE;

    if (out_reason) *out_reason = NULL;
    if (!g) return TRUE;
    if (g->Cfg->ConnectionCore.UdpFloodProtect == 0) return TRUE;

    /* ★★★ Local IP bypass — relay خودش رو بلاک نکنه ★★★ */
    if (npfg_is_local_ip(src_ip)) return TRUE;

    /* FIX (Valorant): Trusted game-server bypass — Riot Direct
     * (AS6507) and CloudFront-fronted game servers send legitimate
     * bursts (heartbeats, matchmaking, scoreboard updates) that
     * would otherwise trip the per-host flood guard and get the
     * game server blocked, disconnecting the player. We whitelist
     * their CIDRs here so the flood guard never even looks at them. */
    if (npfg_is_trusted_game_server(src_ip)) return TRUE;

    EnterCriticalSection(&g->Lock);

    /* ─── 1. Already blocked? ─── */
    {
        WDNP_FLOOD_BLOCK *b = npfg_block_find(g, src_ip, /*create=*/FALSE);
        if (b && b->InUse) {
            UINT64 elapsed_ms = now_ms - b->BlockedAtMs;
            if (elapsed_ms < (UINT64)g->BlockDurationSec * 1000ULL) {
                allowed = FALSE;
                reason = "host blocked due to previous flood";
                LeaveCriticalSection(&g->Lock);
                if (out_reason) *out_reason = reason;
                return FALSE;
            }
            npfg_block_remove(g, src_ip);
        }
    }

    /* ─── 2. Update sliding window ─── */
    {
        WDNP_FLOOD_HOST *h = npfg_host_find(g, src_ip, /*create=*/TRUE);
        if (!h) {
            LeaveCriticalSection(&g->Lock);
            return TRUE;
        }

        h->LastSeenMs = now_ms;

        if (h->WindowStartMs == 0 ||
            (now_ms - h->WindowStartMs) >= 1000ULL) {
            h->WindowStartMs = now_ms;
            h->PacketCount   = 0;
            h->ByteCount     = 0;
        }

        h->PacketCount++;
        h->ByteCount += (UINT64)payload_len;

        if (h->PacketCount > g->MaxPktsPerSec)  over_pps = TRUE;
        if (h->ByteCount   > g->MaxBytesPerSec) over_bps = TRUE;
    }

    /* ─── 3. Block if exceeded ─── */
    if (over_pps || over_bps) {
        allowed = FALSE;
        should_block = TRUE;
        reason = over_pps ? "PPS limit exceeded" : "BPS limit exceeded";
    }

    if (should_block) {
        WDNP_FLOOD_BLOCK *b = npfg_block_find(g, src_ip, /*create=*/TRUE);
        if (b) b->BlockedAtMs = now_ms;
    }

    LeaveCriticalSection(&g->Lock);

    if (out_reason) *out_reason = reason;
    return allowed;
}

/* ============================================================ */
/* Maintenance                                                   */
/* ============================================================ */

UINT32 WdnpFloodGuardUnblockExpired(WDNP_FLOOD_GUARD *g, UINT64 now_ms)
{
    UINT32 i, unblocked = 0;

    if (!g) return 0;

    EnterCriticalSection(&g->Lock);

    for (i = 0; i < WDNP_FLOOD_BLOCK_BUCKETS; i++) {
        WDNP_FLOOD_BLOCK *b = &g->Blocks[i];
        if (!b->InUse) continue;

        if (now_ms - b->BlockedAtMs >=
            (UINT64)g->BlockDurationSec * 1000ULL) {
            b->InUse = FALSE;
            b->SrcIP = 0;
            if (g->BlockCount > 0) g->BlockCount--;
            unblocked++;
        }
    }

    LeaveCriticalSection(&g->Lock);
    return unblocked;
}

UINT32 WdnpFloodGuardCleanupStale(WDNP_FLOOD_GUARD *g,
                                   UINT64 now_ms,
                                   UINT64 max_idle_ms)
{
    UINT32 i, removed = 0;

    if (!g) return 0;

    EnterCriticalSection(&g->Lock);

    for (i = 0; i < WDNP_FLOOD_HOST_BUCKETS; i++) {
        WDNP_FLOOD_HOST *h = &g->Hosts[i];
        if (!h->InUse) continue;
        if (h->LastSeenMs != 0 &&
            (now_ms - h->LastSeenMs) > max_idle_ms) {
            h->InUse = FALSE;
            h->SrcIP = 0;
            if (g->HostCount > 0) g->HostCount--;
            removed++;
        }
    }

    LeaveCriticalSection(&g->Lock);
    return removed;
}

BOOL WdnpFloodGuardUnblock(WDNP_FLOOD_GUARD *g, UINT32 src_ip)
{
    BOOL ok = FALSE;

    if (!g) return FALSE;

    EnterCriticalSection(&g->Lock);
    {
        WDNP_FLOOD_BLOCK *b = npfg_block_find(g, src_ip, /*create=*/FALSE);
        if (b && b->InUse) {
            b->InUse = FALSE;
            b->SrcIP = 0;
            if (g->BlockCount > 0) g->BlockCount--;
            ok = TRUE;
        }
    }
    LeaveCriticalSection(&g->Lock);
    return ok;
}

UINT32 WdnpFloodGuardBlockedCount(WDNP_FLOOD_GUARD *g)
{
    UINT32 n;
    if (!g) return 0;
    EnterCriticalSection(&g->Lock);
    n = g->BlockCount;
    LeaveCriticalSection(&g->Lock);
    return n;
}

UINT32 WdnpFloodGuardTrackedCount(WDNP_FLOOD_GUARD *g)
{
    UINT32 n;
    if (!g) return 0;
    EnterCriticalSection(&g->Lock);
    n = g->HostCount;
    LeaveCriticalSection(&g->Lock);
    return n;
}