/* ═══════════════════════════════════════════════════════════════════════
 *  wqe_types.h
 *
 *  QoS Engine — Core types, enums, constants, forward declarations.
 *
 *  این فایل ستون فقرات کل پروژه است. هیچ‌جای دیگر نباید تعریف جدیدی
 *  از typeهای پایه انجام شود. هر struct، enum، constant، و helper
 *  inline که در چند فایل استفاده می‌شود، اینجا تعریف می‌شود.
 *
 *  Project : Windivert Relay / QoS Engine v2
 *  Target  : Windows x64, MSVC / MinGW
 *  ABI     : 2.0.0
 *
 *  Dependencies:
 *      - winsock2.h   (before windows.h)
 *      - windows.h
 *      - stdint.h
 *      - windivert.h
 *
 *  Copyright (c) 2024-2025
 *  SPDX-License-Identifier: MIT
 * ═══════════════════════════════════════════════════════════════════════ */

#ifndef WQE_TYPES_H
#define WQE_TYPES_H

/* ─── Compile guards ─── */
#if !defined(_WIN32) && !defined(_WIN64)
#   error "WQE: Windows only"
#endif

#ifndef _WIN64
#   warning "WQE: 64-bit build strongly recommended for correctness of LONG64 atomics"
#endif

#ifdef __cplusplus
#   error "WQE is a C library. Compile as C."
#endif

/* ─── System headers (order matters) ─── */
#ifndef WIN32_LEAN_AND_MEAN
#   define WIN32_LEAN_AND_MEAN
#endif
#ifndef _WINSOCKAPI_
#   include <winsock2.h>
#endif
#include <windows.h>
#include <stdint.h>
#include <stddef.h>
#include <stdarg.h>

/* ─── WinDivert ─── */
#include "windivert.h"

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 1 — ABI / Version
 * ═══════════════════════════════════════════════════════════════════════ */

#define WQE_VERSION_MAJOR       2
#define WQE_VERSION_MINOR       0
#define WQE_VERSION_PATCH       0
#define WQE_VERSION_BUILD       1

#define WQE_VERSION_NUMBER      ((WQE_VERSION_MAJOR << 24) | \
                                 (WQE_VERSION_MINOR << 16) | \
                                 (WQE_VERSION_PATCH <<  8) | \
                                 (WQE_VERSION_BUILD))

#define WQE_VERSION_STRING      "2.0.0.1"

/* ABI stability token: changes if any public struct layout changes */
#define WQE_ABI_TOKEN           0x20240101UL

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 2 — Compile-time helpers
 * ═══════════════════════════════════════════════════════════════════════ */

#define WQE_UNUSED(x)           ((void)(x))
#define WQE_ARRAY_COUNT(a)      (sizeof(a) / sizeof((a)[0]))
#define WQE_MIN(a,b)            (((a) < (b)) ? (a) : (b))
#define WQE_MAX(a,b)            (((a) > (b)) ? (a) : (b))

/* Static assertion — C11 _Static_assert fallback */
#if defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
#   define WQE_STATIC_ASSERT(cond, msg) _Static_assert(cond, msg)
#elif defined(__cplusplus) && __cplusplus >= 201103L
#   define WQE_STATIC_ASSERT(cond, msg) static_assert(cond, msg)
#else
#   define WQE_STATIC_ASSERT(cond, msg) \
        typedef char wqe_static_assert_##__LINE__[(cond) ? 1 : -1]
#endif

/* Byte-order aliases for readability */
#ifndef WQE_LITTLE_ENDIAN
#   if defined(_M_IX86) || defined(_M_X64) || defined(__x86_64__) || \
       defined(__i386__) || defined(_M_ARM64) || defined(__aarch64__)
#       define WQE_LITTLE_ENDIAN 1
#   else
#       define WQE_LITTLE_ENDIAN 0
#   endif
#endif

/* Force inline */
#if defined(_MSC_VER)
#   define WQE_INLINE           static __forceinline
#   define WQE_NOINLINE         __declspec(noinline)
#   define WQE_NORETURN         __declspec(noreturn)
#   define WQE_ALIGN(n)         __declspec(align(n))
#else
#   define WQE_INLINE           static inline __attribute__((always_inline))
#   define WQE_NOINLINE         __attribute__((noinline))
#   define WQE_NORETURN         __attribute__((noreturn))
#   define WQE_ALIGN(n)         __attribute__((aligned(n)))
#endif

/* Atomic helpers on volatile LONG64 (Windows Interlocked) */
#define WQE_ATOMIC_INC64(p)     InterlockedIncrement64((volatile LONG64 *)(p))
#define WQE_ATOMIC_DEC64(p)     InterlockedDecrement64((volatile LONG64 *)(p))
#define WQE_ATOMIC_ADD64(p, v)  InterlockedExchangeAdd64((volatile LONG64 *)(p), (v))
#define WQE_ATOMIC_GET64(p)     InterlockedCompareExchange64((volatile LONG64 *)(p), 0, 0)
#define WQE_ATOMIC_SET64(p, v)  InterlockedExchange64((volatile LONG64 *)(p), (v))

#define WQE_ATOMIC_INC32(p)     InterlockedIncrement((volatile LONG *)(p))
#define WQE_ATOMIC_DEC32(p)     InterlockedDecrement((volatile LONG *)(p))
#define WQE_ATOMIC_ADD32(p, v)  InterlockedExchangeAdd((volatile LONG *)(p), (v))
#define WQE_ATOMIC_GET32(p)     InterlockedCompareExchange((volatile LONG *)(p), 0, 0)
#define WQE_ATOMIC_SET32(p, v)  InterlockedExchange((volatile LONG *)(p), (v))

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 3 — Limits and capacities
 * ═══════════════════════════════════════════════════════════════════════ */

