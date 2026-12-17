/* ═══════════════════════════════════════════════════════════════════════
 *  wqe_dpi.h
 *
 *  QoS Engine — Deep Packet Inspection (DPI).
 *
 *  این فایل مسئول استخراج اطلاعات معنایی از payload بسته است:
 *
 *      - TLS ClientHello     → SNI, ALPN, cipher list, JA3
 *      - TLS ServerHello     → JA3S, cert info (partial)
 *      - QUIC Initial        → SNI, version, CID length, ALPN
 *      - HTTP/1.x            → Host header, User-Agent, method, path
 *      - DNS (UDP)           → QNAME, QTYPE, QCLASS
 *      - DNS over HTTPS      → unwrapped via TLS SNI
 *      - DNS over TLS        → unwrapped via port 853
 *      - SSH banner          → client/server version string
 *      - STUN / TURN         → for VoIP / WebRTC detection
 *      - BitTorrent handshake→ peer_id, info_hash
 *      - WireGuard handshake → init/resp type
 *      - Certificate parsing → CN, issuer, validity (der)
 *
 *  هیچ‌کدام از این توابع بسته را بازنویسی نمی‌کنند — فقط می‌خوانند.
 *
 *  Categorization:
 *      SNI/DNS domain → categorized (game / stream / update / ...)
 *      با استفاده از یک جدول قابل ویرایش (wqe_sni_db).
 *
 *  Project : Windivert Relay / QoS Engine v2
 *  ABI     : 2.0.0
 *
 *  Copyright (c) 2024-2025
 *  SPDX-License-Identifier: MIT
 * ═══════════════════════════════════════════════════════════════════════ */

#ifndef WQE_DPI_H
#define WQE_DPI_H

#include "wqe_types.h"
#include "wqe_parser.h"

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 1 — Constants
 * ═══════════════════════════════════════════════════════════════════════ */

/* TLS record content types */
#define WQE_TLS_RECORD_CCS        20
#define WQE_TLS_RECORD_ALERT      21
#define WQE_TLS_RECORD_HANDSHAKE  22
#define WQE_TLS_RECORD_APPDATA    23

/* TLS handshake types */
#define WQE_TLS_HS_HELLO_REQUEST  0
#define WQE_TLS_HS_CLIENT_HELLO   1
#define WQE_TLS_HS_SERVER_HELLO   2
#define WQE_TLS_HS_NEWSESSION     4
#define WQE_TLS_HS_CERTIFICATE    11

/* TLS versions */
#define WQE_TLS_VER_10            0x0301
#define WQE_TLS_VER_11            0x0302
#define WQE_TLS_VER_12            0x0303
#define WQE_TLS_VER_13            0x0304

/* TLS extension types */
#define WQE_TLS_EXT_SNI           0x0000
#define WQE_TLS_EXT_MAX_FRAG      0x0001
#define WQE_TLS_EXT_SUPPORTED_GRP 0x000A
#define WQE_TLS_EXT_EC_POINT      0x000B
#define WQE_TLS_EXT_SIG_ALG       0x000D
#define WQE_TLS_EXT_ALPN          0x0010
#define WQE_TLS_EXT_SCT           0x0012
#define WQE_TLS_EXT_PADDING       0x0015
#define WQE_TLS_EXT_ENCRYPT_THEN 0x0016
#define WQE_TLS_EXT_EXT_MASTER   0x0017
#define WQE_TLS_EXT_SESSION_TICK 0x0023
#define WQE_TLS_EXT_PRE_SHARED    0x0029
#define WQE_TLS_EXT_EARLY_DATA    0x002A
#define WQE_TLS_EXT_SUPPORTED_VER 0x002B
#define WQE_TLS_EXT_PSK_KEY_EXCH  0x002D
#define WQE_TLS_EXT_KEY_SHARE     0x0033
#define WQE_TLS_EXT_QUIC_TRANSPORT 0x0039

