/* ═══════════════════════════════════════════════════════════════════════
 *  wqe_stealth.h
 *
 *  QoS Engine — Stealth / anti-DPI / desync.
 *
 *  این فایل مسئول تکنیک‌های پنهان‌کاری و دستکاری بسته است که برای
 *  عبور از DPI (Deep Packet Inspection)، shaping rules، و
 *  middlebox‌های شبکه استفاده می‌شوند. همچنین برای از بین بردن
 *  الگوهای قابل شناسایی توسط سرور (anti-cheat، rate limiting).
 *
 *  تکنیک‌ها:
 *
 *      1. True Reorder
 *         - تأخیر تصادفی بعضی بسته‌ها تا ترتیب واقعی بهم بخورد
 *         - نه فقط delay؛ واقعاً ترتیب را جابجا می‌کند
 *         - با ramp-up تدریجی برای پنهان‌کاری
 *
 *      2. SNI Fragmentation
 *         - ClientHello TLS را به دو segment تقسیم می‌کند
 *         - SNI در segment دوم
 *         - DPI که فقط segment اول را می‌خواند، SNI نمی‌بیند
 *
 *      3. TCP Segment Overlap
 *         - ارسال segment با overlap
 *         - DPI ممکن است نسخه‌ی اول را ببیند ولی receiver دومی را
 *         - SYN-data + data with different content
 *
 *      4. Fake TTL
 *         - ارسال decoy packet با TTL پایین
 *         - middlebox می‌بیند ولی به مقصد نمی‌رسد
 *         - برای fool کردن stateful firewall
 *
 *      5. Frag Drop (Ghost Fragment)
 *         - فقط first fragment ارسال می‌شود، بقیه drop
 *         - سرور نمی‌تواند reassemble کند
 *         - بعد از timeout دور می‌اندازد
 *         - برای قطع یک flow مشخص
 *
 *      6. Payload Corruption
 *         - flip یک بایت در payload
 *         - checksum درست است (incremental update)
 *         - سرور بازی رد می‌کند
 *         - برای silent drop
 *
 *      7. Window Size Manipulation
 *         - تغییر TCP window size
 *         - کم کردن → throttling از سمت receiver
 *         - زیاد کردن → باعث misbehavior
 *
 *      8. TCP Timestamp Perturbation
 *         - تغییر TSval
 *         - برای از بین بردن fingerprint
 *
 *      9. SYN/ACK manipulation
 *         - split handshake
 *         - delayed SYN-ACK
 *         - retransmitted SYN with different options
 *
 *     10. IP-ID patterns
 *         - random / zero / sequential
 *         - برای از بین بردن OS fingerprint
 *
 *     11. DSCP washing
 *         - حذف DSCP از بسته‌های incoming
 *         - برای جلوگیری از manipulation
 *
 *     12. MSS clamping
 *         - محدود کردن MSS برای فرگمنت‌سازی اجباری
 *         - یا برای سازگاری با MTU پایین
 *
 *  نکات امنیتی و اخلاقی:
 *      این تکنیک‌ها برای کنترل ترافیک شخصی طراحی شده‌اند.
 *      استفاده در شبکه‌های دیگران بدون اجازه، نقض قوانین است.
 *
 *  Project : Windivert Relay / QoS Engine v2
 *  ABI     : 2.0.0
 *
 *  Copyright (c) 2024-2025
 *  SPDX-License-Identifier: MIT
 * ═══════════════════════════════════════════════════════════════════════ */

#ifndef WQE_STEALTH_H
#define WQE_STEALTH_H

#include "wqe_types.h"
#include "wqe_util.h"   /* WqeRandRange — used by inline wqe_stealth_should_apply */
#include "wqe_config.h"
#include "wqe_parser.h"
#include "wqe_flow.h"

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 1 — Constants
 * ═══════════════════════════════════════════════════════════════════════ */

/* ─── Desync modes ─── */
#define WQE_STL_MODE_NONE               0
#define WQE_STL_MODE_SPLIT               1   /* split SNI */
#define WQE_STL_MODE_OVERLAP             2   /* TCP overlap */
#define WQE_STL_MODE_FAKE_TTL            3   /* decoy with low TTL */
#define WQE_STL_MODE_FRAG                4   /* ghost fragment */
#define WQE_STL_MODE_COMBO               5   /* multiple at once */
#define WQE_STL_MODE_SYN_SPLIT           6   /* split SYN */
#define WQE_STL_MODE_TS_PERTURB          7   /* timestamp perturb */
#define WQE_STL_MODE_WIN_SCRUB           8   /* window manipulation */

/* ─── Reorder modes ─── */
#define WQE_REORDER_OFF                  0
#define WQE_REORDER_PROBABILISTIC        1   /* random by probability */
#define WQE_REORDER_TARGETED             2   /* only specific packets */
#define WQE_REORDER_BURST                3   /* bursts of reorder */
#define WQE_REORDER_SWAP                 4   /* swap pairs */