/* ─── Rules ─── */
#define WQE_MAX_RULES               512
#define WQE_MAX_RULE_NAME           64
#define WQE_MAX_RULE_DESC           160
#define WQE_MAX_RULE_TAGS           8
#define WQE_MAX_RULE_TAG_LEN        32

/* ─── Flows ─── */
#define WQE_MAX_FLOWS               32768
#define WQE_FLOW_HASH_PROBES        8
#define WQE_FLOW_IDLE_MS            120000     /* 2 min */
#define WQE_FLOW_FIN_IDLE_MS        15000      /* 15 s after FIN */
#define WQE_FLOW_TCP_EST_IDLE_MS    300000     /* 5 min */
#define WQE_FLOW_UDP_IDLE_MS        60000      /* 1 min */
#define WQE_FLOW_ICMP_IDLE_MS       10000

/* ─── Classes ─── */
#define WQE_MAX_CLASSES             16
#define WQE_MAX_CLASS_NAME          32

/* ─── Scheduler ─── */
#define WQE_MAX_SCHED_LEVELS        8

/* ─── AQM ─── */
#define WQE_MAX_AQM_FLOWS           8192
#define WQE_DEFAULT_FQ_QUANTUM      1514
#define WQE_DEFAULT_CODEL_TARGET    5
#define WQE_DEFAULT_CODEL_INTERVAL  100

/* ─── Lines ─── */
#define WQE_MAX_LINES               16
#define WQE_MAX_LINE_NAME           32

/* ─── DPI / patterns ─── */
#define WQE_MAX_PATTERNS            32
#define WQE_MAX_PATTERN_LEN         128
#define WQE_MAX_SNI_LEN             256
#define WQE_MAX_ALPN_LEN            64
#define WQE_MAX_CERT_CN_LEN         128
#define WQE_MAX_CERT_ISSUER_LEN     128
#define WQE_MAX_HTTP_HOST_LEN       256
#define WQE_MAX_HTTP_UA_LEN         256
#define WQE_MAX_DNS_QNAME_LEN       256
#define WQE_MAX_JA3_HASH_LEN        36
#define WQE_MAX_DESYNC_PROFILE_LEN  32

/* ─── Features ─── */
#define WQE_FEATURE_VEC_SIZE        160
#define WQE_FEATURE_COUNT           109
#define WQE_FEATURE_MASK_WORDS      2       /* 128 bits */
#define WQE_FEATURE_WINDOW          256     /* per-flow ring buffer */

/* ─── Stats ─── */
#define WQE_MAX_HISTOGRAM_BUCKETS   32
#define WQE_STATS_WINDOW_S          60
#define WQE_MAX_RULE_STATS_RETURN   512

/* ─── Detection mask ─── */
#define WQE_DETECT_BITS             128
#define WQE_DETECT_WORDS            2

/* ─── Score engine ─── */
#define WQE_SCORE_MAX_TERMS         32

/* ─── Profiles ─── */
#define WQE_MAX_PROFILES            16
#define WQE_MAX_PROFILE_NAME        32

/* ─── IPC ─── */
#define WQE_CONTROL_PIPE_MAX_NAME   256
#define WQE_CONTROL_PIPE_DEFAULT    "\\\\.\\pipe\\wqe_control"
#define WQE_CONTROL_JSON_MAX        65536
#define WQE_CONTROL_MAX_HANDLERS    32

/* ─── Packet processing ─── */
#define WQE_MIN_PKT_SIZE            20      /* min IPv4 header */
#define WQE_MAX_PKT_SIZE            65535
#define WQE_ETH_HDR_MIN             14

/* ─── Time ─── */
#define WQE_MS_PER_SEC              1000ULL
#define WQE_US_PER_MS               1000ULL
#define WQE_US_PER_SEC              1000000ULL
#define WQE_NS_PER_US               1000ULL

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 4 — Primitive types
 * ═══════════════════════════════════════════════════════════════════════ */

typedef uint64_t                WQE_TIME_MS;
typedef uint64_t                WQE_TIME_US;
typedef uint64_t                WQE_TIME_NS;
typedef uint32_t                WQE_FLOW_HASH;
typedef uint32_t                WQE_RULE_ID;
typedef uint32_t                WQE_LINE_ID;
typedef uint32_t                WQE_FLOW_ID;

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 5 — Status / result codes
 * ═══════════════════════════════════════════════════════════════════════ */

typedef enum WQE_STATUS_E {
    WQE_OK                  =  0,
    WQE_ERR_GENERIC         = -1,
    WQE_ERR_NOMEM           = -2,
    WQE_ERR_PARAM           = -3,
    WQE_ERR_NOTFOUND        = -4,
    WQE_ERR_EXISTS          = -5,
    WQE_ERR_FULL            = -6,
    WQE_ERR_DISABLED        = -7,
    WQE_ERR_TIMEOUT         = -8,
    WQE_ERR_UNSUPPORTED     = -9,
    WQE_ERR_IO              = -10,
    WQE_ERR_PERMISSION      = -11,
    WQE_ERR_STATE           = -12,
    WQE_ERR_OVERFLOW        = -13,
    WQE_ERR_UNDERFLOW       = -14,
    WQE_ERR_CHECKSUM        = -15,
    WQE_ERR_TRUNCATED       = -16,
    WQE_ERR_PROTO           = -17,
    WQE_ERR_CONFIG          = -18,
    WQE_ERR_DUPLICATE       = -19,
    WQE_ERR_LIMIT           = -20,
    WQE_ERR_NOT_READY       = -21,
    WQE_ERR_BUSY            = -22,
    WQE_ERR_CANCELLED       = -23,
    WQE_ERR_CORRUPT         = -24,
    WQE_ERR_VERSION         = -25,
} WQE_STATUS;