/* SNI name types */
#define WQE_TLS_SNI_HOSTNAME      0

/* QUIC versions */
#define WQE_QUIC_VER_V1           0x00000001
#define WQE_QUIC_VER_V2           0x6B3343CF
#define WQE_QUIC_VER_DRAFT_29     0xFF00001D
#define WQE_QUIC_VER_DRAFT_30     0xFF00001E

/* QUIC packet types (long header) */
#define WQE_QUIC_TYPE_INITIAL    0
#define WQE_QUIC_TYPE_0RTT       1
#define WQE_QUIC_TYPE_HANDSHAKE  2
#define WQE_QUIC_TYPE_RETRY      3

/* DNS */
#define WQE_DNS_QR_QUERY         0
#define WQE_DNS_QR_RESPONSE      1
#define WQE_DNS_MAX_NAME         253
#define WQE_DNS_MAX_LABEL        63
#define WQE_DNS_MAX_LABELS       128

/* DNS QTYPEs */
#define WQE_DNS_TYPE_A           1
#define WQE_DNS_TYPE_NS          2
#define WQE_DNS_TYPE_CNAME       5
#define WQE_DNS_TYPE_SOA         6
#define WQE_DNS_TYPE_PTR         12
#define WQE_DNS_TYPE_MX          15
#define WQE_DNS_TYPE_TXT         16
#define WQE_DNS_TYPE_AAAA        28
#define WQE_DNS_TYPE_SRV         33
#define WQE_DNS_TYPE_HTTPS       65

/* DNS QCLASS */
#define WQE_DNS_CLASS_IN         1

/* HTTP methods (indexed by enum below) */
#define WQE_HTTP_GET             0
#define WQE_HTTP_POST            1
#define WQE_HTTP_PUT             2
#define WQE_HTTP_DELETE          3
#define WQE_HTTP_HEAD            4
#define WQE_HTTP_OPTIONS         5
#define WQE_HTTP_CONNECT         6
#define WQE_HTTP_PATCH           7
#define WQE_HTTP_TRACE           8
#define WQE_HTTP_OTHER           99

/* Protocol fingerprint constants */
#define WQE_JA3_MAX_LEN          256   /* raw string before MD5 */
#define WQE_JA3_HASH_LEN         32    /* MD5 hex */
#define WQE_JA4_HASH_LEN         36

/* DPI budget — how deep to parse */
#define WQE_DPI_MAX_TLS_LEN      4096
#define WQE_DPI_MAX_QUIC_LEN     2048
#define WQE_DPI_MAX_HTTP_LEN     4096
#define WQE_DPI_MAX_DNS_LEN      512
#define WQE_DPI_MAX_CERT_LEN     4096

/* DPI flags */
#define WQE_DPI_F_SNI            (1u << 0)
#define WQE_DPI_F_ALPN           (1u << 1)
#define WQE_DPI_F_JA3            (1u << 2)
#define WQE_DPI_F_JA3S           (1u << 3)
#define WQE_DPI_F_JA4            (1u << 4)
#define WQE_DPI_F_CERT_CN        (1u << 5)
#define WQE_DPI_F_CERT_ISSUER    (1u << 6)
#define WQE_DPI_F_HTTP_HOST      (1u << 7)
#define WQE_DPI_F_HTTP_UA        (1u << 8)
#define WQE_DPI_F_HTTP_METHOD    (1u << 9)
#define WQE_DPI_F_HTTP_PATH      (1u << 10)
#define WQE_DPI_F_DNS_QNAME      (1u << 11)
#define WQE_DPI_F_DNS_QTYPE      (1u << 12)
#define WQE_DPI_F_DNS_RESP       (1u << 13)
#define WQE_DPI_F_QUIC_SNI       (1u << 14)
#define WQE_DPI_F_QUIC_VER       (1u << 15)
#define WQE_DPI_F_QUIC_ALPN      (1u << 16)
#define WQE_DPI_F_SSH_BANNER     (1u << 17)
#define WQE_DPI_F_STUN           (1u << 18)
#define WQE_DPI_F_BITTORRENT     (1u << 19)
#define WQE_DPI_F_WIREGUARD      (1u << 20)
#define WQE_DPI_F_TLS            (1u << 21)
#define WQE_DPI_F_QUIC           (1u << 22)
#define WQE_DPI_F_HTTP           (1u << 23)
#define WQE_DPI_F_DNS            (1u << 24)
#define WQE_DPI_F_CATEGORIZED    (1u << 25)

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 2 — DPI result structure
 * ═══════════════════════════════════════════════════════════════════════ */