/* ─── Ramp-up modes (پنهان‌کاری تدریجی) ─── */
#define WQE_RAMP_OFF                     0
#define WQE_RAMP_LINEAR                  1
#define WQE_RAMP_EXPONENTIAL             2
#define WQE_RAMP_LOGISTIC                3   /* S-curve */
#define WQE_RAMP_STEPPED                 4   /* stepwise */

/* ─── SNI fragment methods ─── */
#define WQE_SNI_SPLIT_OFF                0
#define WQE_SNI_SPLIT_FIXED              1   /* split at fixed offset */
#define WQE_SNI_SPLIT_RANDOM             2   /* split at random offset */
#define WQE_SNI_SPLIT_AT_SNI             3   /* split right before SNI */
#define WQE_SNI_SPLIT_TWO_COPIES         4   /* send two copies split differently */

/* ─── Corruption modes ─── */
#define WQE_CORRUPT_OFF                  0
#define WQE_CORRUPT_BIT_FLIP             1   /* XOR one bit */
#define WQE_CORRUPT_BYTE_SWAP            2   /* swap two bytes */
#define WQE_CORRUPT_RANGE                3   /* corrupt N bytes */
#define WQE_CORRUPT_HEADER_MAGIC         4   /* corrupt packet magic */
#define WQE_CORRUPT_LAST_BYTE            5   /* last byte only */

/* ─── Fake TTL modes ─── */
#define WQE_FAKETTL_OFF                  0
#define WQE_FAKETTL_DECOY_LOW            1   /* send decoy with TTL=1 */
#define WQE_FAKETTL_DECOY_HIGH           2   /* decoy with TTL=255 */
#define WQE_FAKETTL_TRIPLE               3   /* send 3 decoys different TTLs */
#define WQE_FAKETTL_TCP_SYN_COPY         4   /* fake TCP SYN */

/* ─── Overlap modes ─── */
#define WQE_OVERLAP_OFF                  0
#define WQE_OVERLAP_DUP_PAYLOAD          1   /* duplicate with different byte */
#define WQE_OVERLAP_EXTRA_BYTE           2   /* insert extra byte */
#define WQE_OVERLAP_TRIM                 3   /* send trimmed version first */
#define WQE_OVERLAP_FAKE_SEQ             4   /* fake seq number */

/* ─── Flags ─── */
#define WQE_STL_F_INITIALIZED            (1u << 0)
#define WQE_STL_F_REORDER_ENABLED        (1u << 1)
#define WQE_STL_F_SNI_SPLIT_ENABLED      (1u << 2)
#define WQE_STL_F_FAKE_TTL_ENABLED       (1u << 14)   /* ← قبلاً 1u<<1 بود */
#define WQE_STL_F_CORRUPT_ENABLED        (1u << 3)
#define WQE_STL_F_OVERLAP_ENABLED        (1u << 4)
#define WQE_STL_F_WIN_MANIP_ENABLED      (1u << 5)
#define WQE_STL_F_IPID_RANDOM            (1u << 6)
#define WQE_STL_F_IPID_ZERO              (1u << 7)
#define WQE_STL_F_TS_PERTURB             (1u << 8)
#define WQE_STL_F_DSCP_WASH              (1u << 9)
#define WQE_STL_F_MSS_CLAMP              (1u << 10)
#define WQE_STL_F_AGGRESSIVE             (1u << 11)
#define WQE_STL_F_COMBO                  (1u << 12)
#define WQE_STL_F_PER_FLOW               (1u << 13)

/* ─── Aliases: نام‌های قدیمی که .c استفاده می‌کند ─── */
#define WQE_STEALTH_F_INITIALIZED        WQE_STL_F_INITIALIZED
#define WQE_STEALTH_F_REORDER_ENABLED    WQE_STL_F_REORDER_ENABLED
#define WQE_STEALTH_F_SNI_SPLIT_ENABLED  WQE_STL_F_SNI_SPLIT_ENABLED
#define WQE_STEALTH_F_FAKE_TTL_ENABLED   WQE_STL_F_FAKE_TTL_ENABLED
#define WQE_STEALTH_F_CORRUPT_ENABLED    WQE_STL_F_CORRUPT_ENABLED
#define WQE_STEALTH_F_OVERLAP_ENABLED    WQE_STL_F_OVERLAP_ENABLED
#define WQE_STEALTH_F_WIN_MANIP_ENABLED  WQE_STL_F_WIN_MANIP_ENABLED
#define WQE_STEALTH_F_IPID_RANDOM        WQE_STL_F_IPID_RANDOM
#define WQE_STEALTH_F_IPID_ZERO          WQE_STL_F_IPID_ZERO
#define WQE_STEALTH_F_TS_PERTURB         WQE_STL_F_TS_PERTURB
#define WQE_STEALTH_F_DSCP_WASH          WQE_STL_F_DSCP_WASH
#define WQE_STEALTH_F_MSS_CLAMP          WQE_STL_F_MSS_CLAMP
#define WQE_STEALTH_F_AGGRESSIVE         WQE_STL_F_AGGRESSIVE
#define WQE_STEALTH_F_COMBO              WQE_STL_F_COMBO
#define WQE_STEALTH_F_PER_FLOW           WQE_STL_F_PER_FLOW