/* Per-packet result (returned to caller / relay) */
typedef enum WQE_RESULT_E {
    WQE_RESULT_PASS         = 0,    /* forward unchanged, immediately */
    WQE_RESULT_DROP         = 1,    /* drop packet */
    WQE_RESULT_MULTI        = 2,    /* forward N copies immediately */
    WQE_RESULT_QUEUED       = 3,    /* enqueued for deferred send */
    WQE_RESULT_REDIRECT     = 4,    /* forward via different line/interface */
    WQE_RESULT_MODIFIED     = 5,    /* forwarded after in-place modification */
    WQE_RESULT_SPLIT        = 6,    /* forwarded as multiple fragments */
    WQE_RESULT_DELAYED      = 7,    /* reserved for future use */
} WQE_RESULT;

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 6 — Log levels
 * ═══════════════════════════════════════════════════════════════════════ */

typedef enum WQE_LOG_LEVEL_E {
    WQE_LOG_OFF             = 0,
    WQE_LOG_ERR             = 1,
    WQE_LOG_WARN            = 2,
    WQE_LOG_INFO            = 3,
    WQE_LOG_DEBUG           = 4,
    WQE_LOG_TRACE           = 5,
    WQE_LOG_MAX             = 6,
} WQE_LOG_LEVEL;


/* ═══════════════════════════════════════════════════════════════════════
 *  Drop reason codes — هر نقطه‌ای که پکت drop می‌شه
 * ═══════════════════════════════════════════════════════════════════════ */

typedef enum WQE_DROP_REASON_E {
    WQE_DROP_NONE               = 0,
    WQE_DROP_GLOBAL_DISABLED    = 1,
    WQE_DROP_DROP_ALL           = 2,
    WQE_DROP_PARSE_FAIL         = 3,
    WQE_DROP_POLICY_BLOCK       = 4,
    WQE_DROP_POLICY_DROP        = 5,
    WQE_DROP_FLOW_RATE_CAP      = 6,
    WQE_DROP_ACK_BALANCE        = 7,
    WQE_DROP_SCHED_FULL         = 8,
    WQE_DROP_SCHED_LEVEL_LIMIT  = 9,
    WQE_DROP_DELAY_QUEUE_FULL   = 10,
    WQE_DROP_SHAPER             = 11,
    WQE_DROP_STEALTH_FRAG       = 12,
    WQE_DROP_MALFORMED          = 13,
    WQE_DROP_MAX                = 14,
} WQE_DROP_REASON;