typedef struct WQE_DPI_RESULT_S {
    /* ─── Flags / discovery ─── */
    uint32_t  flags;                    /* WQE_DPI_F_* */

    /* ─── TLS / QUIC ─── */
    char      sni[WQE_MAX_SNI_LEN];
    char      alpn[WQE_MAX_ALPN_LEN];
    uint16_t  tls_version;              /* for TLS */
    uint32_t  quic_version;             /* for QUIC */
    uint8_t   quic_packet_type;         /* Initial / 0RTT / ... */
    uint8_t   quic_cid_len;

    char      ja3_hash[WQE_JA3_HASH_LEN + 1];   /* MD5 hex + NUL */
    char      ja3s_hash[WQE_JA3_HASH_LEN + 1];
    char      ja4_hash[WQE_JA4_HASH_LEN + 1];

    char      cert_cn[WQE_MAX_CERT_CN_LEN];
    char      cert_issuer[WQE_MAX_CERT_ISSUER_LEN];

    /* ─── HTTP/1.x ─── */
    char      http_host[WQE_MAX_HTTP_HOST_LEN];
    char      http_ua[WQE_MAX_HTTP_UA_LEN];
    uint8_t   http_method;              /* WQE_HTTP_* */
    uint16_t  http_status;              /* for responses */
    char      http_path[256];

    /* ─── DNS ─── */
    char      dns_qname[WQE_MAX_DNS_QNAME_LEN];
    uint16_t  dns_qtype;
    uint16_t  dns_qclass;
    uint8_t   dns_qr;                   /* 0=query, 1=response */
    uint8_t   dns_rcode;

    /* ─── SSH / other ─── */
    char      ssh_banner[128];

    /* ─── STUN / WebRTC ─── */
    uint16_t  stun_method;
    uint16_t  stun_class;

    /* ─── Categorization ─── */
    WQE_SNI_CATEGORY sni_category;

    /* ─── Meta ─── */
    uint16_t  app_proto_id;             /* internal protocol enum */
    uint16_t  confidence_permille;      /* 0..1000 */
    uint16_t  parsed_len;               /* bytes actually inspected */
    uint8_t   is_encrypted;
    uint8_t   _pad;
} WQE_DPI_RESULT;

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 3 — DPI options
 * ═══════════════════════════════════════════════════════════════════════ */

typedef struct WQE_DPI_OPTS_S {
    int       enable_tls;
    int       enable_quic;
    int       enable_http;
    int       enable_dns;
    int       enable_ssh;
    int       enable_stun;
    int       enable_bittorrent;
    int       enable_wireguard;
    int       enable_ja3;
    int       enable_categorize;

    uint32_t  max_tls_bytes;
    uint32_t  max_quic_bytes;
    uint32_t  max_http_bytes;
    uint32_t  max_dns_bytes;

    int       case_sensitive_host;      /* HTTP Host usually lowercase */
    int       parse_cert;               /* heavy; disable if perf matters */
} WQE_DPI_OPTS;

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 4 — Main DPI entry point
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * Probe packet payload and fill `out`.
 *
 *   pkt, len : raw packet buffer
 *   parsed   : result of WqeParse() — MUST be valid
 *   out      : filled on success
 *
 * Uses default opts unless caller calls WqeDpiSetOpts first.
 *
 * Returns WQE_OK if anything was extracted (out->flags != 0).
 * Returns WQE_ERR_NOTFOUND if no recognized protocol.
 * Returns WQE_ERR_PARAM on bad arguments.
 * Returns WQE_ERR_TRUNCATED if payload cut off before SNI/header.
 */