/* ─── Status codes ─── */
#define WQE_STL_RC_OK                    0
#define WQE_STL_RC_NOOP                  1
#define WQE_STL_RC_APPLIED               2
#define WQE_STL_RC_SPLIT                 3
#define WQE_STL_RC_DUPLICATED            4
#define WQE_STL_RC_ERR                  -1

/* ─── Reason codes for decisions ─── */
#define WQE_STL_REASON_OFF               0
#define WQE_STL_REASON_PROBABILITY       1
#define WQE_STL_REASON_FIRST_PACKET      2
#define WQE_STL_REASON_HANDSHAKE         3
#define WQE_STL_REASON_PER_FLOW          4
#define WQE_STL_REASON_TARGET_PATTERN    5
#define WQE_STL_REASON_COMBO             6
#define WQE_STL_REASON_RAMP_UP           7

/* ─── Bounds ─── */
#define WQE_STL_MAX_CORRUPT_BYTES        64
#define WQE_STL_MAX_REORDER_PROB         100
#define WQE_STL_MAX_DECOY_COUNT          4
#define WQE_STL_MIN_SPLIT_OFFSET         8
#define WQE_STL_MAX_RAMP_MS              60000
#define WQE_STL_SNI_MIN_SPLIT            1
#define WQE_STL_SNI_MAX_SPLIT            100

/* NOTE: WQE_STEALTH_PROFILE typedef + WQE_STEALTH_PROFILE_* constants
 * (NONE/ANTI_DPI/ANTI_QOS/.../CUSTOM) now live in wqe_config.h,
 * because wqe_stealth.h includes wqe_config.h (the reverse include
 * would create a cycle). Don't redefine them here.
 */

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 2 — Stealth configuration
 * ═══════════════════════════════════════════════════════════════════════ */

typedef struct WQE_STEALTH_CFG_S {
    /* ─── Overall ─── */
    uint32_t  flags;
    uint8_t   enable;
    uint8_t   aggressive;
    uint8_t   profile_id;              /* user-defined profile */
    uint8_t   _pad0;

    /* ─── Reorder ─── */
    uint8_t   reorder_mode;            /* WQE_REORDER_* */
    uint8_t   _pad1[3];
    uint32_t  reorder_ms;              /* base delay */
    uint32_t  reorder_prob;            /* 0..100 */
    uint32_t  reorder_jitter_ms;
    uint32_t  reorder_max_queue;       /* max simultaneous delayed */
    uint32_t  reorder_burst_size;      /* packets per burst */
    uint32_t  reorder_ramp_ms;
    uint8_t   reorder_ramp_mode;       /* WQE_RAMP_* */

    /* ─── SNI split ─── */
    uint8_t   sni_split_mode;
    uint8_t   _pad2[3];
    uint32_t  sni_split_offset;        /* fixed offset */
    uint32_t  sni_split_prob;          /* 0..100 */
    uint32_t  sni_chunk_max;           /* max bytes per chunk */

    /* ─── Fake TTL ─── */
    uint8_t   fake_ttl_mode;
    uint8_t   fake_ttl_value;          /* value for decoy */
    uint8_t   _pad3[2];
    uint32_t  fake_ttl_prob;

    /* ─── Corruption ─── */
    uint8_t   corrupt_mode;
    uint8_t   _pad4[3];
    uint32_t  corrupt_prob;            /* 0..100 */
    uint32_t  corrupt_bytes;           /* N bytes */
    uint32_t  corrupt_offset_min;
    uint32_t  corrupt_offset_max;

    /* ─── Overlap ─── */
    uint8_t   overlap_mode;
    uint8_t   _pad5[3];
    uint32_t  overlap_prob;
    uint32_t  overlap_extra_bytes;

    /* ─── Window manipulation ─── */
    uint32_t  win_size_override;       /* 0 = off */
    uint32_t  win_size_jitter;
    uint32_t  win_size_prob;

    /* ─── IP-ID ─── */
    uint32_t  ipid_mode;               /* 0=off 1=rand 2=zero 3=seq */
    uint32_t  ipid_seq_start;

    /* ─── TCP timestamp perturbation ─── */
    uint32_t  ts_jitter_ms;
    uint32_t  ts_offset;

    /* ─── DSCP wash ─── */
    uint8_t   dscp_wash_mask;          /* bits to clear */

    /* ─── MSS clamp ─── */
    uint16_t  mss_clamp;

    /* ─── Probabilities ─── */
    uint32_t  global_prob;             /* overall probability */
} WQE_STEALTH_CFG;

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 3 — Stealth decision
 * ═══════════════════════════════════════════════════════════════════════ */