WQE_INLINE const char *wqe_drop_reason_name(WQE_DROP_REASON r) {
    switch (r) {
    case WQE_DROP_NONE:              return "none";
    case WQE_DROP_GLOBAL_DISABLED:   return "global_disabled";
    case WQE_DROP_DROP_ALL:          return "drop_all";
    case WQE_DROP_PARSE_FAIL:        return "parse_fail";
    case WQE_DROP_POLICY_BLOCK:      return "policy_block";
    case WQE_DROP_POLICY_DROP:       return "policy_drop";
    case WQE_DROP_FLOW_RATE_CAP:     return "flow_rate_cap";
    case WQE_DROP_ACK_BALANCE:       return "ack_balance";
    case WQE_DROP_SCHED_FULL:        return "sched_full";
    case WQE_DROP_SCHED_LEVEL_LIMIT: return "sched_level_limit";
    case WQE_DROP_DELAY_QUEUE_FULL:  return "delay_queue_full";
    case WQE_DROP_SHAPER:            return "shaper";
    case WQE_DROP_STEALTH_FRAG:      return "stealth_frag";
    case WQE_DROP_MALFORMED:         return "malformed";
    default:                         return "?";
    }
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 7 — Protocol / direction / traffic classification
 * ═══════════════════════════════════════════════════════════════════════ */

typedef enum WQE_PROTO_E {
    WQE_PROTO_ANY           = 0,
    WQE_PROTO_ICMP          = 1,
    WQE_PROTO_IGMP          = 2,
    WQE_PROTO_TCP           = 6,
    WQE_PROTO_UDP           = 17,
    WQE_PROTO_GRE           = 47,
    WQE_PROTO_ESP           = 50,
    WQE_PROTO_AH            = 51,
    WQE_PROTO_ICMPV6        = 58,
    WQE_PROTO_OSPF          = 89,
    WQE_PROTO_SCTP          = 132,
} WQE_PROTO;

typedef enum WQE_DIRECTION_E {
    WQE_DIR_ANY             = 0,
    WQE_DIR_OUT             = 1,    /* outbound from host */
    WQE_DIR_IN              = 2,    /* inbound to host */
    WQE_DIR_BOTH            = 3,
    WQE_DIR_LOCAL           = 4,    /* loopback / local */
} WQE_DIRECTION;

typedef enum WQE_CLASS_E {
    WQE_CLASS_UNKNOWN       = 0,
    WQE_CLASS_GAME          = 1,
    WQE_CLASS_VOIP          = 2,
    WQE_CLASS_STREAM        = 3,
    WQE_CLASS_UPDATE        = 4,
    WQE_CLASS_BROWSING      = 5,
    WQE_CLASS_BULK          = 6,
    WQE_CLASS_DNS           = 7,
    WQE_CLASS_INTERACTIVE   = 8,
    WQE_CLASS_SCAVENGER     = 9,
    WQE_CLASS_CONTROL       = 10,
    WQE_CLASS_BACKGROUND    = 11,
    WQE_CLASS_MAIL          = 12,
    WQE_CLASS_P2P           = 13,
    WQE_CLASS_MALWARE       = 14,
    WQE_CLASS_CUSTOM        = 15,
    WQE_CLASS_MAX           = 16,
} WQE_CLASS;

typedef enum WQE_POLICY_KIND_E {           /* ← قبلاً WQE_POLICY_E بود */
    WQE_POLICY_DEFAULT      = 0,
    WQE_POLICY_FAST_LANE    = 1,
    WQE_POLICY_DEADLINE     = 2,
    WQE_POLICY_BULK_SOFT    = 3,
    WQE_POLICY_BULK_THROTTLE= 4,
    WQE_POLICY_INTERACTIVE  = 5,
    WQE_POLICY_SCAVENGER    = 6,
    WQE_POLICY_PRIORITY_HIGH= 7,
    WQE_POLICY_DROP_ALL     = 8,
    WQE_POLICY_MAX          = 9,
} WQE_POLICY_KIND;                         /* ← قبلاً WQE_POLICY بود */

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 8 — Jitter distributions
 * ═══════════════════════════════════════════════════════════════════════ */

typedef enum WQE_JITTER_DIST_E {
    WQE_JITTER_NONE         = 0,
    WQE_JITTER_UNIFORM      = 1,
    WQE_JITTER_GAUSSIAN     = 2,
    WQE_JITTER_PARETO       = 3,
    WQE_JITTER_EXPONENTIAL  = 4,
    WQE_JITTER_MAX          = 5,
} WQE_JITTER_DIST;

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 9 — TCP / IP
 * ═══════════════════════════════════════════════════════════════════════ */

typedef enum WQE_TCP_STATE_E {
    WQE_TCP_STATE_CLOSED    = 0,
    WQE_TCP_STATE_LISTEN    = 1,
    WQE_TCP_STATE_SYN_SENT  = 2,
    WQE_TCP_STATE_SYN_RECV  = 3,
    WQE_TCP_STATE_ESTAB     = 4,
    WQE_TCP_STATE_FIN_WAIT1 = 5,
    WQE_TCP_STATE_FIN_WAIT2 = 6,
    WQE_TCP_STATE_CLOSE_WAIT= 7,
    WQE_TCP_STATE_CLOSING   = 8,
    WQE_TCP_STATE_LAST_ACK  = 9,
    WQE_TCP_STATE_TIME_WAIT = 10,
    WQE_TCP_STATE_RESET     = 11,
} WQE_TCP_STATE;

/* TCP flag bit positions (as in TCP header, byte 13) */
#define WQE_TCP_FIN             0x01
#define WQE_TCP_SYN             0x02
#define WQE_TCP_RST             0x04
#define WQE_TCP_PSH             0x08
#define WQE_TCP_ACK             0x10
#define WQE_TCP_URG             0x20
#define WQE_TCP_ECE             0x40
#define WQE_TCP_CWR             0x80

/* IP fragment flags (in offset field) */
#define WQE_IP_FLAG_RSVD        0x8000
#define WQE_IP_FLAG_DF          0x4000
#define WQE_IP_FLAG_MF          0x2000
#define WQE_IP_OFFSET_MASK      0x1FFF

/* DSCP / ECN */
#define WQE_DSCP_CS0            0x00
#define WQE_DSCP_CS1            0x20
#define WQE_DSCP_CS2            0x40
#define WQE_DSCP_CS3            0x60
#define WQE_DSCP_CS4            0x80
#define WQE_DSCP_CS5            0xA0
#define WQE_DSCP_CS6            0xC0
#define WQE_DSCP_CS7            0xE0
#define WQE_DSCP_AF11           0x28
#define WQE_DSCP_AF12           0x30
#define WQE_DSCP_AF13           0x38
#define WQE_DSCP_AF21           0x48
#define WQE_DSCP_AF22           0x50
#define WQE_DSCP_AF23           0x58
#define WQE_DSCP_AF31           0x68
#define WQE_DSCP_AF32           0x70
#define WQE_DSCP_AF33           0x78
#define WQE_DSCP_AF41           0x88
#define WQE_DSCP_AF42           0x90
#define WQE_DSCP_AF43           0x98
#define WQE_DSCP_EF             0xB8
#define WQE_DSCP_VOICE_ADMIT    0xB0
#define WQE_DSCP_MAX            0xFC

#define WQE_ECN_NOT_ECT        0x00
#define WQE_ECN_ECT_1          0x01
#define WQE_ECN_ECT_0          0x02
#define WQE_ECN_CE             0x03
#define WQE_ECN_MASK            0x03

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 10 — AQM / scheduler / shaper
 * ═══════════════════════════════════════════════════════════════════════ */

typedef enum WQE_AQM_KIND_E {
    WQE_AQM_NONE            = 0,
    WQE_AQM_CODEL           = 1,
    WQE_AQM_FQ_CODEL        = 2,
    WQE_AQM_CAKE            = 3,
    WQE_AQM_PIE             = 4,
    WQE_AQM_SFQ             = 5,
    WQE_AQM_BLUE            = 6,
    WQE_AQM_RED             = 7,
    WQE_AQM_DRR             = 8,
    WQE_AQM_MAX             = 9,
} WQE_AQM_KIND;

typedef enum WQE_SCHED_KIND_E {
    WQE_SCHED_FIFO          = 0,
    WQE_SCHED_STRICT        = 1,
    WQE_SCHED_DRR           = 2,
    WQE_SCHED_WFQ           = 3,
    WQE_SCHED_HTB           = 4,
    WQE_SCHED_HYBRID        = 5,
    WQE_SCHED_MAX           = 6,
} WQE_SCHED_KIND;

typedef enum WQE_TCM_MODE_E {
    WQE_TCM_SRTCM           = 0,    /* single-rate three-color marker */
    WQE_TCM_TRTCM           = 1,    /* two-rate three-color marker */
} WQE_TCM_MODE;

typedef enum WQE_COLOR_E {
    WQE_COLOR_GREEN         = 0,
    WQE_COLOR_YELLOW        = 1,
    WQE_COLOR_RED           = 2,
} WQE_COLOR;

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 11 — Lines (multi-WAN)
 * ═══════════════════════════════════════════════════════════════════════ */

typedef enum WQE_LINE_ROLE_E {
    WQE_LINE_ROLE_PRIMARY   = 0,
    WQE_LINE_ROLE_BACKUP    = 1,
    WQE_LINE_ROLE_WEIGHTED  = 2,
    WQE_LINE_ROLE_DISABLED  = 3,
} WQE_LINE_ROLE;

typedef enum WQE_SELECTOR_E {
    WQE_SELECT_LEAST_LOAD   = 0,
    WQE_SELECT_WEIGHTED     = 1,
    WQE_SELECT_HASH         = 2,
    WQE_SELECT_STICKY       = 3,
    WQE_SELECT_LOWEST_RTT   = 4,
    WQE_SELECT_ROUND_ROBIN  = 5,
    WQE_SELECT_PRIORITY     = 6,    /* ← اضافه شد */
    WQE_SELECT_ADAPTIVE     = 7,    /* ← اضافه شد */
    WQE_SELECT_MAX          = 8,    /* ← قبلاً 6 بود */
} WQE_SELECTOR;

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 12 — Stealth / desync
 * ═══════════════════════════════════════════════════════════════════════ */

typedef enum WQE_DESYNC_MODE_E {
    WQE_DESYNC_NONE         = 0,
    WQE_DESYNC_SPLIT        = 1,    /* split TLS ClientHello */
    WQE_DESYNC_OVERLAP      = 2,    /* overlapping TCP segments */
    WQE_DESYNC_FAKE_TTL     = 3,    /* low TTL decoy */
    WQE_DESYNC_FRAG         = 4,    /* ghost fragment */
    WQE_DESYNC_COMBO        = 5,    /* combination */
    WQE_DESYNC_MAX          = 6,
} WQE_DESYNC_MODE;

typedef enum WQE_STEALTH_PROFILE_E {
    WQE_STEALTH_PROFILE_NONE    = 0,
    WQE_STEALTH_PROFILE_ANTI_DPI= 1,
    WQE_STEALTH_PROFILE_ANTI_QOS= 2,
    WQE_STEALTH_PROFILE_CUSTOM  = 3,
} WQE_STEALTH_PROFILE;

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 13 — SNI / DPI categories
 * ═══════════════════════════════════════════════════════════════════════ */

typedef enum WQE_SNI_CATEGORY_E {
    WQE_SNI_UNKNOWN         = 0,
    WQE_SNI_GAME            = 1,
    WQE_SNI_STREAM          = 2,
    WQE_SNI_UPDATE          = 3,
    WQE_SNI_VOIP            = 4,
    WQE_SNI_CDN             = 5,
    WQE_SNI_CLOUD           = 6,
    WQE_SNI_SOCIAL          = 7,
    WQE_SNI_NEWS            = 8,
    WQE_SNI_ADULT           = 9,
    WQE_SNI_ADS             = 10,
    WQE_SNI_BROWSING        = 11,
    WQE_SNI_EMAIL           = 12,
    WQE_SNI_P2P             = 13,
    WQE_SNI_VPN             = 14,
    WQE_SNI_TOR             = 15,
    WQE_SNI_MAX             = 16,
} WQE_SNI_CATEGORY;

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 14 — Score term kinds
 * ═══════════════════════════════════════════════════════════════════════ */

typedef enum WQE_TERM_KIND_E {
    WQE_TERM_LINEAR         = 0,
    WQE_TERM_STEP           = 1,
    WQE_TERM_SIGMOID        = 2,
    WQE_TERM_GAUSSIAN       = 3,
    WQE_TERM_BINARY         = 4,
    WQE_TERM_RANGE          = 5,
    WQE_TERM_EXP_DECAY      = 6,
    WQE_TERM_LOG            = 7,
    WQE_TERM_CUSTOM         = 8,
} WQE_TERM_KIND;

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 15 — Config sources
 * ═══════════════════════════════════════════════════════════════════════ */

typedef enum WQE_CFG_SOURCE_E {
    WQE_CFG_SRC_DEFAULT     = 0,
    WQE_CFG_SRC_INI         = 1,
    WQE_CFG_SRC_JSON        = 2,
    WQE_CFG_SRC_RUNTIME     = 3,
    WQE_CFG_SRC_PROFILE     = 4,
    WQE_CFG_SRC_ENV         = 5,
} WQE_CFG_SOURCE;

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 16 — Feature indices (109 techniques)
 *  These are FIXED and MUST NOT be reordered — they map to config keys.
 * ═══════════════════════════════════════════════════════════════════════ */

typedef enum WQE_FEATURE_IDX_E {

    /* ─── Single-packet (0..31) — 32 items ─── */
    WQE_F_SIZE              = 0,
    WQE_F_SIZE_DIST         = 1,
    WQE_F_PROTO             = 2,
    WQE_F_SRCPORT           = 3,
    WQE_F_DSTPORT           = 4,
    WQE_F_SRCIP             = 5,
    WQE_F_DSTIP             = 6,
    WQE_F_TTL               = 7,
    WQE_F_IPID              = 8,
    WQE_F_IPFLAGS           = 9,
    WQE_F_FRAGOFF           = 10,
    WQE_F_TOS               = 11,
    WQE_F_ECN               = 12,
    WQE_F_TCPFLAGS          = 13,
    WQE_F_WIN               = 14,
    WQE_F_TCPOPT            = 15,
    WQE_F_TCPTS             = 16,
    WQE_F_TCPHLEN           = 17,
    WQE_F_UDPLEN            = 18,
    WQE_F_ENTROPY           = 19,
    WQE_F_PAYLOAD_MAGIC     = 20,
    WQE_F_PAYLOAD_SIG       = 21,
    WQE_F_TLS_SNI           = 22,
    WQE_F_QUIC_SNI          = 23,
    WQE_F_TLS_VER           = 24,
    WQE_F_TLS_CIPHERS       = 25,
    WQE_F_HTTP_HOST         = 26,
    WQE_F_HTTP_UA           = 27,
    WQE_F_DNS_QNAME         = 28,
    WQE_F_DNS_QTYPE         = 29,
    WQE_F_QUIC_VER          = 30,
    WQE_F_QUIC_CIDLEN       = 31,

    /* ─── Flow aggregate (32..69) — 38 items ─── */
    WQE_F_PPS               = 32,
    WQE_F_BPS               = 33,
    WQE_F_INTERVAL_MEAN     = 34,
    WQE_F_INTERVAL_VAR      = 35,
    WQE_F_TICK_RATE         = 36,
    WQE_F_BURST_LEN         = 37,
    WQE_F_BURST_GAP         = 38,
    WQE_F_SYMMETRY          = 39,
    WQE_F_ULDL_RATIO        = 40,
    WQE_F_PKTSIZE_MEAN      = 41,
    WQE_F_PKTSIZE_STD       = 42,
    WQE_F_PKTSIZE_ENTROPY   = 43,
    WQE_F_FLOW_DURATION     = 44,
    WQE_F_IDLE_PERIODS      = 45,
    WQE_F_ACK_DATA_RATIO    = 46,
    WQE_F_RETRANS           = 47,
    WQE_F_OOO               = 48,
    WQE_F_RTT               = 49,
    WQE_F_RTT_VAR           = 50,
    WQE_F_RTT_MINMAX        = 51,
    WQE_F_WIN_DYNAMICS      = 52,
    WQE_F_SLOWSTART         = 53,
    WQE_F_CONG_EVENTS       = 54,
    WQE_F_SEQ_GAPS          = 55,
    WQE_F_RCVWIN_GROWTH     = 56,
    WQE_F_CWND              = 57,
    WQE_F_TCP_STATE         = 58,
    WQE_F_CONN_AGE          = 59,
    WQE_F_SINCE_LAST        = 60,
    WQE_F_BYTES_IO          = 61,
    WQE_F_PKTCOUNT          = 62,
    WQE_F_PEAK_AVG          = 63,
    WQE_F_RATE_STABILITY    = 64,
    WQE_F_PERIODICITY       = 65,
    WQE_F_SPECTRAL_ENTROPY  = 66,
    WQE_F_FRACTAL           = 67,
    WQE_F_HURST             = 68,
    WQE_F_BIMODALITY        = 69,

    /* ─── Multi-flow (70..81) — 12 items ─── */
    WQE_F_FLOW_COUNT_HOST   = 70,
    WQE_F_FLOW_COUNT_SUBNET = 71,
    WQE_F_CORR_BURSTS       = 72,
    WQE_F_PARENT_CHILD      = 73,
    WQE_F_BW_PER_HOST       = 74,
    WQE_F_ASN_SHARE         = 75,
    WQE_F_DOMAIN_SHARE      = 76,
    WQE_F_NEWFLOW_RATE      = 77,
    WQE_F_FLOW_CHURN        = 78,
    WQE_F_PARALLEL_STREAMS  = 79,
    WQE_F_CROSSFLOW_TIMING  = 80,
    WQE_F_HOST_PROFILE      = 81,

    /* ─── DPI (82..91) — 10 items ─── */
    WQE_F_JA3               = 82,
    WQE_F_JA3S              = 83,
    WQE_F_JA4               = 84,
    WQE_F_CERT_CN           = 85,
    WQE_F_CERT_ISSUER       = 86,
    WQE_F_ALPN              = 87,
    WQE_F_SNI_CATEGORY      = 88,
    WQE_F_DNS_PATTERN       = 89,
    WQE_F_QUIC_FP           = 90,
    WQE_F_UDP_SIG           = 91,

    /* ─── Context (92..99) — 8 items ─── */
    WQE_F_LINE_ID           = 92,
    WQE_F_LINE_CONGESTED    = 93,
    WQE_F_TIME_OF_DAY       = 94,
    WQE_F_DAY_OF_WEEK       = 95,
    WQE_F_LINE_RTT          = 96,
    WQE_F_TOTAL_BW          = 97,
    WQE_F_HEADROOM          = 98,
    WQE_F_HISTORY_CLASS     = 99,

    /* ─── ML (100..108) — 9 items ─── */
    WQE_F_COSINE            = 100,
    WQE_F_MAHALANOBIS       = 101,
    WQE_F_HMM               = 102,
    WQE_F_GMM               = 103,
    WQE_F_RF                = 104,
    WQE_F_KALMAN            = 105,
    WQE_F_WAVELET           = 106,
    WQE_F_CHANGEPOINT       = 107,
    WQE_F_NOVELTY           = 108,

    WQE_F_COUNT             = 109,
} WQE_FEATURE_IDX;

WQE_STATIC_ASSERT(WQE_F_COUNT == WQE_FEATURE_COUNT,
                  "feature count mismatch");

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 17 — Forward declarations
 * ═══════════════════════════════════════════════════════════════════════ */

typedef struct WQE_RULE_S             WQE_RULE;
typedef struct WQE_FLOW_S             WQE_FLOW;
typedef struct WQE_CLASS_DEF_S        WQE_CLASS_DEF;
typedef struct WQE_LINE_S             WQE_LINE;
typedef struct WQE_CONFIG_S           WQE_CONFIG;
typedef struct WQE_GLOBAL_CFG_S       WQE_GLOBAL_CFG;
typedef struct WQE_CLASSIFIER_CFG_S   WQE_CLASSIFIER_CFG;
typedef struct WQE_SCHED_CFG_S        WQE_SCHED_CFG;
/* NOTE: WQE_AQM_CFG / WQE_SHAPER_CFG / WQE_ADAPT_CFG / WQE_AQM_QUEUE /
 *       WQE_AQM_OPS / WQE_AQM_STATS / WQE_SHAPER_DEC / WQE_PACING_CFG /
 *       WQE_PACING_STATE / WQE_ADAPT_EVENT were forward-declared here
 *       for the (now-removed) wqe_aqm.h / wqe_shaper.h / wqe_pacing.h /
 *       wqe_adapt.h modules. Those modules were intentionally deleted
 *       from the project. Do not re-add the typedefs unless you also
 *       restore the matching .h/.c files.
 */
typedef struct WQE_LINES_CFG_S        WQE_LINES_CFG;
typedef struct WQE_STEALTH_CFG_S      WQE_STEALTH_CFG;
typedef struct WQE_STEALTH_CFG_INI_S  WQE_STEALTH_CFG_INI;
typedef struct WQE_ADAPT_CFG_S        WQE_ADAPT_CFG;
typedef struct WQE_STATS_CFG_S        WQE_STATS_CFG;
typedef struct WQE_STATS_CFG_INI_S    WQE_STATS_CFG_INI;
typedef struct WQE_PROFILES_CFG_INI_S WQE_PROFILES_CFG_INI;

typedef struct WQE_PARSED_S           WQE_PARSED;
typedef struct WQE_PACKET_VIEW_S      WQE_PACKET_VIEW;
typedef struct WQE_TUPLE_S            WQE_TUPLE;
typedef struct WQE_PKT_META_S         WQE_PKT_META;

typedef struct WQE_FEATURE_VEC_S      WQE_FEATURE_VEC;
typedef struct WQE_FEAT_STATE_S       WQE_FEAT_STATE;
typedef struct WQE_FEAT_CTX_S         WQE_FEAT_CTX;

typedef struct WQE_PERIOD_STATE_S     WQE_PERIOD_STATE;
typedef struct WQE_PERIOD_RESULT_S    WQE_PERIOD_RESULT;

typedef struct WQE_DPI_RESULT_S       WQE_DPI_RESULT;

typedef struct WQE_SCORE_TERM_S       WQE_SCORE_TERM;
typedef struct WQE_SCORE_PROFILE_S    WQE_SCORE_PROFILE;
typedef struct WQE_SCORE_RESULT_S     WQE_SCORE_RESULT;

typedef struct WQE_CLS_RESULT_S       WQE_CLS_RESULT;
typedef struct WQE_CLS_STATE_S        WQE_CLS_STATE;
typedef struct WQE_CLASS_SCORE_S      WQE_CLASS_SCORE;

/* WQE_AQM_QUEUE / WQE_AQM_OPS / WQE_AQM_STATS removed (see note above). */

typedef struct WQE_SCHED_S            WQE_SCHED;
typedef struct WQE_SCHED_ITEM_S       WQE_SCHED_ITEM;
typedef struct WQE_SCHED_STATS_S      WQE_SCHED_STATS;

typedef struct WQE_TOKEN_BUCKET_S     WQE_TOKEN_BUCKET;
typedef struct WQE_TCM_S              WQE_TCM;
/* WQE_SHAPER_DEC removed (see note above). */

/* WQE_PACING_CFG / WQE_PACING_STATE removed (see note above). */

typedef struct WQE_LINE_STATE_S       WQE_LINE_STATE;
typedef struct WQE_LINE_REQ_S         WQE_LINE_REQ;

typedef struct WQE_MATCH_CTX_S        WQE_MATCH_CTX;
typedef struct WQE_ACTION_S           WQE_ACTION;

typedef struct WQE_STEALTH_DEC_S      WQE_STEALTH_DEC;

typedef struct WQE_PATH_SAMPLE_S      WQE_PATH_SAMPLE;
/* WQE_ADAPT_EVENT removed (see note above). */

typedef struct WQE_GLOBAL_STATS_S     WQE_GLOBAL_STATS;
typedef struct WQE_RULE_STATS_S       WQE_RULE_STATS;
typedef struct WQE_HISTOGRAM_S        WQE_HISTOGRAM;

typedef struct WQE_PROFILE_S          WQE_PROFILE;
typedef struct WQE_OPTIONS_S          WQE_OPTIONS;

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 18 — Detect mask (128 bits) + inline helpers
 * ═══════════════════════════════════════════════════════════════════════ */

typedef struct WQE_DETECT_MASK_S {
    uint64_t  bits[WQE_DETECT_WORDS];
} WQE_DETECT_MASK;

WQE_INLINE void wqe_det_clear(WQE_DETECT_MASK *m) {
    m->bits[0] = 0; m->bits[1] = 0;
}

WQE_INLINE void wqe_det_set_all(WQE_DETECT_MASK *m) {
    m->bits[0] = ~0ULL; m->bits[1] = ~0ULL;
}

WQE_INLINE void wqe_det_set(WQE_DETECT_MASK *m, uint32_t idx) {
    if (idx < WQE_DETECT_BITS) m->bits[idx >> 6] |= (1ULL << (idx & 63));
}

WQE_INLINE void wqe_det_clr(WQE_DETECT_MASK *m, uint32_t idx) {
    if (idx < WQE_DETECT_BITS) m->bits[idx >> 6] &= ~(1ULL << (idx & 63));
}

WQE_INLINE int wqe_det_get(const WQE_DETECT_MASK *m, uint32_t idx) {
    if (idx >= WQE_DETECT_BITS) return 0;
    return (int)((m->bits[idx >> 6] >> (idx & 63)) & 1ULL);
}

WQE_INLINE int wqe_det_any(const WQE_DETECT_MASK *m) {
    return (m->bits[0] | m->bits[1]) != 0;
}

WQE_INLINE int wqe_det_count(const WQE_DETECT_MASK *m) {
    /* popcount */
#if defined(_MSC_VER)
    return (int)(__popcnt64(m->bits[0]) + __popcnt64(m->bits[1]));
#else
    int c = 0; uint64_t v;
    v = m->bits[0]; while (v) { c += (int)(v & 1); v >>= 1; }
    v = m->bits[1]; while (v) { c += (int)(v & 1); v >>= 1; }
    return c;
#endif
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 19 — Common inline helpers
 * ═══════════════════════════════════════════════════════════════════════ */

WQE_INLINE uint16_t wqe_be16(const uint8_t *p) {
    return (uint16_t)(((uint16_t)p[0] << 8) | (uint16_t)p[1]);
}
WQE_INLINE uint32_t wqe_be32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] <<  8) | ((uint32_t)p[3]);
}
WQE_INLINE void wqe_wbe16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v;
}
WQE_INLINE void wqe_wbe32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >>  8); p[3] = (uint8_t)v;
}