WQE_STATUS  WqeDpiProbe(const uint8_t *pkt, uint32_t len,
                         const WQE_PARSED *parsed,
                         WQE_DPI_RESULT *out);

/*
 * Same, but with caller-provided opts (per-packet override).
 */
WQE_STATUS  WqeDpiProbeEx(const uint8_t *pkt, uint32_t len,
                           const WQE_PARSED *parsed,
                           const WQE_DPI_OPTS *opts,
                           WQE_DPI_RESULT *out);

/* Set/Get global default options */
WQE_STATUS  WqeDpiSetOpts(const WQE_DPI_OPTS *opts);
WQE_STATUS  WqeDpiGetOpts(WQE_DPI_OPTS *out);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 5 — TLS
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * Parse a TLS ClientHello. Fills SNI, ALPN, cipher list, JA3 hash.
 *
 *   payload  : start of TLS record (content_type = 0x16)
 *   len      : payload length
 *
 * Reads at most WQE_DPI_MAX_TLS_LEN bytes.
 */
WQE_STATUS  WqeDpiTlsClientHello(const uint8_t *payload, uint32_t len,
                                  WQE_DPI_RESULT *out);

/*
 * Parse a TLS ServerHello. Fills JA3S hash, negotiated cipher.
 */
WQE_STATUS  WqeDpiTlsServerHello(const uint8_t *payload, uint32_t len,
                                  WQE_DPI_RESULT *out);

/*
 * Extract SNI from a TLS ClientHello.
 * Fills out->sni and out->flags |= WQE_DPI_F_SNI.
 */
WQE_STATUS  WqeDpiTlsExtractSni(const uint8_t *payload, uint32_t len,
                                 char *out_sni, uint32_t out_sz);

/*
 * Compute JA3 MD5 hash.
 *
 *   ja3_str receives the "raw" ja3 string (e.g.
 *     "771,4865-4866-4867-49195-...,0-23-65281-...,29-23-24,0")
 *   out_hash receives the 32-char hex MD5
 *
 * `ja3_str` may be NULL if caller doesn't need the raw.
 */
WQE_STATUS  WqeDpiComputeJa3(const uint8_t *payload, uint32_t len,
                              char *ja3_str, uint32_t ja3_sz,
                              char *out_hash /* 33 bytes */);

WQE_STATUS  WqeDpiComputeJa3s(const uint8_t *payload, uint32_t len,
                               char *out_hash /* 33 bytes */);

/*
 * Return 1 if payload begins with TLS handshake record.
 */
int  WqeDpiLooksLikeTls(const uint8_t *payload, uint32_t len);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 6 — QUIC
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * Parse QUIC Initial packet. Extracts SNI, ALPN, QUIC version.
 *
 * Note: only works on Initial packets (they have plaintext header).
 * Also works on 0-RTT in some cases.
 */
WQE_STATUS  WqeDpiQuicInitial(const uint8_t *payload, uint32_t len,
                               WQE_DPI_RESULT *out);

/*
 * Fast check for QUIC long-header packet.
 */
int  WqeDpiLooksLikeQuic(const uint8_t *payload, uint32_t len);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 7 — HTTP/1.x
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * Parse HTTP/1.x request line + headers. Fills method, path, host, UA.
 *
 * Only HTTP/1.x — HTTP/2 is binary, HTTPS is encrypted.
 */
WQE_STATUS  WqeDpiHttpRequest(const uint8_t *payload, uint32_t len,
                               WQE_DPI_RESULT *out);

WQE_STATUS  WqeDpiHttpResponse(const uint8_t *payload, uint32_t len,
                                WQE_DPI_RESULT *out);