typedef struct WQE_STEALTH_DEC_S {
    /* ─── What to apply ─── */
    uint8_t   flags;                   /* bitmask of actions */
    uint8_t   reason;                  /* WQE_STL_REASON_* */
    uint8_t   rc;                      /* WQE_STL_RC_* */
    uint8_t   _pad0;

    /* ─── Reorder ─── */
    uint8_t   do_reorder;
    uint8_t   _pad1[3];
    uint32_t  reorder_delay_ms;

    /* ─── SNI split ─── */
    uint8_t   do_split;
    uint8_t   _pad2[3];
    uint32_t  split_at;                /* byte offset */

    /* ─── Fake TTL ─── */
    uint8_t   do_fake_ttl;
    uint8_t   fake_ttl;
    uint8_t   _pad3[2];

    /* ─── Corruption ─── */
    uint8_t   do_corrupt;
    uint8_t   corrupt_mode;
    uint8_t   _pad4[2];
    uint32_t  corrupt_offset;
    uint32_t  corrupt_bytes;
    uint8_t   corrupt_xor_mask;

    /* ─── Overlap ─── */
    uint8_t   do_overlap;
    uint8_t   overlap_mode;
    uint8_t   _pad5[2];

    /* ─── Window ─── */
    uint8_t   do_win_change;
    uint8_t   _pad6[3];
    uint16_t  new_window;

    /* ─── IP-ID ─── */
    uint8_t   do_ipid;
    uint8_t   ipid_mode;
    uint8_t   _pad7[2];
    uint16_t  new_ipid;

    /* ─── Timestamp ─── */
    uint8_t   do_ts_perturb;
    uint8_t   _pad8[3];
    uint32_t  ts_delta;

    /* ─── DSCP wash ─── */
    uint8_t   do_dscp_wash;
    uint8_t   _pad9[3];

    /* ─── MSS ─── */
    uint8_t   do_mss_clamp;
    uint8_t   _pad10[3];
    uint16_t  mss_value;

    /* ─── Frag drop ─── */          /* ← بلوک اضافه شد */
    uint8_t   frag_drop;
    uint8_t   _pad12[3];

    /* ─── Decoy packets ─── */
    uint8_t   decoy_count;
    uint8_t   _pad11[3];
    uint8_t   decoy_ttl[WQE_STL_MAX_DECOY_COUNT];

    /* ─── Meta ─── */
    WQE_TIME_MS applied_at_ms;
} WQE_STEALTH_DEC;

/* ─── Stealth action bits (for flags) ─── */
#define WQE_STL_ACT_REORDER              (1u << 0)
#define WQE_STL_ACT_SPLIT                (1u << 1)
#define WQE_STL_ACT_FAKE_TTL             (1u << 2)
#define WQE_STL_ACT_CORRUPT              (1u << 3)
#define WQE_STL_ACT_OVERLAP              (1u << 4)
#define WQE_STL_ACT_WIN_CHANGE           (1u << 5)
#define WQE_STL_ACT_IPID                 (1u << 6)
#define WQE_STL_ACT_TS_PERTURB           (1u << 7)
#define WQE_STL_ACT_DSCP_WASH            (1u << 8)
#define WQE_STL_ACT_MSS_CLAMP            (1u << 9)
#define WQE_STL_ACT_DECOY                (1u << 10)

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 4 — Stealth engine (opaque)
 * ═══════════════════════════════════════════════════════════════════════ */

typedef struct WQE_STEALTH_S WQE_STEALTH;

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 5 — Statistics
 * ═══════════════════════════════════════════════════════════════════════ */