WQE_INLINE uint32_t wqe_rol32(uint32_t v, uint32_t r) {
    return (v << r) | (v >> (32 - r));
}
WQE_INLINE uint32_t wqe_ror32(uint32_t v, uint32_t r) {
    return (v >> r) | (v << (32 - r));
}

WQE_INLINE int wqe_clampi(int v, int lo, int hi) {
    return v < lo ? lo : (v > hi ? hi : v);
}
WQE_INLINE uint32_t wqe_clampu(uint32_t v, uint32_t lo, uint32_t hi) {
    return v < lo ? lo : (v > hi ? hi : v);
}
WQE_INLINE int64_t wqe_clampi64(int64_t v, int64_t lo, int64_t hi) {
    return v < lo ? lo : (v > hi ? hi : v);
}
WQE_INLINE double wqe_clampd(double v, double lo, double hi) {
    return v < lo ? lo : (v > hi ? hi : v);
}

WQE_INLINE WQE_TIME_MS wqe_now_ms(void) {
    return (WQE_TIME_MS)GetTickCount64();
}

WQE_INLINE WQE_TIME_US wqe_now_us(void) {
    LARGE_INTEGER freq, ctr;
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&ctr);
    return (WQE_TIME_US)((ctr.QuadPart * 1000000ULL) / freq.QuadPart);
}