int  WqeDpiLooksLikeHttp(const uint8_t *payload, uint32_t len);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 8 — DNS
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * Parse DNS query or response. Fills qname, qtype, qr, rcode.
 */
WQE_STATUS  WqeDpiDns(const uint8_t *payload, uint32_t len,
                       WQE_DPI_RESULT *out);

/*
 * Decode a DNS name (with compression) into buf.
 *
 *   msg       : start of DNS message (for compression pointers)
 *   msg_len   : total message length
 *   name_off  : offset of first label
 *   out       : output buffer (lowercased, dot-separated)
 *   out_sz    : output size
 *
 * Returns WQE_OK, or WQE_ERR_PROTO on bad compression.
 */
WQE_STATUS  WqeDpiDnsDecodeName(const uint8_t *msg, uint32_t msg_len,
                                 uint32_t name_off,
                                 char *out, uint32_t out_sz);

int  WqeDpiLooksLikeDns(const uint8_t *payload, uint32_t len);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 9 — SSH / STUN / BitTorrent / WireGuard (small parsers)
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * Parse SSH version banner. Fills out->ssh_banner.
 */
WQE_STATUS  WqeDpiSshBanner(const uint8_t *payload, uint32_t len,
                             WQE_DPI_RESULT *out);
int  WqeDpiLooksLikeSsh(const uint8_t *payload, uint32_t len);

/*
 * Parse STUN message header. Fills method / class.
 */
WQE_STATUS  WqeDpiStun(const uint8_t *payload, uint32_t len,
                        WQE_DPI_RESULT *out);
int  WqeDpiLooksLikeStun(const uint8_t *payload, uint32_t len);

/*
 * Check for BitTorrent handshake ("\x13BitTorrent protocol...").
 */
int  WqeDpiLooksLikeBitTorrent(const uint8_t *payload, uint32_t len);

/*
 * Check for WireGuard handshake.
 */
int  WqeDpiLooksLikeWireGuard(const uint8_t *payload, uint32_t len);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 10 — SNI / domain categorization
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * Look up a domain in the category database.
 * Matches suffix-wise: "x.y.steampowered.com" matches "*.steampowered.com".
 *
 * Returns WQE_SNI_UNKNOWN if no match.
 */
WQE_SNI_CATEGORY  WqeDpiCategorizeDomain(const char *domain);

/*
 * Load / reload category database from an INI file.
 *
 *   [game]
 *   domains = *.steampowered.com,*.riotgames.com,...
 *   [stream]
 *   domains = *.twitch.tv,*.youtube.com,...
 *
 * Adds / merges into existing db. If file is NULL, resets to builtin.
 */
WQE_STATUS  WqeDpiLoadCategoryDb(const char *ini_path);
VOID        WqeDpiResetCategoryDb(void);

/*
 * Add a single domain pattern → category mapping at runtime.
 */
WQE_STATUS  WqeDpiAddCategoryEntry(const char *domain_pattern,
                                    WQE_SNI_CATEGORY cat);

/*
 * Return the number of loaded category entries.
 */
uint32_t    WqeDpiCategoryEntryCount(void);

/* Category → name string */
const char *WqeDpiCategoryName(WQE_SNI_CATEGORY cat);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 11 — JA3 / JA4 helpers
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * Convert a raw JA3 string into a 32-char MD5 hex.
 * Used internally by WqeDpiComputeJa3, exposed for tests.
 */
WQE_STATUS  WqeDpiJa3ToMd5(const char *ja3_str, uint32_t ja3_len,
                            char out_hash[33]);

/*
 * JA4 — modern variant. Only basic implementation here.
 * Returns WQE_ERR_UNSUPPORTED if not implemented for this packet.
 */