typedef struct WQE_STEALTH_STATS_S {
    /* ─── Overall ─── */
    uint64_t  decisions;
    uint64_t  applied;
    uint64_t  noop;

    /* ─── Reorder ─── */
    uint64_t  reorder_requested;
    uint64_t  reorder_applied;
    uint64_t  reorder_skipped;
    uint32_t  reorder_queue_len;
    uint32_t  reorder_queue_peak;

    /* ─── SNI split ─── */
    uint64_t  sni_split_attempts;
    uint64_t  sni_split_applied;
    uint64_t  sni_split_missed;        /* packet didn't contain ClientHello */

    /* ─── Fake TTL ─── */
    uint64_t  fake_ttl_applied;
    uint64_t  fake_ttl_decoys_sent;

    /* ─── Corruption ─── */
    uint64_t  corrupt_applied;
    uint64_t  corrupt_bytes_total;

    /* ─── Overlap ─── */
    uint64_t  overlap_applied;

    /* ─── Window ─── */
    uint64_t  win_change_applied;

    /* ─── IP-ID ─── */
    uint64_t  ipid_applied;

    /* ─── Timestamp ─── */
    uint64_t  ts_perturb_applied;

    /* ─── DSCP wash ─── */
    uint64_t  dscp_wash_applied;

    /* ─── MSS ─── */
    uint64_t  mss_clamp_applied;

    /* ─── Ramp-up ─── */
    uint32_t  ramp_flows_active;
    uint32_t  ramp_flows_peak;
    uint32_t  ramp_avg_factor_x100;

    /* ─── Timing ─── */
    WQE_TIME_MS last_reorder_ms;
    WQE_TIME_MS last_split_ms;
    WQE_TIME_MS last_corrupt_ms;
    WQE_TIME_MS last_fake_ttl_ms;
} WQE_STEALTH_STATS;

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 6 — Lifecycle
 * ═══════════════════════════════════════════════════════════════════════ */

WQE_STATUS  WqeStealthInit(void);
VOID        WqeStealthShutdown(void);

/*
 * Create a stealth engine with config.
 */
WQE_STEALTH *WqeStealthCreate(const WQE_STEALTH_CFG *cfg);

VOID        WqeStealthDestroy(WQE_STEALTH *st);

/*
 * Reset (keep config).
 */
WQE_STATUS  WqeStealthReset(WQE_STEALTH *st);

/*
 * Reload configuration.
 */
WQE_STATUS  WqeStealthConfigure(WQE_STEALTH *st, const WQE_STEALTH_CFG *cfg);
WQE_STATUS  WqeStealthGetCfg(const WQE_STEALTH *st, WQE_STEALTH_CFG *out);

/*
 * Get the global stealth engine (default).
 */
WQE_STEALTH *WqeStealthGlobal(void);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 7 — Main API — decide
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * Decide what stealth action to apply to a packet.
 *
 *   st       : stealth engine (may be NULL → use global)
 *   flow     : flow (may be NULL for stateless)
 *   parsed   : parsed packet
 *   pkt_len  : packet length
 *   is_outbound : direction
 *   now_ms   : current time
 *   out      : decision result
 *
 * Returns WQE_STL_RC_*.
 *
 * This function does NOT modify the packet. Call WqeStealthApply
 * after deciding.
 */
WQE_STATUS  WqeStealthDecide(WQE_STEALTH *st, WQE_FLOW *flow,
                              const WQE_PARSED *parsed,
                              uint32_t pkt_len,
                              int is_outbound,
                              WQE_TIME_MS now_ms,
                              WQE_STEALTH_DEC *out);

/*
 * Apply the decision to a packet in-place.
 * May modify length for split/overlap.
 *
 *   dec      : decision (from WqeStealthDecide)
 *   pkt      : buffer
 *   len      : in/out length
 *   parsed   : parsed view (may be refreshed)
 *   out_extra_pkt : optional; for split/dup, second packet
 *   out_extra_len : length of second packet
 *   out_extra_cap : capacity of second buffer
 *
 * Returns WQE_OK on success.
 */
WQE_STATUS  WqeStealthApply(const WQE_STEALTH_DEC *dec,
                              uint8_t *pkt, uint32_t *len,
                              WQE_PARSED *parsed,
                              uint8_t *out_extra_pkt,
                              uint32_t out_extra_cap,
                              uint32_t *out_extra_len);

/*
 * Single-shot: decide + apply.
 */
WQE_STATUS  WqeStealthProcess(WQE_STEALTH *st, WQE_FLOW *flow,
                                uint8_t *pkt, uint32_t *len,
                                WQE_PARSED *parsed,
                                uint8_t *out_extra_pkt,
                                uint32_t out_extra_cap,
                                uint32_t *out_extra_len,
                                int is_outbound,
                                WQE_TIME_MS now_ms,
                                WQE_STEALTH_DEC *out_dec);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 8 — Reorder API
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * Compute reorder delay for a packet.
 *
 *   st       : stealth engine
 *   flow     : flow (for ramp-up)
 *   now_ms   : current time
 *
 * Returns delay_ms (0 = no reorder).
 */
uint32_t    WqeStealthReorderDelay(WQE_STEALTH *st, WQE_FLOW *flow,
                                     WQE_TIME_MS now_ms);

/*
 * Check if this packet should be reordered (probabilistic).
 */
int         WqeStealthShouldReorder(WQE_STEALTH *st, WQE_FLOW *flow);

/*
 * Get current ramp-up factor (0.0 to 1.0) for a flow.
 */
double      WqeStealthRampFactor(WQE_STEALTH *st, WQE_FLOW *flow,
                                   WQE_TIME_MS now_ms);