WQE_INLINE int wqe_time_reached(WQE_TIME_MS now, WQE_TIME_MS target) {
    return now >= target;
}

WQE_INLINE WQE_TIME_MS wqe_time_add(WQE_TIME_MS base, int32_t delta_ms) {
    if (delta_ms >= 0) return base + (WQE_TIME_MS)delta_ms;
    {
        WQE_TIME_MS d = (WQE_TIME_MS)(-delta_ms);
        return (base > d) ? (base - d) : 0;
    }
}

WQE_INLINE uint32_t wqe_hash_mix32(uint32_t h) {
    h ^= h >> 16;
    h *= 0x7feb352dU;
    h ^= h >> 15;
    h *= 0x846ca68bU;
    h ^= h >> 16;
    return h;
}

WQE_INLINE uint64_t wqe_hash_mix64(uint64_t h) {
    h ^= h >> 33;
    h *= 0xff51afd7ed558ccdULL;
    h ^= h >> 33;
    h *= 0xc4ceb9fe1a85ec53ULL;
    h ^= h >> 33;
    return h;
}

WQE_INLINE int wqe_is_pow2(uint32_t v) {
    return v && !(v & (v - 1));
}

WQE_INLINE uint32_t wqe_next_pow2(uint32_t v) {
    v--; v |= v >> 1; v |= v >> 2; v |= v >> 4;
    v |= v >> 8; v |= v >> 16; v++;
    return v;
}