WQE_STATUS  WqeDpiComputeJa4(const uint8_t *payload, uint32_t len,
                              WQE_DPI_RESULT *out);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 12 — Certificate parsing (minimal DER walker)
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * Extract CN and Issuer CN from a DER-encoded X.509 certificate.
 *
 * cert / cert_len : raw DER bytes
 * out_cn          : common name (leaf)
 * out_issuer      : issuer CN
 *
 * Only extracts CN strings; ignores extensions, SANs.
 * Returns WQE_ERR_UNSUPPORTED on unknown structures.
 */
WQE_STATUS  WqeDpiParseCertificate(const uint8_t *cert, uint32_t cert_len,
                                    char *out_cn, uint32_t cn_sz,
                                    char *out_issuer, uint32_t issuer_sz);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 13 — Cache (memoize per-flow DPI)
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * Per-flow DPI caching. Once we've seen SNI for a flow, we don't need
 * to re-parse every packet. This cache lives in wqe_dpi.c and is
 * keyed by flow hash.
 *
 * Lookup / store:
 *   - Lookup returns 1 if a cached result exists and copies to out.
 *   - Store updates the cache for a flow.
 *
 * Caller is responsible for resetting (on flow expire).
 */
WQE_STATUS  WqeDpiCacheInit(uint32_t capacity);
VOID        WqeDpiCacheShutdown(void);

int         WqeDpiCacheLookup(WQE_FLOW_HASH hash, WQE_DPI_RESULT *out);
WQE_STATUS  WqeDpiCacheStore(WQE_FLOW_HASH hash, const WQE_DPI_RESULT *r);
VOID        WqeDpiCacheInvalidate(WQE_FLOW_HASH hash);
uint32_t    WqeDpiCacheSize(void);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 14 — Statistics
 * ═══════════════════════════════════════════════════════════════════════ */

typedef struct WQE_DPI_STATS_S {
    uint64_t  probes;
    uint64_t  tls_hits;
    uint64_t  quic_hits;
    uint64_t  http_hits;
    uint64_t  dns_hits;
    uint64_t  ssh_hits;
    uint64_t  stun_hits;
    uint64_t  ja3_computed;
    uint64_t  sni_extracted;
    uint64_t  categorize_hits;
    uint64_t  cache_hits;
    uint64_t  cache_misses;
} WQE_DPI_STATS;

VOID        WqeDpiGetStats(WQE_DPI_STATS *out);
VOID        WqeDpiResetStats(VOID);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 15 — Global init
 * ═══════════════════════════════════════════════════════════════════════ */

WQE_STATUS  WqeDpiInit(const WQE_DPI_OPTS *opts);
VOID        WqeDpiShutdown(void);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 16 — Inline helpers
 * ═══════════════════════════════════════════════════════════════════════ */

WQE_INLINE int wqe_dpi_has(const WQE_DPI_RESULT *r, uint32_t flag) {
    return (r->flags & flag) != 0;
}

WQE_INLINE int wqe_dpi_has_sni(const WQE_DPI_RESULT *r) {
    return (r->flags & WQE_DPI_F_SNI) && r->sni[0] != 0;
}

WQE_INLINE int wqe_dpi_has_ja3(const WQE_DPI_RESULT *r) {
    return (r->flags & WQE_DPI_F_JA3) && r->ja3_hash[0] != 0;
}

WQE_INLINE int wqe_dpi_has_alpn(const WQE_DPI_RESULT *r) {
    return (r->flags & WQE_DPI_F_ALPN) && r->alpn[0] != 0;
}

WQE_INLINE void wqe_dpi_reset(WQE_DPI_RESULT *r) {
    if (r) memset(r, 0, sizeof(*r));
}

/* Copy flags from src to dst, preserving dst's other fields */
WQE_INLINE void wqe_dpi_merge_flags(WQE_DPI_RESULT *dst,
                                     const WQE_DPI_RESULT *src) {
    dst->flags |= src->flags;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  End of wqe_dpi.h
 * ═══════════════════════════════════════════════════════════════════════ */

#endif /* WQE_DPI_H */