/*
 * Reset ramp-up for a flow (called on new flow).
 */
VOID        WqeStealthRampReset(WQE_STEALTH *st, WQE_FLOW *flow);

/*
 * Apply ramp factor to a base delay.
 */
uint32_t    WqeStealthApplyRamp(WQE_STEALTH *st, WQE_FLOW *flow,
                                  uint32_t base_delay_ms,
                                  WQE_TIME_MS now_ms);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 9 — SNI fragmentation
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * Check if a packet contains TLS ClientHello.
 */
int         WqeStealthIsClientHello(const uint8_t *pkt,
                                      const WQE_PARSED *parsed);

/*
 * Find SNI offset in a TLS ClientHello.
 * Returns offset within packet, or 0 if not found.
 */
uint32_t    WqeStealthFindSniOffset(const uint8_t *pkt,
                                      const WQE_PARSED *parsed,
                                      uint32_t *out_sni_len);

/*
 * Compute split offset for SNI fragmentation.
 *
 *   mode       : WQE_SNI_SPLIT_*
 *   fixed_off  : for FIXED mode
 *   pkt_len    : packet length
 *   sni_off    : SNI offset (from FindSniOffset)
 *
 * Returns offset or 0.
 */
uint32_t    WqeStealthComputeSplitOffset(uint8_t mode,
                                           uint32_t fixed_off,
                                           uint32_t pkt_len,
                                           uint32_t sni_off);

/*
 * Split a TLS ClientHello into two TCP segments.
 * Writes second segment to out_extra_pkt.
 *
 * Returns WQE_OK or error.
 */
WQE_STATUS  WqeStealthSplitClientHello(uint8_t *pkt, uint32_t *len,
                                         const WQE_PARSED *parsed,
                                         uint32_t split_at,
                                         uint8_t *out_extra_pkt,
                                         uint32_t out_extra_cap,
                                         uint32_t *out_extra_len);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 10 — Fake TTL / decoy
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * Generate a decoy packet (copy of pkt with TTL set to fake).
 * The decoy should be sent, then the real packet with normal TTL.
 *
 * Writes decoy to out_decoy_pkt.
 */
WQE_STATUS  WqeStealthMakeDecoy(const uint8_t *pkt, uint32_t pkt_len,
                                  const WQE_PARSED *parsed,
                                  uint8_t fake_ttl,
                                  uint8_t *out_decoy_pkt,
                                  uint32_t out_cap,
                                  uint32_t *out_len);

/*
 * Same as WqeStealthMakeDecoy but for TCP SYN (fake handshake).
 */
WQE_STATUS  WqeStealthMakeFakeSyn(const uint8_t *pkt, uint32_t pkt_len,
                                    const WQE_PARSED *parsed,
                                    uint8_t fake_ttl,
                                    uint8_t *out_pkt,
                                    uint32_t out_cap,
                                    uint32_t *out_len);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 11 — Corruption
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * Corrupt N bytes at a random offset within payload.
 * Checksums are updated so the packet remains valid at L3/L4.
 *
 *   mode : WQE_CORRUPT_*
 *   offset_min, offset_max : range within payload
 *   n_bytes : number of bytes to corrupt
 */
WQE_STATUS  WqeStealthCorrupt(uint8_t *pkt, uint32_t pkt_len,
                                const WQE_PARSED *parsed,
                                uint8_t mode,
                                uint32_t offset_min,
                                uint32_t offset_max,
                                uint32_t n_bytes,
                                WQE_TIME_MS now_ms);

/*
 * Corrupt a single bit (bit flip).
 */
WQE_STATUS  WqeStealthCorruptBit(uint8_t *pkt, uint32_t pkt_len,
                                   const WQE_PARSED *parsed,
                                   uint32_t offset);

/*
 * Corrupt a range with a specific XOR mask.
 */
WQE_STATUS  WqeStealthCorruptRange(uint8_t *pkt, uint32_t pkt_len,
                                     const WQE_PARSED *parsed,
                                     uint32_t offset, uint32_t n_bytes,
                                     uint8_t xor_mask);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 12 — Overlap / duplicate with modifications
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * Create an overlapping duplicate: same packet but with one byte changed.
 * Both are sent; the first may be dropped by middleboxes.
 */
WQE_STATUS  WqeStealthOverlapDup(const uint8_t *pkt, uint32_t pkt_len,
                                   const WQE_PARSED *parsed,
                                   uint32_t extra_bytes,
                                   uint8_t *out_extra_pkt,
                                   uint32_t out_cap,
                                   uint32_t *out_extra_len);

/*
 * Trim packet to shorter length before sending original.
 * The receiver will drop the first short one.
 */
WQE_STATUS  WqeStealthOverlapTrim(uint8_t *pkt, uint32_t *pkt_len,
                                    const WQE_PARSED *parsed,
                                    uint32_t new_len);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 13 — Window / IP-ID / TS manipulation
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * Override TCP window size.
 */