WQE_INLINE void wqe_zeromem(void *p, size_t n) {
    memset(p, 0, n);
}

WQE_INLINE void wqe_copymem(void *d, const void *s, size_t n) {
    memcpy(d, s, n);
}

WQE_INLINE size_t wqe_strnlen(const char *s, size_t max) {
    size_t n = 0;
    if (!s) return 0;
    while (n < max && s[n]) n++;
    return n;
}

WQE_INLINE int wqe_streq(const char *a, const char *b) {
    if (a == b) return 1;
    if (!a || !b) return 0;
    while (*a && *b) { if (*a != *b) return 0; a++; b++; }
    return *a == *b;
}

WQE_INLINE int wqe_strieq(const char *a, const char *b) {
    if (a == b) return 1;
    if (!a || !b) return 0;
    while (*a && *b) {
        char ca = *a, cb = *b;
        if (ca >= 'A' && ca <= 'Z') ca = (char)(ca + 32);
        if (cb >= 'A' && cb <= 'Z') cb = (char)(cb + 32);
        if (ca != cb) return 0;
        a++; b++;
    }
    return *a == *b;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 20 — Struct layout sanity (compile-time verification)
 * ═══════════════════════════════════════════════════════════════════════ */

/* WQE_TUPLE should be exactly 16 bytes */
/* (4+4+2+2+1+3 padding) */
/* Not asserted — kept permissive for potential future extension. */

/* ═══════════════════════════════════════════════════════════════════════
 *  End of wqe_types.h
 * ═══════════════════════════════════════════════════════════════════════ */

#endif /* WQE_TYPES_H */