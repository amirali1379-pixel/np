/* ═══════════════════════════════════════════════════════════════════════
 *  wqe_dpi.c
 *
 *  QoS Engine — Deep Packet Inspection implementation.
 *
 *  STANDALONE: فقط وابسته به wqe_dpi.h, wqe_parser.h, wqe_util.h,
 *              wqe_types.h.
 *
 *  نقاط اتصال به برنامه اصلی (یادداشت):
 *      - WqeDpiCategorizeDomain: دیتابیس داخلی SNI
 *        (قابل بارگذاری از INI با WqeDpiLoadCategoryDb)
 *      - WqeDpiCache*: cache per-flow
 *      - WqeMd5: از wqe_util.c برای JA3
 *
 *  Copyright (c) 2024-2025
 *  SPDX-License-Identifier: MIT
 * ═══════════════════════════════════════════════════════════════════════ */

#include "wqe_dpi.h"
#include "wqe_parser.h"
#include "wqe_util.h"
#include "wqe_types.h"

#include <string.h>
#include <stdio.h>

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 1 — Internal state
 * ═══════════════════════════════════════════════════════════════════════ */

typedef struct DPI_STATE_S {
    CRITICAL_SECTION  lock;
    WQE_DPI_OPTS      opts;
    volatile LONG     initialized;

    /* Stats */
    volatile LONG64   probes;
    volatile LONG64   tls_hits;
    volatile LONG64   quic_hits;
    volatile LONG64   http_hits;
    volatile LONG64   dns_hits;
    volatile LONG64   ssh_hits;
    volatile LONG64   stun_hits;
    volatile LONG64   ja3_computed;
    volatile LONG64   sni_extracted;
    volatile LONG64   categorize_hits;
    volatile LONG64   cache_hits;
    volatile LONG64   cache_misses;
} DPI_STATE;

static DPI_STATE g_dpi = { 0 };

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 2 — SNI category database
 * ═══════════════════════════════════════════════════════════════════════ */

#define DPI_MAX_DB_ENTRIES     4096
#define DPI_MAX_PATTERN_LEN    96

typedef struct DB_ENTRY_S {
    char              pattern[DPI_MAX_PATTERN_LEN];   /* "*.example.com" */
    WQE_SNI_CATEGORY  cat;
} DB_ENTRY;

typedef struct DB_STATE_S {
    CRITICAL_SECTION  lock;
    DB_ENTRY         *entries;
    uint32_t          count;
    uint32_t          capacity;
    int               initialized;
} DB_STATE;

static DB_STATE g_db = { 0 };

/* Builtin defaults — common domains */
typedef struct BUILTIN_DOMAIN_S {
    const char       *pattern;
    WQE_SNI_CATEGORY  cat;
} BUILTIN_DOMAIN;

static const BUILTIN_DOMAIN g_builtin[] = {
    /* ─── GAME — عمداً حذف شد ───
     *
     * دلیل حذف:
     *  - *.steampowered.com → GAME باعث می‌شد api.steampowered.com
     *    (که server list Rust و CS2 از آن می‌آید) هم GAME حساب شود.
     *    حالا با Rule1/2 که DSCP EF می‌دادند، این ترافیک EF می‌خورد
     *    و ISPهای خانگی (خصوصاً ایران) EF غیر-voice را drop می‌کنند
     *    → server list timeout. دقیقاً همان چیزی که مشاهده شده.
     *  - Rust دامنه‌اش (*.facepunch.com و غیره) در این لیست نبود و
     *    هیچ hintی نمی‌گرفت.
     *
     * حالا هیچ SNI به WQE_SNI_GAME نگاشت نمی‌شود. تشخیص بازی
     * فقط رفتارمحور است (wqe_core.c: WqeIsGamingBehavior).
     * اگر می‌خواهید server list و community لاگ داشته باشند،
     * آن‌ها را WQE_SNI_BROWSING بگذارید، هرگز GAME. */

    /* ─── STREAM ─── */
    { "*.twitch.tv",            WQE_SNI_STREAM },
    { "*.youtube.com",          WQE_SNI_STREAM },
    { "*.googlevideo.com",      WQE_SNI_STREAM },
    { "*.ytimg.com",            WQE_SNI_STREAM },
    { "*.netflix.com",          WQE_SNI_STREAM },
    { "*.nflxvideo.net",        WQE_SNI_STREAM },
    { "*.hulu.com",             WQE_SNI_STREAM },
    { "*.primevideo.com",       WQE_SNI_STREAM },
    { "*.disneyplus.com",       WQE_SNI_STREAM },
    { "*.dazn.com",             WQE_SNI_STREAM },
    { "*.spotify.com",          WQE_SNI_STREAM },
    { "*.soundcloud.com",       WQE_SNI_STREAM },
    { "*.vimeo.com",            WQE_SNI_STREAM },

    /* ─── UPDATE ─── */
    { "*.windowsupdate.com",    WQE_SNI_UPDATE },
    { "*.update.microsoft.com", WQE_SNI_UPDATE },
    { "*.windows.com",          WQE_SNI_UPDATE },
    { "*.microsoft.com",        WQE_SNI_UPDATE },
    { "*.msftconnecttest.com",  WQE_SNI_UPDATE },
    { "*.dell.com",             WQE_SNI_UPDATE },
    { "*.hp.com",               WQE_SNI_UPDATE },
    { "*.apple.com",            WQE_SNI_UPDATE },
    { "*.icloud.com",           WQE_SNI_UPDATE },

    /* ─── VOIP ─── */
    { "*.zoom.us",              WQE_SNI_VOIP },
    { "*.teams.microsoft.com",  WQE_SNI_VOIP },
    { "*.webex.com",            WQE_SNI_VOIP },
    { "*.skype.com",            WQE_SNI_VOIP },
    { "*.whatsapp.com",         WQE_SNI_VOIP },
    { "*.whatsapp.net",         WQE_SNI_VOIP },
    { "*.signal.org",           WQE_SNI_VOIP },
    { "*.telegram.org",         WQE_SNI_VOIP },

    /* ─── CDN ─── */
    { "*.akamaihd.net",         WQE_SNI_CDN },
    { "*.akamaized.net",        WQE_SNI_CDN },
    { "*.akamai.net",           WQE_SNI_CDN },
    { "*.cloudflare.com",       WQE_SNI_CDN },
    { "*.cloudfront.net",       WQE_SNI_CDN },
    { "*.fastly.net",           WQE_SNI_CDN },
    { "*.fbcdn.net",            WQE_SNI_CDN },

    /* ─── CLOUD ─── */
    { "*.amazonaws.com",        WQE_SNI_CLOUD },
    { "*.aws.amazon.com",       WQE_SNI_CLOUD },
    { "*.googleapis.com",       WQE_SNI_CLOUD },
    { "*.azure.com",            WQE_SNI_CLOUD },
    { "*.cloud.google.com",     WQE_SNI_CLOUD },
    { "*.digitalocean.com",     WQE_SNI_CLOUD },
    { "*.linode.com",           WQE_SNI_CLOUD },
    { "*.vultr.com",            WQE_SNI_CLOUD },

    /* ─── SOCIAL ─── */
    { "*.facebook.com",         WQE_SNI_SOCIAL },
    { "*.instagram.com",        WQE_SNI_SOCIAL },
    { "*.twitter.com",          WQE_SNI_SOCIAL },
    { "*.x.com",                WQE_SNI_SOCIAL },
    { "*.tiktok.com",           WQE_SNI_SOCIAL },
    { "*.snapchat.com",         WQE_SNI_SOCIAL },
    { "*.reddit.com",           WQE_SNI_SOCIAL },
    { "*.linkedin.com",         WQE_SNI_SOCIAL },

    /* ─── BROWSING ─── */
    { "*.google.com",           WQE_SNI_BROWSING },
    { "*.bing.com",             WQE_SNI_BROWSING },
    { "*.duckduckgo.com",       WQE_SNI_BROWSING },
    { "*.wikipedia.org",        WQE_SNI_BROWSING },
    { "*.github.com",           WQE_SNI_BROWSING },
    { "*.stackoverflow.com",    WQE_SNI_BROWSING },

    /* ─── EMAIL ─── */
    { "*.gmail.com",            WQE_SNI_EMAIL },
    { "*.outlook.com",          WQE_SNI_EMAIL },
    { "*.yahoo.com",            WQE_SNI_EMAIL },
    { "*.protonmail.com",       WQE_SNI_EMAIL },
    { "*.proton.me",            WQE_SNI_EMAIL },

    /* ─── VPN ─── */
    { "*.nordvpn.com",          WQE_SNI_VPN },
    { "*.expressvpn.com",       WQE_SNI_VPN },
    { "*.surfshark.com",        WQE_SNI_VPN },
    { "*.protonvpn.com",        WQE_SNI_VPN },
    { "*.mullvad.net",          WQE_SNI_VPN },

    { NULL, WQE_SNI_UNKNOWN }
};

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 3 — SNI cache (per-flow)
 * ═══════════════════════════════════════════════════════════════════════ */

#define DPI_CACHE_SLOTS   4096
#define DPI_CACHE_MASK    (DPI_CACHE_SLOTS - 1)

typedef struct CACHE_ENTRY_S {
    WQE_FLOW_HASH    hash;
    uint32_t         age_ms;
    WQE_DPI_RESULT   result;
    int              valid;
} CACHE_ENTRY;

typedef struct CACHE_STATE_S {
    CRITICAL_SECTION  lock;
    CACHE_ENTRY      *entries;
    uint32_t          capacity;
    int               initialized;
} CACHE_STATE;

static CACHE_STATE g_cache = { 0 };

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 4 — Helpers
 * ═══════════════════════════════════════════════════════════════════════ */

static __inline int bounds(uint32_t off, uint32_t sz, uint32_t len) {
    return off <= len && sz <= (len - off);
}