WQE_STATUS  WqeStealthSetWindow(uint8_t *pkt, uint32_t pkt_len,
                                  const WQE_PARSED *parsed,
                                  uint16_t new_window);

/*
 * Perturb TCP timestamp option (add delta, keeping it monotonic).
 */
WQE_STATUS  WqeStealthPerturbTs(uint8_t *pkt, uint32_t pkt_len,
                                  const WQE_PARSED *parsed,
                                  int32_t delta);

/*
 * Randomize / zero IP-ID.
 */
WQE_STATUS  WqeStealthSetIpId(uint8_t *pkt, uint32_t pkt_len,
                                const WQE_PARSED *parsed,
                                uint16_t new_id);

/*
 * Wash DSCP bits (clear or set to specific value).
 */
WQE_STATUS  WqeStealthWashDscp(uint8_t *pkt, uint32_t pkt_len,
                                 const WQE_PARSED *parsed,
                                 uint8_t mask);

/*
 * Clamp MSS in TCP SYN.
 */
WQE_STATUS  WqeStealthClampMss(uint8_t *pkt, uint32_t pkt_len,
                                 const WQE_PARSED *parsed,
                                 uint16_t new_mss);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 14 — Frag drop / ghost fragment
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * Convert packet into a "ghost fragment": keep IP header + first N bytes
 * of L4, set MF flag, set offset = 0. The receiver will wait for the rest
 * of the fragments (which never come).
 *
 * Used for silently dropping a flow.
 */
WQE_STATUS  WqeStealthGhostFragment(uint8_t *pkt, uint32_t *pkt_len,
                                      const WQE_PARSED *parsed,
                                      uint32_t keep_l4_bytes);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 15 — Flow integration
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * Called when a flow is created (to init ramp-up timer).
 */
VOID        WqeStealthOnFlowCreate(WQE_STEALTH *st, WQE_FLOW *flow);

/*
 * Called when a flow expires.
 */
VOID        WqeStealthOnFlowDestroy(WQE_STEALTH *st, WQE_FLOW *flow);

/*
 * Check if stealth has already been applied to this flow's handshake.
 * Only handshake-based techniques should apply once per flow.
 */
int         WqeStealthHandshakeDone(WQE_STEALTH *st, WQE_FLOW *flow);

/*
 * Mark handshake as done.
 */
VOID        WqeStealthMarkHandshakeDone(WQE_STEALTH *st, WQE_FLOW *flow);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 16 — Runtime configuration
 * ═══════════════════════════════════════════════════════════════════════ */

WQE_STATUS  WqeStealthSetFlag(WQE_STEALTH *st, uint32_t flag, int enable);
WQE_STATUS  WqeStealthSetReorder(WQE_STEALTH *st, uint32_t ms,
                                   uint32_t prob);
WQE_STATUS  WqeStealthSetSniSplit(WQE_STEALTH *st, uint8_t mode,
                                    uint32_t offset);
WQE_STATUS  WqeStealthSetCorrupt(WQE_STEALTH *st, uint32_t prob,
                                   uint32_t bytes);
WQE_STATUS  WqeStealthSetFakeTtl(WQE_STEALTH *st, uint8_t value,
                                   uint32_t prob);
WQE_STATUS  WqeStealthSetWindowOverride(WQE_STEALTH *st, uint32_t win);
WQE_STATUS  WqeStealthSetMssClamp(WQE_STEALTH *st, uint16_t mss);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 17 — Statistics
 * ═══════════════════════════════════════════════════════════════════════ */

VOID        WqeStealthGetStats(WQE_STEALTH *st, WQE_STEALTH_STATS *out);
VOID        WqeStealthResetStats(WQE_STEALTH *st);

/*
 * Global stats (all engines).
 */
typedef struct WQE_STEALTH_GLOBAL_STATS_S {
    uint32_t  engines_live;
    uint64_t  total_applied;
    uint64_t  total_reorder;
    uint64_t  total_split;
    uint64_t  total_corrupt;
    uint64_t  total_fake_ttl;
} WQE_STEALTH_GLOBAL_STATS;

VOID        WqeStealthGetGlobalStats(WQE_STEALTH_GLOBAL_STATS *out);
VOID        WqeStealthResetGlobalStats(VOID);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 18 — Presets
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * Anti-DPI preset: SNI split + fake TTL + overlap.
 */
WQE_STATUS  WqeStealthPresetAntiDpi(WQE_STEALTH_CFG *out);

/*
 * Anti-QoS preset: reorder with ramp-up.
 */
WQE_STATUS  WqeStealthPresetAntiQos(WQE_STEALTH_CFG *out);

/*
 * Silent kill preset: ghost fragment + corrupt.
 */
WQE_STATUS  WqeStealthPresetSilentKill(WQE_STEALTH_CFG *out);

/*
 * Stealth gaming preset: minimal perturbation.
 */
WQE_STATUS  WqeStealthPresetGaming(WQE_STEALTH_CFG *out);

/*
 * Balanced preset.
 */
WQE_STATUS  WqeStealthPresetBalanced(WQE_STEALTH_CFG *out);

/*
 * Aggressive preset (max evasion).
 */
WQE_STATUS  WqeStealthPresetAggressive(WQE_STEALTH_CFG *out);

/*
 * Fill default config.
 */
VOID        WqeStealthDefaultCfg(WQE_STEALTH_CFG *out);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 19 — Debug
 * ═══════════════════════════════════════════════════════════════════════ */

VOID        WqeStealthDumpState(WQE_STEALTH *st, WQE_LOG_LEVEL level);
VOID        WqeStealthDumpCfg(const WQE_STEALTH_CFG *cfg,
                                WQE_LOG_LEVEL level);
VOID        WqeStealthDumpDecision(const WQE_STEALTH_DEC *dec,
                                     WQE_LOG_LEVEL level);

WQE_STATUS  WqeStealthStatsToJson(const WQE_STEALTH_STATS *s,
                                    char *buf, uint32_t buf_sz);
WQE_STATUS  WqeStealthStateToJson(WQE_STEALTH *st, char *buf,
                                    uint32_t buf_sz);
WQE_STATUS  WqeStealthDecisionToJson(const WQE_STEALTH_DEC *d,
                                       char *buf, uint32_t buf_sz);

/*
 * Explain what stealth actions would be applied to a hypothetical packet.
 */
WQE_STATUS  WqeStealthExplain(WQE_STEALTH *st, WQE_FLOW *flow,
                                const WQE_PARSED *parsed,
                                uint32_t pkt_len,
                                char *buf, uint32_t buf_sz);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 20 — Inline helpers
 * ═══════════════════════════════════════════════════════════════════════ */

WQE_INLINE int wqe_stealth_dec_any(const WQE_STEALTH_DEC *d) {
    return d->flags != 0;
}

WQE_INLINE int wqe_stealth_dec_has_reorder(const WQE_STEALTH_DEC *d) {
    return d->do_reorder;
}

WQE_INLINE int wqe_stealth_dec_has_split(const WQE_STEALTH_DEC *d) {
    return d->do_split;
}

WQE_INLINE int wqe_stealth_dec_has_corrupt(const WQE_STEALTH_DEC *d) {
    return d->do_corrupt;
}

WQE_INLINE int wqe_stealth_dec_has_fake_ttl(const WQE_STEALTH_DEC *d) {
    return d->do_fake_ttl;
}

WQE_INLINE int wqe_stealth_dec_has_extra_pkt(const WQE_STEALTH_DEC *d) {
    return d->do_split || d->do_overlap || d->decoy_count > 0;
}

WQE_INLINE void wqe_stealth_dec_init(WQE_STEALTH_DEC *d) {
    memset(d, 0, sizeof(*d));
}

WQE_INLINE int wqe_stealth_rc_ok(int rc) {
    return rc == WQE_STL_RC_OK
        || rc == WQE_STL_RC_APPLIED
        || rc == WQE_STL_RC_SPLIT
        || rc == WQE_STL_RC_DUPLICATED
        || rc == WQE_STL_RC_NOOP;
}

WQE_INLINE int wqe_stealth_should_apply(uint32_t prob_0_100) {
    if (prob_0_100 == 0) return 0;
    if (prob_0_100 >= 100) return 1;
    /* Use WqeRandRange (defined in wqe_util.h) instead of libc rand().
     * This avoids C2375 'rand: redefinition; different linkage' — the
     * old rand() call created an implicit int() declaration here that
     * later clashed with the stdlib.h prototype. */
    return (WqeRandRange(99) < (int32_t)prob_0_100) ? 1 : 0;
}

WQE_INLINE int wqe_stealth_mode_valid(uint8_t mode) {
    return mode <= WQE_STL_MODE_WIN_SCRUB;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 21 — Registry
 * ═══════════════════════════════════════════════════════════════════════ */

WQE_STATUS  WqeStealthRegistryAdd(WQE_STEALTH *st);
VOID        WqeStealthRegistryRemove(WQE_STEALTH *st);

typedef int (*WQE_STEALTH_ITER_FN)(WQE_STEALTH *st, void *user);
uint32_t    WqeStealthRegistryIterate(WQE_STEALTH_ITER_FN fn, void *user);
uint32_t    WqeStealthRegistryCount(VOID);

/* ═══════════════════════════════════════════════════════════════════════
 *  End of wqe_stealth.h
 * ═══════════════════════════════════════════════════════════════════════ */

#endif /* WQE_STEALTH_H */