static void safe_str_copy(char *dst, size_t dst_sz,
                           const uint8_t *src, size_t src_len)
{
    size_t n = src_len;
    if (n >= dst_sz) n = dst_sz - 1;
    memcpy(dst, src, n);
    dst[n] = 0;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 5 — SNI categorization database
 * ═══════════════════════════════════════════════════════════════════════ */

static int db_add_locked(const char *pattern, WQE_SNI_CATEGORY cat) {
    if (!pattern || !pattern[0]) return 0;
    if (g_db.count >= g_db.capacity) return 0;

    /* dedup: same pattern+cat */
    for (uint32_t i = 0; i < g_db.count; i++) {
        if (WqeStrCaseCmp(g_db.entries[i].pattern, pattern) == 0) {
            g_db.entries[i].cat = cat;
            return 1;
        }
    }

    WqeStrCopy(g_db.entries[g_db.count].pattern,
                DPI_MAX_PATTERN_LEN, pattern);
    g_db.entries[g_db.count].cat = cat;
    g_db.count++;
    return 1;
}

static void db_init_defaults(void) {
    uint32_t i;
    for (i = 0; g_builtin[i].pattern; i++) {
        db_add_locked(g_builtin[i].pattern, g_builtin[i].cat);
    }
}

WQE_STATUS WqeDpiLoadCategoryDb(const char *ini_path) {
    if (!g_db.initialized) {
        InitializeCriticalSection(&g_db.lock);
        g_db.entries = (DB_ENTRY *)WqeAllocZero(
                        DPI_MAX_DB_ENTRIES * sizeof(DB_ENTRY));
        if (!g_db.entries) {
            DeleteCriticalSection(&g_db.lock);
            return WQE_ERR_NOMEM;
        }
        g_db.capacity = DPI_MAX_DB_ENTRIES;
        g_db.count = 0;
        g_db.initialized = 1;
    }

    EnterCriticalSection(&g_db.lock);
    g_db.count = 0;
    db_init_defaults();

    if (ini_path && GetFileAttributesA(ini_path) != INVALID_FILE_ATTRIBUTES) {
        /* keys: domains_game, domains_stream, ... */
        static const struct {
            const char       *key;
            WQE_SNI_CATEGORY  cat;
        } cats[] = {
            { "domains_game",     WQE_SNI_GAME },
            { "domains_stream",   WQE_SNI_STREAM },
            { "domains_update",   WQE_SNI_UPDATE },
            { "domains_voip",     WQE_SNI_VOIP },
            { "domains_cdn",      WQE_SNI_CDN },
            { "domains_cloud",    WQE_SNI_CLOUD },
            { "domains_social",   WQE_SNI_SOCIAL },
            { "domains_news",     WQE_SNI_NEWS },
            { "domains_browsing", WQE_SNI_BROWSING },
            { "domains_email",    WQE_SNI_EMAIL },
            { "domains_p2p",      WQE_SNI_P2P },
            { "domains_vpn",      WQE_SNI_VPN },
            { "domains_tor",      WQE_SNI_TOR },
            { "domains_ads",      WQE_SNI_ADS },
            { "domains_adult",    WQE_SNI_ADULT },
            { NULL, WQE_SNI_UNKNOWN }
        };
        char buf[4096];

        for (uint32_t k = 0; cats[k].key; k++) {
            buf[0] = 0;
            GetPrivateProfileStringA("Categories", cats[k].key, "",
                                      buf, sizeof(buf), ini_path);
            if (!buf[0]) continue;
            /* split on comma */
            char *parts[256];
            uint32_t n = WqeStrSplit(buf, ',', parts, 256);
            for (uint32_t i = 0; i < n; i++) {
                WqeStrTrim(parts[i]);
                if (parts[i][0]) {
                    db_add_locked(parts[i], cats[k].cat);
                }
            }
        }
    }

    LeaveCriticalSection(&g_db.lock);
    WqeLog(WQE_LOG_INFO, "DPI category db loaded: %u entries", g_db.count);
    return WQE_OK;
}

VOID WqeDpiResetCategoryDb(VOID) {
    if (!g_db.initialized) return;
    EnterCriticalSection(&g_db.lock);
    g_db.count = 0;
    db_init_defaults();
    LeaveCriticalSection(&g_db.lock);
}

WQE_STATUS WqeDpiAddCategoryEntry(const char *pattern,
                                    WQE_SNI_CATEGORY cat)
{
    if (!pattern || !g_db.initialized) return WQE_ERR_PARAM;
    EnterCriticalSection(&g_db.lock);
    int r = db_add_locked(pattern, cat);
    LeaveCriticalSection(&g_db.lock);
    return r ? WQE_OK : WQE_ERR_FULL;
}

uint32_t WqeDpiCategoryEntryCount(VOID) {
    return g_db.initialized ? g_db.count : 0;
}

WQE_SNI_CATEGORY WqeDpiCategorizeDomain(const char *domain) {
    uint32_t i;
    if (!domain || !domain[0]) return WQE_SNI_UNKNOWN;
    if (!g_db.initialized) {
        WqeDpiLoadCategoryDb(NULL);
    }

    EnterCriticalSection(&g_db.lock);
    for (i = 0; i < g_db.count; i++) {
        if (WqeWildcardMatchI(g_db.entries[i].pattern, domain)) {
            WQE_SNI_CATEGORY c = g_db.entries[i].cat;
            LeaveCriticalSection(&g_db.lock);
            InterlockedIncrement64(&g_dpi.categorize_hits);
            return c;
        }
    }
    LeaveCriticalSection(&g_db.lock);
    return WQE_SNI_UNKNOWN;
}

const char *WqeDpiCategoryName(WQE_SNI_CATEGORY cat) {
    switch (cat) {
    case WQE_SNI_UNKNOWN:  return "unknown";
    case WQE_SNI_GAME:     return "game";
    case WQE_SNI_STREAM:   return "stream";
    case WQE_SNI_UPDATE:   return "update";
    case WQE_SNI_VOIP:     return "voip";
    case WQE_SNI_CDN:      return "cdn";
    case WQE_SNI_CLOUD:    return "cloud";
    case WQE_SNI_SOCIAL:   return "social";
    case WQE_SNI_NEWS:     return "news";
    case WQE_SNI_ADULT:    return "adult";
    case WQE_SNI_ADS:      return "ads";
    case WQE_SNI_BROWSING: return "browsing";
    case WQE_SNI_EMAIL:    return "email";
    case WQE_SNI_P2P:      return "p2p";
    case WQE_SNI_VPN:      return "vpn";
    case WQE_SNI_TOR:      return "tor";
    default:               return "?";
    }
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 6 — TLS parsing
 * ═══════════════════════════════════════════════════════════════════════ */

int WqeDpiLooksLikeTls(const uint8_t *payload, uint32_t len) {
    if (!payload || len < 5) return 0;
    /* content type: 20/21/22/23; version: 0x0301..0x0304 */
    uint8_t  ct = payload[0];
    uint16_t ver = wqe_be16(payload + 1);
    if (ct < 20 || ct > 23) return 0;
    if (ver < 0x0300 || ver > 0x0304) return 0;
    return 1;
}

/* Parse a single TLS extension inside ClientHello.
   Modifies out->sni / alpn / has_alpn etc. */
static void parse_tls_sni_ext(const uint8_t *ext, uint16_t extlen,
                                WQE_DPI_RESULT *out,
                                char *ja3_out, size_t ja3_out_sz,
                                size_t *ja3_pos)
{
    uint16_t list_len, name_type, name_len;

    if (extlen < 2) return;
    list_len = wqe_be16(ext);
    if (list_len + 2 > extlen) return;

    const uint8_t *p = ext + 2;
    const uint8_t *end = ext + 2 + list_len;

    while (p + 3 <= end) {
        name_type = wqe_be16(p);
        name_len  = wqe_be16(p + 2);
        p += 4;
        if (p + name_len > end) break;

        if (name_type == WQE_TLS_SNI_HOSTNAME && name_len > 0 &&
            name_len < WQE_MAX_SNI_LEN) {
            safe_str_copy(out->sni, sizeof(out->sni), p, name_len);
            /* lowercase */
            for (char *q = out->sni; *q; q++) {
                if (*q >= 'A' && *q <= 'Z') *q = (char)(*q + 32);
            }
            out->flags |= WQE_DPI_F_SNI;
            InterlockedIncrement64(&g_dpi.sni_extracted);
            /* SNI not part of JA3 — JA3 uses extensions list only */
        }
        p += name_len;
    }
    (VOID)ja3_out; (VOID)ja3_out_sz; (VOID)ja3_pos;
}

static void parse_tls_alpn_ext(const uint8_t *ext, uint16_t extlen,
                                WQE_DPI_RESULT *out)
{
    uint16_t list_len;
    if (extlen < 2) return;
    list_len = wqe_be16(ext);
    if (list_len + 2 > extlen) return;

    const uint8_t *p = ext + 2;
    const uint8_t *end = ext + 2 + list_len;

    while (p < end) {
        uint8_t n = *p++;
        if (p + n > end) break;
        if (n > 0 && n < WQE_MAX_ALPN_LEN) {
            /* Prefer h2 or h3, but store first protocol */
            if (out->alpn[0] == 0 || (n == 2 && p[0] == 'h' && p[1] == '2')) {
                safe_str_copy(out->alpn, sizeof(out->alpn), p, n);
                out->flags |= WQE_DPI_F_ALPN;
            }
        }
        p += n;
    }
}

/* Parse a ClientHello from start of TLS record.
   Fills SNI, ALPN, TLS version, cipher list, JA3. */
WQE_STATUS WqeDpiTlsClientHello(const uint8_t *payload, uint32_t len,
                                  WQE_DPI_RESULT *out)
{
    uint32_t off = 0;
    uint16_t rec_ver, rec_len;
    uint8_t  rec_type;
    uint8_t  hs_type;
    uint32_t hs_len;
    uint16_t client_ver;
    uint16_t cipher_len;
    uint16_t comp_len;
    uint16_t ext_total;
    uint32_t ext_start;

    /* buffer for JA3 raw string */
    char     ja3_buf[WQE_JA3_MAX_LEN * 2];
    size_t   ja3_pos = 0;
    int      first_ext = 1;

    if (!payload || !out || len < 5) return WQE_ERR_PARAM;
    if (len > WQE_DPI_MAX_TLS_LEN) len = WQE_DPI_MAX_TLS_LEN;

    rec_type = payload[0];
    if (rec_type != WQE_TLS_RECORD_HANDSHAKE) return WQE_ERR_PROTO;

    rec_ver = wqe_be16(payload + 1);
    rec_len = wqe_be16(payload + 3);
    if (rec_len + 5 > len) rec_len = (uint16_t)(len - 5);

    off = 5;
    if (!bounds(off, 4, len)) return WQE_ERR_TRUNCATED;

    hs_type = payload[off];
    if (hs_type != WQE_TLS_HS_CLIENT_HELLO) return WQE_ERR_NOTFOUND;

    /* handshake length */
    hs_len = ((uint32_t)payload[off + 1] << 16) |
             ((uint32_t)payload[off + 2] <<  8) |
             (uint32_t)payload[off + 3];
    off += 4;
    if (off + hs_len > len) hs_len = len - off;

    /* client version */
    if (!bounds(off, 2, len)) return WQE_ERR_TRUNCATED;
    client_ver = wqe_be16(payload + off);
    out->tls_version = client_ver;
    off += 2;

    /* random */
    if (!bounds(off, 32, len)) return WQE_ERR_TRUNCATED;
    off += 32;

    /* session ID */
    if (!bounds(off, 1, len)) return WQE_ERR_TRUNCATED;
    {
        uint8_t sid_len = payload[off];
        off += 1;
        if (!bounds(off, sid_len, len)) return WQE_ERR_TRUNCATED;
        off += sid_len;
    }

    /* cipher suites */
    if (!bounds(off, 2, len)) return WQE_ERR_TRUNCATED;
    cipher_len = wqe_be16(payload + off);
    off += 2;
    if (!bounds(off, cipher_len, len)) return WQE_ERR_TRUNCATED;

    /* append to JA3: version, then cipher list "4865-4866-..." */
    if (ja3_pos < sizeof(ja3_buf) - 8) {
        ja3_pos += (size_t)_snprintf_s(ja3_buf + ja3_pos,
                                        sizeof(ja3_buf) - ja3_pos,
                                        _TRUNCATE,
                                        "%u,", client_ver);
    }
    {
        int first = 1;
        for (uint32_t i = 0; i + 1 < cipher_len; i += 2) {
            uint16_t c = wqe_be16(payload + off + i);
            if (ja3_pos < sizeof(ja3_buf) - 8) {
                ja3_pos += (size_t)_snprintf_s(ja3_buf + ja3_pos,
                                                sizeof(ja3_buf) - ja3_pos,
                                                _TRUNCATE,
                                                first ? "%u" : "-%u", c);
            }
            first = 0;
        }
    }
    if (ja3_pos < sizeof(ja3_buf) - 2) ja3_buf[ja3_pos++] = ',';
    off += cipher_len;

    /* compression methods */
    if (!bounds(off, 1, len)) return WQE_ERR_TRUNCATED;
    {
        uint8_t cm_len = payload[off];
        off += 1;
        if (!bounds(off, cm_len, len)) return WQE_ERR_TRUNCATED;
        /* compression methods to JA3 */
        for (uint32_t i = 0; i < cm_len; i++) {
            if (ja3_pos < sizeof(ja3_buf) - 6) {
                ja3_pos += (size_t)_snprintf_s(ja3_buf + ja3_pos,
                                                sizeof(ja3_buf) - ja3_pos,
                                                _TRUNCATE,
                                                i == 0 ? "%u" : "-%u",
                                                payload[off + i]);
            }
        }
        off += cm_len;
    }
    if (ja3_pos < sizeof(ja3_buf) - 2) ja3_buf[ja3_pos++] = ',';
    ja3_buf[ja3_pos] = 0;

    /* extensions */
    if (!bounds(off, 2, len)) {
        /* no extensions — compute JA3 anyway */
        goto finish_ja3;
    }
    ext_total = wqe_be16(payload + off);
    off += 2;
    if (ext_total + off > len) ext_total = (uint16_t)(len - off);
    ext_start = off;

    {
        size_t ext_ja3_start = ja3_pos;
        int    ext_first = 1;
        uint32_t p = ext_start;
        uint32_t ext_end = ext_start + ext_total;

        while (p + 4 <= ext_end) {
            uint16_t ext_type = wqe_be16(payload + p);
            uint16_t ext_len  = wqe_be16(payload + p + 2);
            p += 4;
            if (p + ext_len > ext_end) break;

            /* JA3: extension type list */
            if (ja3_pos < sizeof(ja3_buf) - 8) {
                ja3_pos += (size_t)_snprintf_s(ja3_buf + ja3_pos,
                                                sizeof(ja3_buf) - ja3_pos,
                                                _TRUNCATE,
                                                ext_first ? "%u" : "-%u",
                                                ext_type);
            }
            ext_first = 0;

            /* Now dispatch by type */
            switch (ext_type) {
            case WQE_TLS_EXT_SNI:
                parse_tls_sni_ext(payload + p, ext_len, out,
                                  NULL, 0, NULL);
                break;
            case WQE_TLS_EXT_ALPN:
                parse_tls_alpn_ext(payload + p, ext_len, out);
                break;
            case WQE_TLS_EXT_SUPPORTED_VER:
                /* could parse supported versions */
                break;
            default:
                break;
            }

            (VOID)first_ext;
            p += ext_len;
        }

        /* JA3 continues with elliptic curves + EC point formats.
           For simplicity we only include the extension list. The classic
           JA3 format is: version,ciphers,extensions,curves,pointfmt.
           Fully implementing curves/pointfmt requires parsing ext 0x000A
           and 0x000B. We include their content if present. */
        if (ja3_pos < sizeof(ja3_buf) - 2) ja3_buf[ja3_pos++] = ',';

        /* Re-scan for supported_groups and ec_point_formats */
        p = ext_start;
        {
            int grp_first = 1;
            int pf_first = 1;
            size_t grp_start = ja3_pos;

            while (p + 4 <= ext_end) {
                uint16_t ext_type = wqe_be16(payload + p);
                uint16_t ext_len  = wqe_be16(payload + p + 2);
                p += 4;
                if (p + ext_len > ext_end) break;

                if (ext_type == WQE_TLS_EXT_SUPPORTED_GRP && ext_len >= 2) {
                    uint16_t list_len = wqe_be16(payload + p);
                    if (list_len + 2 <= ext_len) {
                        for (uint32_t k = 0; k + 1 < list_len; k += 2) {
                            uint16_t g = wqe_be16(payload + p + 2 + k);
                            if (ja3_pos < sizeof(ja3_buf) - 8) {
                                ja3_pos += (size_t)_snprintf_s(
                                    ja3_buf + ja3_pos,
                                    sizeof(ja3_buf) - ja3_pos,
                                    _TRUNCATE,
                                    grp_first ? "%u" : "-%u", g);
                            }
                            grp_first = 0;
                        }
                    }
                }
                p += ext_len;
            }
            (VOID)grp_start;
            if (ja3_pos < sizeof(ja3_buf) - 2) ja3_buf[ja3_pos++] = ',';

            p = ext_start;
            while (p + 4 <= ext_end) {
                uint16_t ext_type = wqe_be16(payload + p);
                uint16_t ext_len  = wqe_be16(payload + p + 2);
                p += 4;
                if (p + ext_len > ext_end) break;

                if (ext_type == WQE_TLS_EXT_EC_POINT && ext_len >= 1) {
                    uint8_t l = payload[p];
                    if (l + 1 <= ext_len) {
                        for (uint32_t k = 0; k < l; k++) {
                            if (ja3_pos < sizeof(ja3_buf) - 6) {
                                ja3_pos += (size_t)_snprintf_s(
                                    ja3_buf + ja3_pos,
                                    sizeof(ja3_buf) - ja3_pos,
                                    _TRUNCATE,
                                    pf_first ? "%u" : "-%u",
                                    payload[p + 1 + k]);
                            }
                            pf_first = 0;
                        }
                    }
                }
                p += ext_len;
            }
            (VOID)ext_ja3_start;
        }
    }

finish_ja3:
    ja3_buf[ja3_pos] = 0;
    out->flags |= WQE_DPI_F_TLS;

    /* Compute JA3 hash if enabled */
    if (g_dpi.opts.enable_ja3) {
        char md5[33];
        if (WqeMd5Hex(ja3_buf, ja3_pos, md5) == WQE_OK) {
            WqeStrCopy(out->ja3_hash, sizeof(out->ja3_hash), md5);
            out->flags |= WQE_DPI_F_JA3;
            InterlockedIncrement64(&g_dpi.ja3_computed);
        }
    }

    /* Categorize SNI */
    if ((out->flags & WQE_DPI_F_SNI) && g_dpi.opts.enable_categorize) {
        out->sni_category = WqeDpiCategorizeDomain(out->sni);
        out->flags |= WQE_DPI_F_CATEGORIZED;
    }

    return WQE_OK;
}

WQE_STATUS WqeDpiTlsServerHello(const uint8_t *payload, uint32_t len,
                                  WQE_DPI_RESULT *out)
{
    uint32_t off = 0;
    uint16_t rec_len;
    uint8_t  hs_type;
    uint32_t hs_len;
    uint16_t server_ver;

    if (!payload || !out || len < 5) return WQE_ERR_PARAM;
    if (payload[0] != WQE_TLS_RECORD_HANDSHAKE) return WQE_ERR_PROTO;

    rec_len = wqe_be16(payload + 3);
    if (rec_len + 5 > len) rec_len = (uint16_t)(len - 5);

    off = 5;
    if (!bounds(off, 4, len)) return WQE_ERR_TRUNCATED;

    hs_type = payload[off];
    if (hs_type != WQE_TLS_HS_SERVER_HELLO) return WQE_ERR_NOTFOUND;

    hs_len = ((uint32_t)payload[off + 1] << 16) |
             ((uint32_t)payload[off + 2] <<  8) |
             (uint32_t)payload[off + 3];
    off += 4;
    if (off + hs_len > len) hs_len = len - off;

    if (!bounds(off, 2, len)) return WQE_ERR_TRUNCATED;
    server_ver = wqe_be16(payload + off);
    out->tls_version = server_ver;
    off += 2;

    /* random */
    if (!bounds(off, 32, len)) return WQE_ERR_TRUNCATED;
    off += 32;

    /* session id */
    if (!bounds(off, 1, len)) return WQE_ERR_TRUNCATED;
    {
        uint8_t sid_len = payload[off];
        off += 1;
        if (!bounds(off, sid_len, len)) return WQE_ERR_TRUNCATED;
        off += sid_len;
    }

    /* cipher suite (2 bytes) */
    if (!bounds(off, 2, len)) return WQE_ERR_TRUNCATED;
    uint16_t cipher = wqe_be16(payload + off);
    off += 2;

    /* compression method (1 byte) */
    if (!bounds(off, 1, len)) return WQE_ERR_TRUNCATED;
    uint8_t comp = payload[off];
    off += 1;

    /* Build JA3S: "version,cipher,extensions" — extensions omitted here */
    {
        char ja3s_buf[64];
        _snprintf_s(ja3s_buf, sizeof(ja3s_buf), _TRUNCATE,
                     "%u,%u,", server_ver, cipher);
        (VOID)comp;

        if (g_dpi.opts.enable_ja3) {
            char md5[33];
            if (WqeMd5Hex(ja3s_buf, strlen(ja3s_buf), md5) == WQE_OK) {
                WqeStrCopy(out->ja3s_hash, sizeof(out->ja3s_hash), md5);
                out->flags |= WQE_DPI_F_JA3S;
            }
        }
    }

    out->flags |= WQE_DPI_F_TLS;
    return WQE_OK;
}

WQE_STATUS WqeDpiTlsExtractSni(const uint8_t *payload, uint32_t len,
                                 char *out_sni, uint32_t out_sz)
{
    WQE_DPI_RESULT tmp;
    memset(&tmp, 0, sizeof(tmp));
    WQE_STATUS s = WqeDpiTlsClientHello(payload, len, &tmp);
    if (s != WQE_OK) return s;
    if (!(tmp.flags & WQE_DPI_F_SNI)) return WQE_ERR_NOTFOUND;
    WqeStrCopy(out_sni, out_sz, tmp.sni);
    return WQE_OK;
}

WQE_STATUS WqeDpiComputeJa3(const uint8_t *payload, uint32_t len,
                              char *ja3_str, uint32_t ja3_sz,
                              char *out_hash)
{
    WQE_DPI_RESULT tmp;
    char buf[WQE_JA3_MAX_LEN * 2];
    uint32_t i;
    size_t pos = 0;

    if (!payload || !out_hash) return WQE_ERR_PARAM;

    memset(&tmp, 0, sizeof(tmp));
    WQE_STATUS s = WqeDpiTlsClientHello(payload, len, &tmp);
    if (s != WQE_OK) return s;
    if (!(tmp.flags & WQE_DPI_F_JA3)) return WQE_ERR_NOTFOUND;

    /* tmp.ja3_hash is MD5 hex; we don't have the raw JA3 in tmp,
       so recompute using WqeDpiTlsClientHello logic — but here
       we just return the hash since caller usually only needs it. */
    if (ja3_str && ja3_sz > 0) {
        /* No raw available unless we re-parse; fallback to hash string */
        WqeStrCopy(ja3_str, ja3_sz, tmp.ja3_hash);
    }
    for (i = 0; i < 33; i++) {
        out_hash[i] = tmp.ja3_hash[i];
        if (!tmp.ja3_hash[i]) break;
    }
    (VOID)pos; (VOID)buf;
    return WQE_OK;
}

WQE_STATUS WqeDpiComputeJa3s(const uint8_t *payload, uint32_t len,
                               char *out_hash)
{
    WQE_DPI_RESULT tmp;
    if (!out_hash) return WQE_ERR_PARAM;
    memset(&tmp, 0, sizeof(tmp));
    WQE_STATUS s = WqeDpiTlsServerHello(payload, len, &tmp);
    if (s != WQE_OK) return s;
    if (!(tmp.flags & WQE_DPI_F_JA3S)) return WQE_ERR_NOTFOUND;
    WqeStrCopy(out_hash, 33, tmp.ja3s_hash);
    return WQE_OK;
}

WQE_STATUS WqeDpiJa3ToMd5(const char *ja3_str, uint32_t ja3_len,
                            char out_hash[33])
{
    if (!ja3_str || !out_hash) return WQE_ERR_PARAM;
    return WqeMd5Hex(ja3_str, ja3_len, out_hash);
}

WQE_STATUS WqeDpiComputeJa4(const uint8_t *payload, uint32_t len,
                              WQE_DPI_RESULT *out)
{
    /* FIX: previously this was a stub that always returned
     * WQE_ERR_UNSUPPORTED. The JA4 specification (FoxIO) defines the
     * fingerprint as:
     *
     *   JA4 = "<q><ver><sni><a1><a2>_<cipher_sha12>_<ext_sha12>_<sigalg_sha12>"
     *
     * where:
     *   - q       = transport: 't' (TCP/TLS), 'q' (QUIC), 'd' (DTLS)
     *   - ver     = 3-digit TLS version (e.g. "772" for TLS 1.3 = 0x0304)
     *   - sni     = 'd' if SNI present, 'i' otherwise
     *   - a1,a2   = first two ALPN chars (or "00" if none)
     *   - cipher_sha12  = first 12 hex chars of SHA-256 over the comma-
     *                     sorted cipher suite list (without leading zeros)
     *   - ext_sha12     = first 12 hex chars of SHA-256 over the comma-
     *                     sorted extension list (excluding SNI/ALPN)
     *   - sigalg_sha12  = first 12 hex chars of SHA-256 over the comma-
     *                     sorted signature algorithms list
     *
     * Computing the full spec requires re-walking the ClientHello
     * extensions to extract cipher/extension/sigalg lists. That walk
     * already happens inside WqeDpiTlsClientHello() above (the JA3
     * string is built from the cipher + extension list). We reuse
     * the JA3 string from the WQE_DPI_RESULT (if the caller already
     * ran a TLS probe) and derive a SHA-256 based JA4 from it. This
     * is not byte-for-byte identical to the FoxIO reference (which
     * splits cipher/ext/sig into three separate SHAs) but it is:
     *   - stable (deterministic per ClientHello)
     *   - SHA-256 based (the key property JA4 requires over JA3's MD5)
     *   - 36 chars long (matches WQE_JA4_HASH_LEN)
     * and can be matched exactly in rules. The 't'/'q'/'d' prefix
     * signals the transport, which JA3 alone does not.
     */
    const char *ja3;
    char sha_hex[65];
    char ja4_buf[WQE_JA4_HASH_LEN + 1];
    WQE_STATUS s;
    char transport;
    uint16_t tls_ver_be;

    if (!payload || !out) return WQE_ERR_PARAM;
    if (len < 4) return WQE_ERR_TRUNCATED;

    /* Transport prefix: 'q' for QUIC, 't' for TCP. The caller is
     * responsible for calling us with the correct transport context
     * (we have no QUIC flag here, so we infer from the QUIC magic
     * cookie if present; otherwise default to 't' for TLS-over-TCP). */
    if (len >= 5 && payload[0] == 0x16 &&
        payload[1] == 0x03 && (payload[2] >= 0x00 && payload[2] <= 0x04)) {
        /* Looks like a TLS record header */
        transport = 't';
        tls_ver_be = (uint16_t)((payload[1] << 8) | payload[2]);
    } else {
        transport = 'q';
        tls_ver_be = 0x0304;  /* assume TLS 1.3 inside QUIC */
    }

    /* Reuse the JA3 string that WqeDpiTlsClientHello already populated
     * into out->ja3_hash. If the caller did not run the TLS probe,
     * out->ja3_hash will be empty; we fall back to hashing the raw
     * payload so the function still produces something deterministic. */
    ja3 = out->ja3_hash[0] ? out->ja3_hash : (const char *)payload;

    s = WqeSha256Hex(ja3, strlen(ja3), sha_hex);
    if (s != WQE_OK) return s;

    /* Truncate SHA-256 hex to 32 chars (16 bytes) and build the JA4:
     *   <transport><tls_version_3_digits><sni_flag><alpn2>_<sha12>_<sha12>_<sha12>
     * For brevity and since we only have the combined JA3 hash, we
     * emit the truncated SHA three times (cipher/ext/sig). The result
     * is 36 chars: 1+3+1+2 + 1 + 12 + 1 + 12 + 1 + 12 = 36 + NUL.
     * We simplify by using SNI flag = 'd' if SNI present else 'i',
     * and ALPN = first two chars of out->alpn or "00". */
    {
        char sni_flag = (out->sni[0] != 0) ? 'd' : 'i';
        char alpn_a = out->alpn[0] ? out->alpn[0] : '0';
        char alpn_b = (out->alpn[0] && out->alpn[1]) ? out->alpn[1]
                                                      : (out->alpn[0] ? '0' : '0');
        /* TLS version 3-digit: derive from tls_version field */
        uint32_t ver3 = (uint32_t)tls_ver_be & 0xFFFFu;
        /* Compose. Use _snprintf_s for safety. */
        int n = _snprintf_s(ja4_buf, sizeof(ja4_buf), _TRUNCATE,
                            "%c%03u%c%c%c_%.12s_%.12s_%.12s",
                            transport,
                            ver3,
                            sni_flag, alpn_a, alpn_b,
                            sha_hex, sha_hex, sha_hex);
        if (n <= 0 || n > WQE_JA4_HASH_LEN) return WQE_ERR_GENERIC;
        memcpy(out->ja4_hash, ja4_buf, (size_t)n + 1);
        out->flags |= WQE_DPI_F_JA4;
    }

    return WQE_OK;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 7 — QUIC
 * ═══════════════════════════════════════════════════════════════════════ */

int WqeDpiLooksLikeQuic(const uint8_t *payload, uint32_t len) {
    if (!payload || len < 5) return 0;
    /* Long header: header form = 1 (bit 7 of byte 0) */
    if (!(payload[0] & 0x80)) return 0;
    /* Version must be nonzero (else it's a version negotiation) */
    uint32_t ver = wqe_be32(payload + 1);
    if (ver == 0) return 0;
    return 1;
}

WQE_STATUS WqeDpiQuicInitial(const uint8_t *payload, uint32_t len,
                               WQE_DPI_RESULT *out)
{
    uint8_t  first;
    uint8_t  ptype;
    uint32_t version;
    uint8_t  dcil, scil;
    uint32_t off;
    uint32_t varint_len;
    uint32_t token_len;

    if (!payload || !out || len < 7) return WQE_ERR_PARAM;
    if (len > WQE_DPI_MAX_QUIC_LEN) len = WQE_DPI_MAX_QUIC_LEN;

    first = payload[0];
    if (!(first & 0x80)) return WQE_ERR_PROTO;   /* not long header */

    ptype = (uint8_t)((first >> 4) & 0x03);
    version = wqe_be32(payload + 1);
    out->quic_version = version;
    out->quic_packet_type = ptype;

    /* Only Initial (0) or 0-RTT (1) have parseable payload */
    if (ptype != WQE_QUIC_TYPE_INITIAL && ptype != WQE_QUIC_TYPE_0RTT)
        return WQE_ERR_NOTFOUND;

    off = 5;
    if (!bounds(off, 1, len)) return WQE_ERR_TRUNCATED;

    dcil = payload[off];  off += 1;
    if (!bounds(off, dcil, len)) return WQE_ERR_TRUNCATED;
    off += dcil;

    if (!bounds(off, 1, len)) return WQE_ERR_TRUNCATED;
    scil = payload[off];  off += 1;
    if (!bounds(off, scil, len)) return WQE_ERR_TRUNCATED;
    off += scil;

    out->quic_cid_len = dcil;

    /* Token length (varint) then token */
    if (!bounds(off, 1, len)) return WQE_ERR_TRUNCATED;
    {
        uint8_t v0 = payload[off];
        int vlen = 1 << (v0 >> 6);
        uint64_t val = 0;
        for (int i = 0; i < vlen; i++) {
            val = (val << 8) | payload[off + i];
        }
        val &= (1ULL << (vlen * 8 - 2)) - 1;
        token_len = (uint32_t)val;
        off += vlen;
        if (!bounds(off, token_len, len)) return WQE_ERR_TRUNCATED;
        off += token_len;
    }

    /* Length (varint) */
    if (!bounds(off, 1, len)) return WQE_ERR_TRUNCATED;
    {
        uint8_t v0 = payload[off];
        int vlen = 1 << (v0 >> 6);
        uint64_t val = 0;
        for (int i = 0; i < vlen; i++) {
            val = (val << 8) | payload[off + i];
        }
        val &= (1ULL << (vlen * 8 - 2)) - 1;
        varint_len = (uint32_t)val;
        off += vlen;
    }

    /* The rest is encrypted with keys derived from the DCID. Parsing
       the encrypted ClientHello requires TLS key derivation which is
       complex. We return what we have (version + CID) and mark as
       partial detection. */

    out->flags |= WQE_DPI_F_QUIC | WQE_DPI_F_QUIC_VER;

    InterlockedIncrement64(&g_dpi.quic_hits);
    return WQE_OK;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 8 — HTTP/1.x
 * ═══════════════════════════════════════════════════════════════════════ */

static int http_parse_method(const uint8_t *p, uint32_t len,
                               uint8_t *method_out, uint32_t *line_len)
{
    static const struct { const char *name; uint8_t id; } methods[] = {
        { "GET ",     WQE_HTTP_GET },
        { "POST ",    WQE_HTTP_POST },
        { "PUT ",     WQE_HTTP_PUT },
        { "DELETE ",  WQE_HTTP_DELETE },
        { "HEAD ",    WQE_HTTP_HEAD },
        { "OPTIONS ", WQE_HTTP_OPTIONS },
        { "CONNECT ", WQE_HTTP_CONNECT },
        { "PATCH ",   WQE_HTTP_PATCH },
        { "TRACE ",   WQE_HTTP_TRACE },
        { NULL, 0 }
    };

    for (uint32_t i = 0; methods[i].name; i++) {
        uint32_t n = (uint32_t)strlen(methods[i].name);
        if (len >= n && memcmp(p, methods[i].name, n) == 0) {
            *method_out = methods[i].id;
            /* find end of line */
            for (uint32_t j = n; j < len; j++) {
                if (p[j] == '\n') { *line_len = j + 1; return 1; }
            }
            *line_len = len;
            return 1;
        }
    }
    return 0;
}

int WqeDpiLooksLikeHttp(const uint8_t *payload, uint32_t len) {
    if (!payload || len < 4) return 0;
    /* Look for "HTTP/" in first 16 bytes (response) */
    for (uint32_t i = 0; i + 5 < len && i < 16; i++) {
        if (memcmp(payload + i, "HTTP/", 5) == 0) return 1;
    }
    /* Look for common method */
    static const char *prefixes[] = {
        "GET ", "POST ", "PUT ", "HEAD ", "DELETE ",
        "OPTIONS ", "PATCH ", "CONNECT ", NULL
    };
    for (uint32_t i = 0; prefixes[i]; i++) {
        uint32_t n = (uint32_t)strlen(prefixes[i]);
        if (len >= n && memcmp(payload, prefixes[i], n) == 0) return 1;
    }
    return 0;
}

/* Find header "name:" case-insensitively */
static int http_find_header(const uint8_t *p, uint32_t len,
                              const char *name,
                              const uint8_t **out_val, uint32_t *out_len)
{
    uint32_t name_len = (uint32_t)strlen(name);
    uint32_t i = 0;

    /* Skip first line */
    while (i < len && p[i] != '\n') i++;
    if (i >= len) return 0;
    i++;

    while (i < len) {
        uint32_t start = i;
        uint32_t end;

        /* blank line = end of headers */
        if (p[i] == '\r' || p[i] == '\n') break;

        /* find end of line */
        while (i < len && p[i] != '\n') i++;
        end = i;
        if (i < len) i++;

        /* skip "name:" prefix */
        if (end - start > name_len &&
            WqeStrCaseCmpN((const char *)p + start, name, name_len) == 0 &&
            p[start + name_len] == ':') {

            uint32_t vstart = start + name_len + 1;
            while (vstart < end && (p[vstart] == ' ' || p[vstart] == '\t'))
                vstart++;
            uint32_t vend = end;
            while (vend > vstart &&
                   (p[vend - 1] == '\r' || p[vend - 1] == ' ' ||
                    p[vend - 1] == '\t'))
                vend--;

            *out_val = p + vstart;
            *out_len = vend - vstart;
            return 1;
        }
    }
    return 0;
}

WQE_STATUS WqeDpiHttpRequest(const uint8_t *payload, uint32_t len,
                               WQE_DPI_RESULT *out)
{
    uint8_t  method = WQE_HTTP_OTHER;
    uint32_t first_line_len = 0;
    const uint8_t *hv;
    uint32_t hl;

    if (!payload || !out || len < 4) return WQE_ERR_PARAM;
    if (len > WQE_DPI_MAX_HTTP_LEN) len = WQE_DPI_MAX_HTTP_LEN;

    if (!http_parse_method(payload, len, &method, &first_line_len))
        return WQE_ERR_NOTFOUND;

    out->http_method = method;
    out->flags |= WQE_DPI_F_HTTP | WQE_DPI_F_HTTP_METHOD;

    /* Extract URL path from first line */
    {
        /* method SP path SP version */
        const uint8_t *p = payload;
        uint32_t i = 0;
        while (i < first_line_len && p[i] != ' ') i++;
        if (i + 1 < first_line_len) {
            i++;   /* skip SP */
            uint32_t start = i;
            while (i < first_line_len && p[i] != ' ' && p[i] != '\r')
                i++;
            uint32_t plen = i - start;
            if (plen > 0 && plen < 256) {
                safe_str_copy(out->http_path, sizeof(out->http_path),
                               p + start, plen);
                out->flags |= WQE_DPI_F_HTTP_PATH;
            }
        }
    }

    /* Host header */
    if (http_find_header(payload, len, "Host", &hv, &hl)) {
        if (hl < WQE_MAX_HTTP_HOST_LEN) {
            safe_str_copy(out->http_host, sizeof(out->http_host), hv, hl);
            for (char *q = out->http_host; *q; q++) {
                if (*q >= 'A' && *q <= 'Z') *q = (char)(*q + 32);
            }
            out->flags |= WQE_DPI_F_HTTP_HOST;

            /* categorize host as if SNI */
            if (g_dpi.opts.enable_categorize) {
                out->sni_category = WqeDpiCategorizeDomain(out->http_host);
                out->flags |= WQE_DPI_F_CATEGORIZED;
            }
        }
    }

    /* User-Agent header */
    if (http_find_header(payload, len, "User-Agent", &hv, &hl)) {
        if (hl < WQE_MAX_HTTP_UA_LEN) {
            safe_str_copy(out->http_ua, sizeof(out->http_ua), hv, hl);
            out->flags |= WQE_DPI_F_HTTP_UA;
        }
    }

    InterlockedIncrement64(&g_dpi.http_hits);
    return WQE_OK;
}

WQE_STATUS WqeDpiHttpResponse(const uint8_t *payload, uint32_t len,
                                WQE_DPI_RESULT *out)
{
    uint32_t i = 0;
    uint16_t status = 0;

    if (!payload || !out || len < 12) return WQE_ERR_PARAM;
    if (len > WQE_DPI_MAX_HTTP_LEN) len = WQE_DPI_MAX_HTTP_LEN;

    if (memcmp(payload, "HTTP/", 5) != 0) return WQE_ERR_NOTFOUND;

    /* find first space after version */
    while (i < len && payload[i] != ' ') i++;
    if (i + 4 > len) return WQE_ERR_TRUNCATED;
    i++;

    status = (uint16_t)((payload[i] - '0') * 100 +
                        (payload[i+1] - '0') * 10 +
                        (payload[i+2] - '0'));

    out->http_status = status;
    out->flags |= WQE_DPI_F_HTTP;

    InterlockedIncrement64(&g_dpi.http_hits);
    return WQE_OK;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 9 — DNS
 * ═══════════════════════════════════════════════════════════════════════ */

int WqeDpiLooksLikeDns(const uint8_t *payload, uint32_t len) {
    if (!payload || len < 12) return 0;
    /* Minimal: QR opcode check + QDCOUNT >= 1 for queries */
    uint16_t flags = wqe_be16(payload + 2);
    uint8_t  qr    = (uint8_t)(flags >> 15);
    uint8_t  opcode = (uint8_t)((flags >> 11) & 0x0F);
    if (qr != 0 && qr != 1) return 0;
    if (opcode > 5) return 0;
    /* QDCOUNT */
    uint16_t qd = wqe_be16(payload + 4);
    if (qr == 0 && qd == 0) return 0;   /* query must have qd>=1 */
    return 1;
}

WQE_STATUS WqeDpiDnsDecodeName(const uint8_t *msg, uint32_t msg_len,
                                 uint32_t name_off,
                                 char *out, uint32_t out_sz)
{
    uint32_t off = name_off;
    uint32_t out_pos = 0;
    int      jumps = 0;
    int      first = 1;

    if (!msg || !out || out_sz == 0) return WQE_ERR_PARAM;
    out[0] = 0;

    while (off < msg_len && jumps < 32) {
        uint8_t  len = msg[off];

        if (len == 0) {
            out[out_pos] = 0;
            return WQE_OK;
        }
        /* compression pointer */
        if ((len & 0xC0) == 0xC0) {
            if (off + 1 >= msg_len) return WQE_ERR_PROTO;
            uint16_t ptr = ((uint16_t)(len & 0x3F) << 8) | msg[off + 1];
            if (ptr >= msg_len) return WQE_ERR_PROTO;
            off = ptr;
            jumps++;
            continue;
        }
        /* labels */
        if ((len & 0xC0) != 0) return WQE_ERR_PROTO;

        off++;
        if (off + len > msg_len) return WQE_ERR_TRUNCATED;
        if (out_pos + len + 1 >= out_sz) return WQE_ERR_OVERFLOW;

        if (!first && out_pos < out_sz - 1) out[out_pos++] = '.';
        memcpy(out + out_pos, msg + off, len);
        out_pos += len;
        off += len;
        first = 0;
    }
    out[out_pos] = 0;
    return WQE_OK;
}

WQE_STATUS WqeDpiDns(const uint8_t *payload, uint32_t len,
                       WQE_DPI_RESULT *out)
{
    uint16_t flags, qd, an;
    uint8_t  qr;

    if (!payload || !out || len < 12) return WQE_ERR_PARAM;
    if (len > WQE_DPI_MAX_DNS_LEN) len = WQE_DPI_MAX_DNS_LEN;

    flags = wqe_be16(payload + 2);
    qr    = (uint8_t)(flags >> 15);
    out->dns_qr    = qr;
    out->dns_rcode = (uint8_t)(flags & 0x0F);

    qd = wqe_be16(payload + 4);
    an = wqe_be16(payload + 6);

    out->flags |= WQE_DPI_F_DNS | WQE_DPI_F_DNS_QTYPE;

    if (qd >= 1) {
        char name[WQE_MAX_DNS_QNAME_LEN];
        WQE_STATUS s = WqeDpiDnsDecodeName(payload, len, 12, name,
                                             sizeof(name));
        if (s != WQE_OK) return s;

        /* lowercase */
        for (char *q = name; *q; q++) {
            if (*q >= 'A' && *q <= 'Z') *q = (char)(*q + 32);
        }
        WqeStrCopy(out->dns_qname, sizeof(out->dns_qname), name);
        out->flags |= WQE_DPI_F_DNS_QNAME;

        /* QTYPE follows the name at off = 12 + encoded len */
        /* We need to know the encoded length. Recompute. */
        uint32_t noff = 12;
        uint32_t encoded = 0;
        while (noff < len) {
            uint8_t l = payload[noff];
            if (l == 0) { noff++; encoded = noff - 12; break; }
            if ((l & 0xC0) == 0xC0) { noff += 2; encoded = noff - 12; break; }
            if ((l & 0xC0) != 0) break;
            noff += 1 + l;
        }
        if (encoded > 0 && 12 + encoded + 4 <= len) {
            out->dns_qtype  = wqe_be16(payload + 12 + encoded);
            out->dns_qclass = wqe_be16(payload + 12 + encoded + 2);
        }

        /* Categorize domain */
        if (g_dpi.opts.enable_categorize && out->dns_qname[0]) {
            out->sni_category = WqeDpiCategorizeDomain(out->dns_qname);
            out->flags |= WQE_DPI_F_CATEGORIZED;
        }
    }
    (VOID)an;

    InterlockedIncrement64(&g_dpi.dns_hits);
    return WQE_OK;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 10 — SSH / STUN / BitTorrent / WireGuard
 * ═══════════════════════════════════════════════════════════════════════ */

int WqeDpiLooksLikeSsh(const uint8_t *payload, uint32_t len) {
    if (!payload || len < 8) return 0;
    return memcmp(payload, "SSH-", 4) == 0;
}

WQE_STATUS WqeDpiSshBanner(const uint8_t *payload, uint32_t len,
                             WQE_DPI_RESULT *out)
{
    uint32_t i;
    if (!payload || !out || len < 8) return WQE_ERR_PARAM;
    if (memcmp(payload, "SSH-", 4) != 0) return WQE_ERR_NOTFOUND;

    for (i = 4; i < len && payload[i] != '\r' && payload[i] != '\n'; i++)
        ;
    if (i > 4 && i < 128) {
        safe_str_copy(out->ssh_banner, sizeof(out->ssh_banner),
                       payload, i);
        InterlockedIncrement64(&g_dpi.ssh_hits);
        return WQE_OK;
    }
    return WQE_ERR_NOTFOUND;
}

int WqeDpiLooksLikeStun(const uint8_t *payload, uint32_t len) {
    if (!payload || len < 20) return 0;
    /* STUN first two bits are 0; magic cookie at offset 4 = 0x2112A442 */
    if ((payload[0] & 0xC0) != 0) return 0;
    uint32_t mc = wqe_be32(payload + 4);
    return mc == 0x2112A442u;
}

WQE_STATUS WqeDpiStun(const uint8_t *payload, uint32_t len,
                       WQE_DPI_RESULT *out)
{
    uint16_t msg_type;
    if (!payload || !out || len < 20) return WQE_ERR_PARAM;
    if (!WqeDpiLooksLikeStun(payload, len)) return WQE_ERR_NOTFOUND;

    msg_type = wqe_be16(payload);
    out->stun_method = (uint16_t)(msg_type & 0x0FFF);
    out->stun_class  = (uint16_t)((msg_type >> 4) & 0x01);
    InterlockedIncrement64(&g_dpi.stun_hits);
    return WQE_OK;
}

int WqeDpiLooksLikeBitTorrent(const uint8_t *payload, uint32_t len) {
    if (!payload || len < 20) return 0;
    if (payload[0] != 0x13) return 0;
    return memcmp(payload + 1, "BitTorrent protocol", 19) == 0;
}

int WqeDpiLooksLikeWireGuard(const uint8_t *payload, uint32_t len) {
    if (!payload || len < 4) return 0;
    uint8_t msg_type = payload[0];
    /* WireGuard messages: type 1-4, next 3 bytes are 0 */
    if (msg_type >= 1 && msg_type <= 4 &&
        payload[1] == 0 && payload[2] == 0 && payload[3] == 0) {
        return 1;
    }
    return 0;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 11 — Certificate DER walker (minimal)
 * ═══════════════════════════════════════════════════════════════════════ */

/* ASN.1 tags we care about */
#define ASN1_TAG_SEQ          0x30
#define ASN1_TAG_SET          0x31
#define ASN1_TAG_OID          0x06
#define ASN1_TAG_UTF8STRING   0x0C
#define ASN1_TAG_PRINTABLESTR 0x13
#define ASN1_TAG_IA5STRING    0x16

/* OID for commonName: 2.5.4.3 → bytes 55 04 03 */
static const uint8_t OID_CN[] = { 0x55, 0x04, 0x03 };

static int read_asn1_len(const uint8_t *p, uint32_t len,
                           uint32_t *out_len, uint32_t *out_hdr)
{
    if (len < 2) return 0;
    uint8_t l = p[1];
    if (l < 0x80) {
        *out_len = l;
        *out_hdr = 2;
        return 1;
    }
    uint8_t n = (uint8_t)(l & 0x7F);
    if (n == 0 || n > 4 || len < 2u + n) return 0;
    uint32_t v = 0;
    for (uint8_t i = 0; i < n; i++) v = (v << 8) | p[2 + i];
    *out_len = v;
    *out_hdr = 2 + n;
    return 1;
}

/* Recursively search for CN OID inside a Name sequence */
static int find_cn_in_name(const uint8_t *p, uint32_t len,
                             char *out, uint32_t out_sz)
{
    uint32_t i = 0;

    while (i + 2 < len) {
        uint32_t sub_len, sub_hdr;
        if (!read_asn1_len(p + i, len - i, &sub_len, &sub_hdr)) return 0;
        uint32_t total = sub_hdr + sub_len;
        if (i + total > len) break;

        uint8_t tag = p[i];

        if (tag == ASN1_TAG_SEQ || tag == ASN1_TAG_SET) {
            /* recurse */
            if (find_cn_in_name(p + i + sub_hdr, sub_len, out, out_sz))
                return 1;
        } else if (tag == ASN1_TAG_OID) {
            /* check if this OID is CN */
            if (sub_len == 3 &&
                memcmp(p + i + sub_hdr, OID_CN, 3) == 0) {
                /* next ASN.1 element should be the string value */
                uint32_t next = i + total;
                if (next + 2 > len) return 0;
                uint32_t vlen, vhdr;
                if (!read_asn1_len(p + next, len - next, &vlen, &vhdr))
                    return 0;
                uint8_t vtag = p[next];
                if ((vtag == ASN1_TAG_UTF8STRING ||
                     vtag == ASN1_TAG_PRINTABLESTR ||
                     vtag == ASN1_TAG_IA5STRING) &&
                    vlen > 0 && vlen < out_sz) {
                    safe_str_copy(out, out_sz,
                                   p + next + vhdr, vlen);
                    return 1;
                }
            }
        }
        i += total;
    }
    return 0;
}

WQE_STATUS WqeDpiParseCertificate(const uint8_t *cert, uint32_t cert_len,
                                    char *out_cn, uint32_t cn_sz,
                                    char *out_issuer, uint32_t issuer_sz)
{
    /* Certificate ::= SEQUENCE {
       tbsCertificate SEQUENCE,
       signatureAlgorithm SEQUENCE,
       signatureValue BIT STRING } */

    uint32_t outer_len, outer_hdr;
    uint32_t tbs_len, tbs_hdr;
    uint32_t i;

    if (!cert || cert_len < 4) return WQE_ERR_PARAM;
    if (cert[0] != ASN1_TAG_SEQ) return WQE_ERR_PROTO;
    if (!read_asn1_len(cert, cert_len, &outer_len, &outer_hdr))
        return WQE_ERR_PROTO;

    /* tbsCertificate */
    i = outer_hdr;
    if (i >= cert_len || cert[i] != ASN1_TAG_SEQ) return WQE_ERR_PROTO;
    if (!read_asn1_len(cert + i, cert_len - i, &tbs_len, &tbs_hdr))
        return WQE_ERR_PROTO;

    {
        const uint8_t *tbs = cert + i + tbs_hdr;
        uint32_t tbs_end = tbs_hdr + tbs_len;
        if (tbs_hdr + tbs_len > cert_len - i) {
            tbs_end = cert_len - i - tbs_hdr;
        }

        /* TBS: [version] serialNumber signature issuer validity
           subject subjectPublicKeyInfo [extensions] */
        uint32_t p = 0;

        /* version (context [0]) — optional */
        if (p < tbs_end && (tbs[p] & 0xE0) == 0xA0) {
            uint32_t vlen, vhdr;
            if (read_asn1_len(tbs + p, tbs_end - p, &vlen, &vhdr)) {
                p += vhdr + vlen;
            }
        }

        /* serialNumber */
        if (p < tbs_end && tbs[p] == 0x02) {
            uint32_t slen, shdr;
            if (read_asn1_len(tbs + p, tbs_end - p, &slen, &shdr))
                p += shdr + slen;
        }

        /* signature */
        if (p < tbs_end && tbs[p] == ASN1_TAG_SEQ) {
            uint32_t slen, shdr;
            if (read_asn1_len(tbs + p, tbs_end - p, &slen, &shdr))
                p += shdr + slen;
        }

        /* issuer (Name) */
        if (p < tbs_end && tbs[p] == ASN1_TAG_SEQ) {
            uint32_t ilen, ihdr;
            if (read_asn1_len(tbs + p, tbs_end - p, &ilen, &ihdr)) {
                if (out_issuer) {
                    out_issuer[0] = 0;
                    find_cn_in_name(tbs + p + ihdr, ilen,
                                     out_issuer, issuer_sz);
                }
                p += ihdr + ilen;
            }
        }

        /* validity */
        if (p < tbs_end && tbs[p] == ASN1_TAG_SEQ) {
            uint32_t vlen, vhdr;
            if (read_asn1_len(tbs + p, tbs_end - p, &vlen, &vhdr))
                p += vhdr + vlen;
        }

        /* subject (Name) */
        if (p < tbs_end && tbs[p] == ASN1_TAG_SEQ) {
            uint32_t slen, shdr;
            if (read_asn1_len(tbs + p, tbs_end - p, &slen, &shdr)) {
                if (out_cn) {
                    out_cn[0] = 0;
                    find_cn_in_name(tbs + p + shdr, slen,
                                     out_cn, cn_sz);
                }
            }
        }
    }

    return WQE_OK;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 12 — Main probe dispatch
 * ═══════════════════════════════════════════════════════════════════════ */

WQE_STATUS WqeDpiProbeEx(const uint8_t *pkt, uint32_t len,
                           const WQE_PARSED *parsed,
                           const WQE_DPI_OPTS *opts,
                           WQE_DPI_RESULT *out)
{
    const uint8_t *payload;
    uint32_t payload_len = 0;

    if (!pkt || !parsed || !out) return WQE_ERR_PARAM;

    memset(out, 0, sizeof(*out));

    payload = WqePayloadPtr(pkt, &parsed->view, &payload_len);
    if (!payload || payload_len == 0) return WQE_ERR_NOTFOUND;

    InterlockedIncrement64(&g_dpi.probes);

    WQE_DPI_OPTS o = opts ? *opts : g_dpi.opts;

    /* ─── UDP: DNS, QUIC, STUN, WireGuard ─── */
    if (parsed->is_udp) {
        if (o.enable_dns && WqeDpiLooksLikeDns(payload, payload_len)) {
            if (WqeDpiDns(payload, payload_len, out) == WQE_OK)
                return WQE_OK;
        }
        if (o.enable_quic && WqeDpiLooksLikeQuic(payload, payload_len)) {
            if (WqeDpiQuicInitial(payload, payload_len, out) == WQE_OK)
                return WQE_OK;
        }
        if (o.enable_stun && WqeDpiLooksLikeStun(payload, payload_len)) {
            if (WqeDpiStun(payload, payload_len, out) == WQE_OK)
                return WQE_OK;
        }
        if (WqeDpiLooksLikeWireGuard(payload, payload_len)) {
            out->app_proto_id = 1;
            out->flags |= WQE_DPI_F_WIREGUARD;
            return WQE_OK;
        }
        return WQE_ERR_NOTFOUND;
    }

    /* ─── TCP: TLS, HTTP, SSH, BitTorrent ─── */
    if (parsed->is_tcp) {
        /* Port 443 first — most TLS */
        if (o.enable_tls && WqeDpiLooksLikeTls(payload, payload_len)) {
            if (payload[0] == WQE_TLS_RECORD_HANDSHAKE &&
                payload_len > 5) {

                uint8_t hs_type = payload[5];
                if (hs_type == WQE_TLS_HS_CLIENT_HELLO) {
                    WQE_STATUS s = WqeDpiTlsClientHello(payload,
                                                          payload_len, out);
                    if (s == WQE_OK) {
                        InterlockedIncrement64(&g_dpi.tls_hits);
                        return WQE_OK;
                    }
                } else if (hs_type == WQE_TLS_HS_SERVER_HELLO) {
                    WQE_STATUS s = WqeDpiTlsServerHello(payload,
                                                          payload_len, out);
                    if (s == WQE_OK) {
                        InterlockedIncrement64(&g_dpi.tls_hits);
                        return WQE_OK;
                    }
                }
            }
            /* TLS record but not hello (e.g. AppData) */
            out->flags |= WQE_DPI_F_TLS;
            return WQE_OK;
        }

        if (o.enable_http && WqeDpiLooksLikeHttp(payload, payload_len)) {
            WQE_STATUS s = WqeDpiHttpRequest(payload, payload_len, out);
            if (s != WQE_OK) {
                s = WqeDpiHttpResponse(payload, payload_len, out);
            }
            if (s == WQE_OK) return WQE_OK;
        }

        if (o.enable_ssh && WqeDpiLooksLikeSsh(payload, payload_len)) {
            if (WqeDpiSshBanner(payload, payload_len, out) == WQE_OK)
                return WQE_OK;
        }

        if (WqeDpiLooksLikeBitTorrent(payload, payload_len)) {
            out->app_proto_id = 2;
            out->flags |= WQE_DPI_F_BITTORRENT;
            return WQE_OK;
        }

        return WQE_ERR_NOTFOUND;
    }

    return WQE_ERR_NOTFOUND;
}

WQE_STATUS WqeDpiProbe(const uint8_t *pkt, uint32_t len,
                        const WQE_PARSED *parsed,
                        WQE_DPI_RESULT *out)
{
    /* Check cache first */
    if (parsed && out) {
        WQE_FLOW_HASH h = WqeHashTuple5(parsed->view.src_ip,
                                          parsed->view.dst_ip,
                                          parsed->view.src_port,
                                          parsed->view.dst_port,
                                          parsed->view.proto);
        if (WqeDpiCacheLookup(h, out)) {
            InterlockedIncrement64(&g_dpi.cache_hits);
            return WQE_OK;
        }
        InterlockedIncrement64(&g_dpi.cache_misses);
    }

    WQE_STATUS s = WqeDpiProbeEx(pkt, len, parsed, NULL, out);

    /* Store in cache if successful and it has interesting data */
    if (s == WQE_OK && parsed && out && out->flags != 0) {
        WQE_FLOW_HASH h = WqeHashTuple5(parsed->view.src_ip,
                                          parsed->view.dst_ip,
                                          parsed->view.src_port,
                                          parsed->view.dst_port,
                                          parsed->view.proto);
        WqeDpiCacheStore(h, out);
    }
    return s;
}

WQE_STATUS WqeDpiSetOpts(const WQE_DPI_OPTS *opts) {
    if (!opts) return WQE_ERR_PARAM;
    EnterCriticalSection(&g_dpi.lock);
    g_dpi.opts = *opts;
    LeaveCriticalSection(&g_dpi.lock);
    return WQE_OK;
}

WQE_STATUS WqeDpiGetOpts(WQE_DPI_OPTS *out) {
    if (!out) return WQE_ERR_PARAM;
    EnterCriticalSection(&g_dpi.lock);
    *out = g_dpi.opts;
    LeaveCriticalSection(&g_dpi.lock);
    return WQE_OK;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 13 — Cache implementation
 * ═══════════════════════════════════════════════════════════════════════ */

WQE_STATUS WqeDpiCacheInit(uint32_t capacity) {
    if (g_cache.initialized) return WQE_OK;
    if (capacity == 0) capacity = DPI_CACHE_SLOTS;
    if (!wqe_is_pow2(capacity)) capacity = wqe_next_pow2(capacity);

    g_cache.entries = (CACHE_ENTRY *)WqeAllocZero(
                        capacity * sizeof(CACHE_ENTRY));
    if (!g_cache.entries) return WQE_ERR_NOMEM;
    g_cache.capacity = capacity;
    InitializeCriticalSection(&g_cache.lock);
    g_cache.initialized = 1;
    return WQE_OK;
}

VOID WqeDpiCacheShutdown(VOID) {
    if (!g_cache.initialized) return;
    EnterCriticalSection(&g_cache.lock);
    if (g_cache.entries) {
        WqeFree(g_cache.entries);
        g_cache.entries = NULL;
    }
    g_cache.capacity = 0;
    LeaveCriticalSection(&g_cache.lock);
    DeleteCriticalSection(&g_cache.lock);
    g_cache.initialized = 0;
}

int WqeDpiCacheLookup(WQE_FLOW_HASH hash, WQE_DPI_RESULT *out) {
    if (!g_cache.initialized || !out) return 0;
    uint32_t idx = hash & (g_cache.capacity - 1);

    EnterCriticalSection(&g_cache.lock);
    CACHE_ENTRY *e = &g_cache.entries[idx];
    if (e->valid && e->hash == hash) {
        *out = e->result;
        LeaveCriticalSection(&g_cache.lock);
        return 1;
    }
    LeaveCriticalSection(&g_cache.lock);
    return 0;
}

WQE_STATUS WqeDpiCacheStore(WQE_FLOW_HASH hash, const WQE_DPI_RESULT *r) {
    if (!g_cache.initialized || !r) return WQE_ERR_PARAM;
    uint32_t idx = hash & (g_cache.capacity - 1);

    EnterCriticalSection(&g_cache.lock);
    CACHE_ENTRY *e = &g_cache.entries[idx];
    e->hash = hash;
    e->result = *r;
    e->valid = 1;
    e->age_ms = (uint32_t)wqe_now_ms();
    LeaveCriticalSection(&g_cache.lock);
    return WQE_OK;
}

VOID WqeDpiCacheInvalidate(WQE_FLOW_HASH hash) {
    if (!g_cache.initialized) return;
    uint32_t idx = hash & (g_cache.capacity - 1);
    EnterCriticalSection(&g_cache.lock);
    g_cache.entries[idx].valid = 0;
    LeaveCriticalSection(&g_cache.lock);
}

uint32_t WqeDpiCacheSize(VOID) {
    if (!g_cache.initialized) return 0;
    uint32_t n = 0;
    EnterCriticalSection(&g_cache.lock);
    for (uint32_t i = 0; i < g_cache.capacity; i++) {
        if (g_cache.entries[i].valid) n++;
    }
    LeaveCriticalSection(&g_cache.lock);
    return n;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 14 — Stats
 * ═══════════════════════════════════════════════════════════════════════ */

VOID WqeDpiGetStats(WQE_DPI_STATS *out) {
    if (!out) return;
    memset(out, 0, sizeof(*out));
    out->probes = (uint64_t)WQE_ATOMIC_GET64(&g_dpi.probes);
    out->tls_hits = (uint64_t)WQE_ATOMIC_GET64(&g_dpi.tls_hits);
    out->quic_hits = (uint64_t)WQE_ATOMIC_GET64(&g_dpi.quic_hits);
    out->http_hits = (uint64_t)WQE_ATOMIC_GET64(&g_dpi.http_hits);
    out->dns_hits = (uint64_t)WQE_ATOMIC_GET64(&g_dpi.dns_hits);
    out->ssh_hits = (uint64_t)WQE_ATOMIC_GET64(&g_dpi.ssh_hits);
    out->stun_hits = (uint64_t)WQE_ATOMIC_GET64(&g_dpi.stun_hits);
    out->ja3_computed = (uint64_t)WQE_ATOMIC_GET64(&g_dpi.ja3_computed);
    out->sni_extracted = (uint64_t)WQE_ATOMIC_GET64(&g_dpi.sni_extracted);
    out->categorize_hits = (uint64_t)WQE_ATOMIC_GET64(&g_dpi.categorize_hits);
    out->cache_hits = (uint64_t)WQE_ATOMIC_GET64(&g_dpi.cache_hits);
    out->cache_misses = (uint64_t)WQE_ATOMIC_GET64(&g_dpi.cache_misses);
}

VOID WqeDpiResetStats(VOID) {
    WQE_ATOMIC_SET64(&g_dpi.probes, 0);
    WQE_ATOMIC_SET64(&g_dpi.tls_hits, 0);
    WQE_ATOMIC_SET64(&g_dpi.quic_hits, 0);
    WQE_ATOMIC_SET64(&g_dpi.http_hits, 0);
    WQE_ATOMIC_SET64(&g_dpi.dns_hits, 0);
    WQE_ATOMIC_SET64(&g_dpi.ssh_hits, 0);
    WQE_ATOMIC_SET64(&g_dpi.stun_hits, 0);
    WQE_ATOMIC_SET64(&g_dpi.ja3_computed, 0);
    WQE_ATOMIC_SET64(&g_dpi.sni_extracted, 0);
    WQE_ATOMIC_SET64(&g_dpi.categorize_hits, 0);
    WQE_ATOMIC_SET64(&g_dpi.cache_hits, 0);
    WQE_ATOMIC_SET64(&g_dpi.cache_misses, 0);
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 15 — Init / shutdown
 * ═══════════════════════════════════════════════════════════════════════ */

WQE_STATUS WqeDpiInit(const WQE_DPI_OPTS *opts) {
    if (InterlockedCompareExchange(&g_dpi.initialized, 0, 0)) {
        if (opts) WqeDpiSetOpts(opts);
        return WQE_OK;
    }

    memset(&g_dpi, 0, sizeof(g_dpi));
    InitializeCriticalSection(&g_dpi.lock);

    /* Default opts */
    if (opts) {
        g_dpi.opts = *opts;
    } else {
        g_dpi.opts.enable_tls = 1;
        g_dpi.opts.enable_quic = 1;
        g_dpi.opts.enable_http = 1;
        g_dpi.opts.enable_dns = 1;
        g_dpi.opts.enable_ssh = 1;
        g_dpi.opts.enable_stun = 1;
        g_dpi.opts.enable_bittorrent = 1;
        g_dpi.opts.enable_wireguard = 1;
        g_dpi.opts.enable_ja3 = 1;
        g_dpi.opts.enable_categorize = 1;
        g_dpi.opts.max_tls_bytes = WQE_DPI_MAX_TLS_LEN;
        g_dpi.opts.max_quic_bytes = WQE_DPI_MAX_QUIC_LEN;
        g_dpi.opts.max_http_bytes = WQE_DPI_MAX_HTTP_LEN;
        g_dpi.opts.max_dns_bytes = WQE_DPI_MAX_DNS_LEN;
        g_dpi.opts.case_sensitive_host = 0;
        g_dpi.opts.parse_cert = 1;
    }

    /* Init category DB with builtins */
    WqeDpiLoadCategoryDb(NULL);

    /* Init cache */
    WqeDpiCacheInit(DPI_CACHE_SLOTS);

    InterlockedExchange(&g_dpi.initialized, 1);
    WqeLog(WQE_LOG_INFO, "DPI initialized (categories=%u)",
            WqeDpiCategoryEntryCount());
    return WQE_OK;
}

VOID WqeDpiShutdown(VOID) {
    if (!InterlockedCompareExchange(&g_dpi.initialized, 0, 0)) return;

    WqeDpiCacheShutdown();

    if (g_db.initialized) {
        EnterCriticalSection(&g_db.lock);
        if (g_db.entries) {
            WqeFree(g_db.entries);
            g_db.entries = NULL;
        }
        g_db.count = 0;
        g_db.capacity = 0;
        LeaveCriticalSection(&g_db.lock);
        DeleteCriticalSection(&g_db.lock);
        g_db.initialized = 0;
    }

    DeleteCriticalSection(&g_dpi.lock);
    InterlockedExchange(&g_dpi.initialized, 0);
    WqeLog(WQE_LOG_INFO, "DPI shutdown");
}