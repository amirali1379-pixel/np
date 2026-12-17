/* ═══════════════════════════════════════════════════════════════════════
 *  wqe_classify.c
 *
 *  QoS Engine — Multi-signal classifier implementation.
 *
 *  STANDALONE: وابسته به wqe_classify.h, wqe_score.h, wqe_features.h,
 *              wqe_dpi.h, wqe_periodicity.h, wqe_util.h, wqe_types.h.
 *
 *  نقاط اتصال به برنامه اصلی (یادداشت):
 *      - WqeClassifyInit: از WqeCoreInit
 *      - WqeClassify: از hot path بعد از WqeFeatExtract
 *      - WqeClassifyAddOverride: از config loader
 *      - WqeClsStateAttach: از WqeFlowGet (lazy)
 *      - WqeProfilesOnClassified: از auto-switch در WqeCoreTick
 *
 *  Copyright (c) 2024-2025
 *  SPDX-License-Identifier: MIT
 * ═══════════════════════════════════════════════════════════════════════ */

#include "wqe_classify.h"
#include "wqe_score.h"
#include "wqe_features.h"
#include "wqe_dpi.h"
#include "wqe_periodicity.h"
#include "wqe_flow.h"
#include "wqe_util.h"
#include "wqe_types.h"

#include <string.h>
#include <math.h>

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 1 — Internal state
 * ═══════════════════════════════════════════════════════════════════════ */

typedef struct CLS_GLOBAL_S {
    CRITICAL_SECTION  lock;
    volatile LONG     initialized;
    WQE_CLS_OPTS      opts;

    /* Stats */
    volatile LONG64   evaluations;
    volatile LONG64   high_conf;
    volatile LONG64   med_conf;
    volatile LONG64   low_conf;
    volatile LONG64   unknown_tail;
    volatile LONG64   hysteresis_held;
    volatile LONG64   rule_overrides;
    volatile LONG64   dpi_hits;
    volatile LONG64   score_wins;
    volatile LONG64   period_wins;
    volatile LONG64   crossflow_wins;
    volatile LONG64   ml_wins;
    volatile LONG64   fallback_used;
    volatile LONG64   history_agrees;
    volatile LONG64   history_conflicts;
    volatile LONG64   per_class_count[WQE_MAX_CLASSES];
    volatile LONG     states_live;
    volatile LONG     states_peak;
} CLS_GLOBAL;

static CLS_GLOBAL g_cls = { 0 };

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 2 — Override rules
 * ═══════════════════════════════════════════════════════════════════════ */

#define CLS_MAX_OVERRIDES  64
#define CLS_OVERRIDE_KIND_LEN 16
#define CLS_OVERRIDE_PATTERN_LEN 128

typedef struct OVERRIDE_S {
    char             kind[CLS_OVERRIDE_KIND_LEN];   /* "sni", "ja3", ... */
    char             pattern[CLS_OVERRIDE_PATTERN_LEN];
    WQE_CLASS        cls;
    double           confidence;
    int              active;
} OVERRIDE;

typedef struct OVERRIDE_TABLE_S {
    CRITICAL_SECTION  lock;
    OVERRIDE         *items;
    uint32_t          count;
    uint32_t          capacity;
    int               initialized;
} OVERRIDE_TABLE;

static OVERRIDE_TABLE g_ovr = { 0 };

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 3 — Class name table
 * ═══════════════════════════════════════════════════════════════════════ */

static const char *g_class_names[WQE_MAX_CLASSES] = {
    "unknown", "game", "voip", "stream", "update",
    "browsing", "bulk", "dns", "interactive", "scavenger",
    "control", "background", "mail", "p2p", "malware", "custom"
};

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 4 — Per-flow classifier state (opaque)
 * ═══════════════════════════════════════════════════════════════════════ */

struct WQE_CLS_STATE_S {
    /* ─── History ring ─── */
    WQE_CLS_HIST_ENTRY history[WQE_CLS_HISTORY_LEN];
    uint32_t           history_head;
    uint32_t           history_count;

    /* ─── Last decision ─── */
    WQE_CLASS          last_cls;
    uint16_t           last_conf_permille;
    WQE_TIME_MS        last_change_ms;

    /* ─── Cached result ─── */
    WQE_CLS_RESULT     cached;
    WQE_TIME_MS        cached_at_ms;
    uint32_t           cached_version;
    uint32_t           version;

    /* ─── Counters ─── */
    uint32_t           evaluations;
    uint32_t           forced_count;
    uint32_t           held_count;
};

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 5 — Utility functions
 * ═══════════════════════════════════════════════════════════════════════ */

const char *WqeClassName(WQE_CLASS cls) {
    if ((uint32_t)cls >= WQE_MAX_CLASSES) return "unknown";
    return g_class_names[(uint32_t)cls];
}

WQE_CLASS WqeClassFromName(const char *name) {
    if (!name || !name[0]) return WQE_CLASS_UNKNOWN;
    for (uint32_t i = 0; i < WQE_MAX_CLASSES; i++) {
        if (WqeStrCaseCmp(name, g_class_names[i]) == 0) {
            return (WQE_CLASS)i;
        }
    }
    return WQE_CLASS_UNKNOWN;
}

VOID WqeClsMethodMaskToString(uint32_t mask, char *buf, uint32_t buf_sz) {
    uint32_t pos = 0;
    int first = 1;
    if (!buf || buf_sz == 0) return;
    buf[0] = 0;

    static const struct {
        uint32_t    bit;
        const char *name;
    } bits[] = {
        { WQE_CM_RULE_OVERRIDE, "override" },
        { WQE_CM_DPI_SNI,       "dpi_sni" },
        { WQE_CM_DPI_JA3,       "dpi_ja3" },
        { WQE_CM_DPI_DNS,       "dpi_dns" },
        { WQE_CM_HEURISTIC,     "heuristic" },
        { WQE_CM_SCORE,         "score" },
        { WQE_CM_PERIODICITY,   "period" },
        { WQE_CM_HISTORY,       "history" },
        { WQE_CM_CROSSFLOW,     "crossflow" },
        { WQE_CM_ML,            "ml" },
        { WQE_CM_VOTING,        "voting" },
        { WQE_CM_FALLBACK,      "fallback" },
        { 0, NULL }
    };

    for (uint32_t i = 0; bits[i].bit; i++) {
        if (!(mask & bits[i].bit)) continue;
        int n = _snprintf_s(buf + pos, buf_sz - pos, _TRUNCATE,
                             "%s%s", first ? "" : "|", bits[i].name);
        if (n < 0) break;
        pos += (uint32_t)n;
        first = 0;
    }
    if (first) WqeStrCopy(buf, buf_sz, "none");
}

double WqeClsComputeConfidence(double top1_score, double top2_score,
                                 double agreement)
{
    /* margin normalized */
    double max_score = (top1_score > top2_score)
                     ? top1_score : top2_score;
    if (max_score < 1e-9) return 0.0;

    double margin = (top1_score - top2_score) / max_score;
    if (margin < 0.0) margin = 0.0;
    if (margin > 1.0) margin = 1.0;

    /* sigmoid on margin with center 0.15, slope 8 */
    double m_conf = 1.0 / (1.0 + exp(-8.0 * (margin - 0.15)));

    /* combine with agreement */
    double conf = 0.6 * m_conf + 0.4 * agreement;
    if (conf < 0.0) conf = 0.0;
    if (conf > 1.0) conf = 1.0;
    return conf;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 6 — Lifecycle
 * ═══════════════════════════════════════════════════════════════════════ */

static void opts_reset(WQE_CLS_OPTS *o) {
    memset(o, 0, sizeof(*o));
    o->min_confidence_permille = WQE_CLS_CONF_MIN_ACCEPT;
    o->margin_permille = WQE_CLS_MARGIN_MIN * 1000;
    o->hysteresis_ms = WQE_CLS_HYSTERESIS_MS;
    o->top_k = WQE_CLS_DEFAULT_TOPK;

    o->enable_score = 1;
    o->enable_dpi = 1;
    o->enable_periodicity = 1;
    o->enable_heuristic = 1;
    o->enable_history = 1;
    o->enable_crossflow = 1;
    o->enable_ml = 0;
    o->enable_voting = 1;

    o->weight_score = WQE_VOTE_W_SCORE;
    o->weight_dpi = WQE_VOTE_W_DPI;
    o->weight_periodicity = WQE_VOTE_W_PERIODICITY;
    o->weight_heuristic = WQE_VOTE_W_HEURISTIC;
    o->weight_history = WQE_VOTE_W_HISTORY;
    o->weight_crossflow = WQE_VOTE_W_CROSSFLOW;

    o->fallback_class = WQE_CLASS_UNKNOWN;
    o->fallback_confidence = 0.0;

    o->hold_on_low_confidence = 1;
    o->recheck_ms = 1000;
    o->history_len = WQE_CLS_HISTORY_LEN;
}

WQE_STATUS WqeClassifyInit(void) {
    if (InterlockedCompareExchange(&g_cls.initialized, 0, 0)) {
        return WQE_OK;
    }
    memset(&g_cls, 0, sizeof(g_cls));
    InitializeCriticalSection(&g_cls.lock);
    opts_reset(&g_cls.opts);
    InterlockedExchange(&g_cls.initialized, 1);

    WqeLog(WQE_LOG_INFO, "Classifier initialized");
    return WQE_OK;
}

VOID WqeClassifyShutdown(void) {
    if (!InterlockedCompareExchange(&g_cls.initialized, 0, 0)) return;

    /* Free override table */
    if (g_ovr.initialized) {
        EnterCriticalSection(&g_ovr.lock);
        if (g_ovr.items) {
            WqeFree(g_ovr.items);
            g_ovr.items = NULL;
        }
        g_ovr.count = 0;
        g_ovr.capacity = 0;
        LeaveCriticalSection(&g_ovr.lock);
        DeleteCriticalSection(&g_ovr.lock);
        g_ovr.initialized = 0;
    }

    DeleteCriticalSection(&g_cls.lock);
    InterlockedExchange(&g_cls.initialized, 0);
    WqeLog(WQE_LOG_INFO, "Classifier shutdown");
}

WQE_STATUS WqeClassifySetOpts(const WQE_CLS_OPTS *opts) {
    if (!opts) return WQE_ERR_PARAM;
    if (!InterlockedCompareExchange(&g_cls.initialized, 0, 0)) {
        WqeClassifyInit();
    }
    EnterCriticalSection(&g_cls.lock);
    g_cls.opts = *opts;
    LeaveCriticalSection(&g_cls.lock);
    return WQE_OK;
}

WQE_STATUS WqeClassifyGetOpts(WQE_CLS_OPTS *out) {
    if (!out) return WQE_ERR_PARAM;
    if (!InterlockedCompareExchange(&g_cls.initialized, 0, 0)) {
        WqeClassifyInit();
    }
    EnterCriticalSection(&g_cls.lock);
    *out = g_cls.opts;
    LeaveCriticalSection(&g_cls.lock);
    return WQE_OK;
}

WQE_STATUS WqeClassifyResetOpts(void) {
    if (!InterlockedCompareExchange(&g_cls.initialized, 0, 0)) {
        WqeClassifyInit();
    }
    EnterCriticalSection(&g_cls.lock);
    opts_reset(&g_cls.opts);
    LeaveCriticalSection(&g_cls.lock);
    return WQE_OK;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 7 — Per-flow state
 * ═══════════════════════════════════════════════════════════════════════ */

WQE_CLS_STATE *WqeClsStateCreate(void) {
    WQE_CLS_STATE *st = (WQE_CLS_STATE *)WqeAllocZero(
                          sizeof(WQE_CLS_STATE));
    if (!st) return NULL;

    WqeClsStateReset(st);

    LONG live = InterlockedIncrement(&g_cls.states_live);
    LONG peak = InterlockedCompareExchange(&g_cls.states_peak, 0, 0);
    while (live > peak) {
        LONG prev = InterlockedCompareExchange(&g_cls.states_peak,
                                                live, peak);
        if (prev == peak) break;
        peak = prev;
    }
    return st;
}

VOID WqeClsStateDestroy(WQE_CLS_STATE *st) {
    if (!st) return;
    WqeFree(st);
    InterlockedDecrement(&g_cls.states_live);
}

VOID WqeClsStateReset(WQE_CLS_STATE *st) {
    if (!st) return;
    memset(st->history, 0, sizeof(st->history));
    st->history_head = 0;
    st->history_count = 0;
    st->last_cls = WQE_CLASS_UNKNOWN;
    st->last_conf_permille = 0;
    st->last_change_ms = 0;
    memset(&st->cached, 0, sizeof(st->cached));
    st->cached_at_ms = 0;
    st->cached_version = 0;
    st->version = 0;
    st->evaluations = 0;
    st->forced_count = 0;
    st->held_count = 0;
}

WQE_STATUS WqeClsStateAttach(WQE_FLOW *flow) {
    if (!flow) return WQE_ERR_PARAM;
    if (flow->cls_state) return WQE_OK;

    WQE_CLS_STATE *st = WqeClsStateCreate();
    if (!st) return WQE_ERR_NOMEM;
    flow->cls_state = st;
    return WQE_OK;
}

VOID WqeClsStateDetach(WQE_FLOW *flow) {
    if (!flow) return;
    if (flow->cls_state) {
        WqeClsStateDestroy(flow->cls_state);
        flow->cls_state = NULL;
    }
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 8 — Method: DPI (SNI / JA3 / DNS)
 * ═══════════════════════════════════════════════════════════════════════ */

/* Map SNI category to class */
static WQE_CLASS sni_cat_to_class(WQE_SNI_CATEGORY cat) {
    switch (cat) {
    case WQE_SNI_GAME:     return WQE_CLASS_GAME;
    case WQE_SNI_STREAM:   return WQE_CLASS_STREAM;
    case WQE_SNI_UPDATE:   return WQE_CLASS_UPDATE;
    case WQE_SNI_VOIP:     return WQE_CLASS_VOIP;
    case WQE_SNI_CDN:      return WQE_CLASS_BULK;
    case WQE_SNI_CLOUD:    return WQE_CLASS_BULK;
    case WQE_SNI_SOCIAL:   return WQE_CLASS_BROWSING;
    case WQE_SNI_NEWS:     return WQE_CLASS_BROWSING;
    case WQE_SNI_ADULT:    return WQE_CLASS_BROWSING;
    case WQE_SNI_ADS:      return WQE_CLASS_SCAVENGER;
    case WQE_SNI_BROWSING: return WQE_CLASS_BROWSING;
    case WQE_SNI_EMAIL:    return WQE_CLASS_BROWSING;
    case WQE_SNI_P2P:      return WQE_CLASS_BULK;
    case WQE_SNI_VPN:      return WQE_CLASS_BULK;
    case WQE_SNI_TOR:      return WQE_CLASS_BULK;
    default:               return WQE_CLASS_UNKNOWN;
    }
}

uint32_t WqeClsMethodDpi(const WQE_DPI_RESULT *dpi,
                           WQE_CLS_HINT *out, uint32_t max)
{
    uint32_t n = 0;
    if (!dpi || !out || max == 0) return 0;

    /* ─── SNI category (strongest) ─── */
    if (dpi->flags & WQE_DPI_F_CATEGORIZED) {
        WQE_CLASS c = sni_cat_to_class(dpi->sni_category);
        if (c != WQE_CLASS_UNKNOWN && n < max) {
            out[n].cls = c;
            out[n].confidence = 0.9;
            out[n].method = WQE_CM_DPI_SNI;
            _snprintf_s(out[n].reason, sizeof(out[n].reason),
                         _TRUNCATE, "sni_cat=%s",
                         WqeDpiCategoryName(dpi->sni_category));
            n++;
            InterlockedIncrement64(&g_cls.dpi_hits);
        }
    }

    /* ─── Specific DNS qname patterns → optional refinement ─── */
    if ((dpi->flags & WQE_DPI_F_DNS_QNAME) && n < max) {
        const char *q = dpi->dns_qname;

        /* ═══════════════════════════════════════════════════════════════
         * hintهای DNS-محور برای بازی حذف شدند.
         *
         * چرا: کلمه‌هایی مثل "riot" یا "valorant" باعث می‌شدند
         * api.steampowered.com (server list Rust) یا حتی دامنه‌های
         * ثالث که اتفاقی شامل این کلمات هستند، به game نگاشت شوند.
         * همچنین بازی‌های جدید که در این لیست نیستند (Rust!) هیچ
         * hintی نمی‌گرفتند. تشخیص بازی از روی behavior انجام می‌شود.
         *
         * فقط update/stream/voip نگه داشته می‌شوند چون این‌ها برای
         * demotion (نه promotion به fast-lane) استفاده می‌شوند و
         * false positive آن‌ها بی‌خطر است.
         * ═══════════════════════════════════════════════════════════════ */
        struct {
            const char *sub;
            WQE_CLASS   cls;
            double      conf;
        } rules[] = {
            { "update",   WQE_CLASS_UPDATE,   0.85 },
            { "windows",  WQE_CLASS_UPDATE,   0.75 },
            { "steam",    WQE_CLASS_UPDATE,   0.70 },
            { "twitch",   WQE_CLASS_STREAM,   0.85 },
            { "youtube",  WQE_CLASS_STREAM,   0.85 },
            { "netflix",  WQE_CLASS_STREAM,   0.85 },
            { "zoom",     WQE_CLASS_VOIP,     0.80 },
            { "discord",  WQE_CLASS_VOIP,     0.75 },
            { NULL, WQE_CLASS_UNKNOWN, 0.0 }
        };

        for (uint32_t i = 0; rules[i].sub && n < max; i++) {
            if (WqeStrCaseStr(q, rules[i].sub)) {
                out[n].cls = rules[i].cls;
                out[n].confidence = rules[i].conf;
                out[n].method = WQE_CM_DPI_DNS;
                _snprintf_s(out[n].reason, sizeof(out[n].reason),
                             _TRUNCATE, "dns~%s", rules[i].sub);
                n++;
                break;   /* first match wins */
            }
        }
    }

    return n;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 9 — Method: Heuristic (ports)
 * ═══════════════════════════════════════════════════════════════════════ */

uint32_t WqeClsMethodHeuristic(const WQE_FEATURE_VEC *vec,
                                 const WQE_PARSED *p,
                                 WQE_CLS_HINT *out, uint32_t max)
{
    uint32_t n = 0;

    if (!out || max == 0) return 0;

    uint32_t dst_port = 0;
    uint32_t proto = 0;

    if (p) {
        dst_port = p->view.dst_port;
        proto = p->view.proto;
    } else if (vec) {
        dst_port = (uint32_t)WqeFeatGet(vec, WQE_F_DSTPORT);
        proto = (uint32_t)WqeFeatGet(vec, WQE_F_PROTO);
    }

    /* ═══════════════════════════════════════════════════════════════
     * بلوک port_rules برای بازی حذف شد.
     *
     * دلیل: پورت سرور بازی ثابت نیست (Rust پیش‌فرض 28015، ولی
     * community سرورها هر پورتی می‌توانند باشند). hintهای پورت
     * باعث می‌شدند یا بازی اشتباهاً fast-lane شود (port 7000-8000
     * مثلاً) یا اصلاً تشخیص داده نشود (Rust 28015). تشخیص بازی
     * فقط رفتارمحور انجام می‌شود در WqeIsGamingBehavior و در
     * متدهای periodicity/score. اینجا هیچ قاعده بازی نیست.
     * ═══════════════════════════════════════════════════════════════ */

    /* ─── DNS (پورت 53 استاندارد واقعی است، نه hint) ─── */
    if (dst_port == 53 && n < max) {
        out[n].cls = WQE_CLASS_DNS;
        out[n].confidence = 0.95;
        out[n].method = WQE_CM_HEURISTIC;
        WqeStrCopy(out[n].reason, sizeof(out[n].reason), "port=53");
        return 1;
    }

    /* ─── DoT ─── */
    if (dst_port == 853 && n < max) {
        out[n].cls = WQE_CLASS_DNS;
        out[n].confidence = 0.9;
        out[n].method = WQE_CM_HEURISTIC;
        WqeStrCopy(out[n].reason, sizeof(out[n].reason), "port=853");
        return 1;
    }

    /* ─── SIP (استاندارد IETF، نه hint) ─── */
    if ((dst_port == 5060 || dst_port == 5061) && proto == 17 && n < max) {
        out[n].cls = WQE_CLASS_VOIP;
        out[n].confidence = 0.8;
        out[n].method = WQE_CM_HEURISTIC;
        WqeStrCopy(out[n].reason, sizeof(out[n].reason), "sip");
        n++;
    }

    return n;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 10 — Method: Periodicity
 * ═══════════════════════════════════════════════════════════════════════ */

uint32_t WqeClsMethodPeriodicity(const WQE_PERIOD_RESULT *pr,
                                   WQE_CLS_HINT *out, uint32_t max)
{
    uint32_t n = 0;
    if (!pr || !out || max == 0) return 0;

    if (!(pr->flags & WQE_PERIOD_F_READY)) return 0;
    if (pr->confidence < 0.4) return 0;

    double conf = pr->confidence;

    /* ─── Tick rate based hints ─── */
    if (pr->flags & WQE_PERIOD_F_KNOWN_TICK) {
        uint16_t hz = pr->matched_tick_hz;

        /* آستانه از 30 به 20 آمد چون Rust official روی 20Hz کار می‌کند.
         * بدون این تغییر، اولین و مهم‌ترین سیگنال بازی برای Rust از
         * دست می‌رفت. */
        if (hz >= 20 && hz <= 300) {
            /* Narrow-banded high-frequency tick rate → game/voip */
            if (n < max) {
                out[n].cls = WQE_CLASS_GAME;
                out[n].confidence = 0.75 + 0.2 * pr->periodicity;
                out[n].method = WQE_CM_PERIODICITY;
                _snprintf_s(out[n].reason, sizeof(out[n].reason),
                             _TRUNCATE, "tick=%uHz", hz);
                n++;
                InterlockedIncrement64(&g_cls.period_wins);
            }
            /* VOIP also has stable tick */
            if (pr->periodicity > 0.7 && n < max) {
                out[n].cls = WQE_CLASS_VOIP;
                out[n].confidence = 0.6;
                out[n].method = WQE_CM_PERIODICITY;
                WqeStrCopy(out[n].reason, sizeof(out[n].reason),
                            "high-periodicity");
                n++;
            }
        }
    }

    /* ─── Strong periodicity without known tick ─── */
    if (!(pr->flags & WQE_PERIOD_F_KNOWN_TICK) &&
        pr->periodicity >= 0.6 && conf >= 0.5 && n < max) {
        out[n].cls = WQE_CLASS_GAME;
        out[n].confidence = 0.6 * pr->periodicity;
        out[n].method = WQE_CM_PERIODICITY;
        _snprintf_s(out[n].reason, sizeof(out[n].reason),
                     _TRUNCATE, "periodic=%.2f", pr->periodicity);
        n++;
    }

    return n;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 11 — Method: Crossflow
 * ═══════════════════════════════════════════════════════════════════════ */

uint32_t WqeClsMethodCrossflow(const WQE_FEAT_CTX *ctx,
                                 WQE_CLS_HINT *out, uint32_t max)
{
    uint32_t n = 0;
    if (!ctx || !out || max == 0) return 0;

    /* ─── Many parallel streams to same dst → bulk/update ─── */
    if (ctx->parallel_streams >= 4) {
        if (n < max) {
            out[n].cls = WQE_CLASS_UPDATE;
            out[n].confidence = 0.55;
            out[n].method = WQE_CM_CROSSFLOW;
            _snprintf_s(out[n].reason, sizeof(out[n].reason),
                         _TRUNCATE, "par_streams=%u", ctx->parallel_streams);
            n++;
        }
    }

    /* ─── Many flows per host → bulk/update behavior ─── */
    if (ctx->flow_count_host >= 8) {
        if (n < max) {
            out[n].cls = WQE_CLASS_BULK;
            out[n].confidence = 0.5;
            out[n].method = WQE_CM_CROSSFLOW;
            _snprintf_s(out[n].reason, sizeof(out[n].reason),
                         _TRUNCATE, "flows_host=%u", ctx->flow_count_host);
            n++;
        }
    }

    /* ─── Very few flows, low bw → game ─── */
    if (ctx->flow_count_host <= 2 &&
        ctx->total_bps > 0 &&
        ctx->total_bps < 500000ULL) {
        if (n < max) {
            out[n].cls = WQE_CLASS_GAME;
            out[n].confidence = 0.45;
            out[n].method = WQE_CM_CROSSFLOW;
            WqeStrCopy(out[n].reason, sizeof(out[n].reason),
                        "few_flows_low_bw");
            n++;
        }
    }

    if (n > 0) InterlockedIncrement64(&g_cls.crossflow_wins);
    return n;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 12 — Method: Score
 * ═══════════════════════════════════════════════════════════════════════ */

uint32_t WqeClsMethodScore(const WQE_FEATURE_VEC *vec,
                             WQE_CLS_HINT *out, uint32_t max)
{
    WQE_CLASS        top_cls[4];
    WQE_SCORE_RESULT top_res[4];
    uint32_t n = 0;

    if (!vec || !out || max == 0) return 0;

    uint32_t k = WqeScoreTopK(vec, 4, top_cls, top_res);
    if (k == 0) return 0;

    for (uint32_t i = 0; i < k && n < max; i++) {
        /* Ignore unknown class */
        if (top_cls[i] == WQE_CLASS_UNKNOWN) continue;

        /* Skip if below threshold */
        if (!top_res[i].passed_threshold) continue;

        /* Only include top-1 or those close to it */
        if (i > 0 && top_res[i].normalized < top_res[0].normalized * 0.7) {
            continue;
        }

        out[n].cls = top_cls[i];
        out[n].confidence = top_res[i].confidence;
        out[n].method = WQE_CM_SCORE;
        _snprintf_s(out[n].reason, sizeof(out[n].reason),
                     _TRUNCATE, "score=%.1f conf=%.2f",
                     top_res[i].normalized, top_res[i].confidence);
        n++;
    }

    if (n > 0) InterlockedIncrement64(&g_cls.score_wins);
    return n;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 13 — Method: History
 * ═══════════════════════════════════════════════════════════════════════ */

uint32_t WqeClsMethodHistory(const WQE_CLS_STATE *st,
                               WQE_CLS_HINT *out, uint32_t max)
{
    if (!st || !out || max == 0) return 0;
    if (st->history_count < 2) return 0;

    /* Find mode of recent history */
    uint32_t counts[WQE_MAX_CLASSES] = { 0 };
    for (uint32_t i = 0; i < st->history_count; i++) {
        WQE_CLASS c = st->history[i].cls;
        if ((uint32_t)c < WQE_MAX_CLASSES) counts[c]++;
    }

    uint32_t best_cls = WQE_CLASS_UNKNOWN;
    uint32_t best_count = 0;
    for (uint32_t i = 0; i < WQE_MAX_CLASSES; i++) {
        if (counts[i] > best_count) {
            best_count = counts[i];
            best_cls = i;
        }
    }
    if (best_cls == WQE_CLASS_UNKNOWN || best_count < 2) return 0;

    out[0].cls = (WQE_CLASS)best_cls;
    out[0].confidence = (double)best_count /
                        (double)st->history_count * 0.7;
    out[0].method = WQE_CM_HISTORY;
    _snprintf_s(out[0].reason, sizeof(out[0].reason),
                 _TRUNCATE, "mode=%ux", best_count);
    return 1;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 14 — Method: ML (stub)
 * ═══════════════════════════════════════════════════════════════════════ */

uint32_t WqeClsMethodMl(const WQE_FEATURE_VEC *vec,
                          WQE_CLS_HINT *out, uint32_t max)
{
    (VOID)vec; (VOID)out; (VOID)max;
    /* Not implemented in this build */
    return 0;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 15 — Override check
 * ═══════════════════════════════════════════════════════════════════════ */

static int check_overrides(const WQE_MATCH_CTX *ctx_unused,
                             const WQE_DPI_RESULT *dpi,
                             WQE_CLS_HINT *out, uint32_t max)
{
    (VOID)ctx_unused;
    if (!g_ovr.initialized || !out || max == 0) return 0;
    if (!dpi) return 0;

    uint32_t n = 0;

    EnterCriticalSection(&g_ovr.lock);

    for (uint32_t i = 0; i < g_ovr.count && n < max; i++) {
        OVERRIDE *o = &g_ovr.items[i];
        if (!o->active) continue;

        const char *target = NULL;
        if (WqeStrCaseCmp(o->kind, "sni") == 0) {
            if (dpi->flags & WQE_DPI_F_SNI) target = dpi->sni;
        } else if (WqeStrCaseCmp(o->kind, "dns") == 0) {
            if (dpi->flags & WQE_DPI_F_DNS_QNAME) target = dpi->dns_qname;
        } else if (WqeStrCaseCmp(o->kind, "ja3") == 0) {
            if (dpi->flags & WQE_DPI_F_JA3) target = dpi->ja3_hash;
        } else if (WqeStrCaseCmp(o->kind, "cert_cn") == 0) {
            if (dpi->flags & WQE_DPI_F_CERT_CN) target = dpi->cert_cn;
        } else if (WqeStrCaseCmp(o->kind, "http_host") == 0) {
            if (dpi->flags & WQE_DPI_F_HTTP_HOST) target = dpi->http_host;
        }

        if (!target) continue;

        if (WqeWildcardMatchI(o->pattern, target)) {
            out[n].cls = o->cls;
            out[n].confidence = o->confidence;
            out[n].method = WQE_CM_RULE_OVERRIDE;
            _snprintf_s(out[n].reason, sizeof(out[n].reason),
                         _TRUNCATE, "%s~%s", o->kind, o->pattern);
            n++;
            InterlockedIncrement64(&g_cls.rule_overrides);
        }
    }

    LeaveCriticalSection(&g_ovr.lock);
    return (int)n;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 16 — Voting / ensemble
 * ═══════════════════════════════════════════════════════════════════════ */

double WqeClsAgreement(const WQE_CLS_HINT *hints, uint32_t count) {
    if (!hints || count == 0) return 0.0;
    if (count == 1) return 1.0;

    /* Find mode class */
    uint32_t class_count[WQE_MAX_CLASSES] = { 0 };
    for (uint32_t i = 0; i < count; i++) {
        if ((uint32_t)hints[i].cls < WQE_MAX_CLASSES) {
            class_count[hints[i].cls]++;
        }
    }
    uint32_t best = 0;
    for (uint32_t i = 0; i < WQE_MAX_CLASSES; i++) {
        if (class_count[i] > best) best = class_count[i];
    }
    return (double)best / (double)count;
}

/* Weight a method */
static double method_weight(uint32_t method, const WQE_CLS_OPTS *opts) {
    /* Find highest-priority bit */
    if (method & WQE_CM_RULE_OVERRIDE) return 5.0;   /* strongest */
    if (method & WQE_CM_DPI_SNI)       return opts->weight_dpi;
    if (method & WQE_CM_DPI_JA3)       return opts->weight_dpi * 0.9;
    if (method & WQE_CM_DPI_DNS)       return opts->weight_dpi * 0.8;
    if (method & WQE_CM_PERIODICITY)   return opts->weight_periodicity;
    if (method & WQE_CM_HEURISTIC)     return opts->weight_heuristic;
    if (method & WQE_CM_HISTORY)       return opts->weight_history;
    if (method & WQE_CM_CROSSFLOW)     return opts->weight_crossflow;
    if (method & WQE_CM_SCORE)         return opts->weight_score;
    if (method & WQE_CM_ML)            return 2.0;
    return 1.0;
}

WQE_STATUS WqeClsVote(const WQE_CLS_HINT *hints, uint32_t count,
                        const WQE_CLS_OPTS *opts,
                        WQE_CLS_RESULT *out)
{
    double   class_score[WQE_MAX_CLASSES] = { 0 };
    double   class_conf[WQE_MAX_CLASSES] = { 0 };
    uint32_t class_votes[WQE_MAX_CLASSES] = { 0 };
    uint32_t class_mask[WQE_MAX_CLASSES] = { 0 };
    char     class_reason[WQE_MAX_CLASSES][48];
    double   total_weight = 0.0;
    uint32_t method_mask = 0;

    if (!hints || !out || !opts) return WQE_ERR_PARAM;

    memset(out, 0, sizeof(*out));
    for (uint32_t i = 0; i < WQE_MAX_CLASSES; i++) {
        class_reason[i][0] = 0;
    }

    /* ─── Accumulate votes ─── */
    for (uint32_t i = 0; i < count; i++) {
        const WQE_CLS_HINT *h = &hints[i];
        if ((uint32_t)h->cls >= WQE_MAX_CLASSES) continue;
        if (h->confidence <= 0.0) continue;

        double w = method_weight(h->method, opts);
        double contrib = w * h->confidence;

        class_score[h->cls] += contrib;
        class_conf[h->cls] += h->confidence;
        class_votes[h->cls]++;
        class_mask[h->cls] |= h->method;
        total_weight += w;
        method_mask |= h->method;

        if (class_reason[h->cls][0] == 0) {
            WqeStrCopy(class_reason[h->cls],
                        sizeof(class_reason[h->cls]), h->reason);
        }
    }

    if (total_weight < 1e-9) {
        out->cls = opts->fallback_class;
        out->confidence = opts->fallback_confidence;
        out->method_mask = WQE_CM_FALLBACK;
        WqeStrCopy(out->reason, sizeof(out->reason), "no_votes");
        InterlockedIncrement64(&g_cls.fallback_used);
        return WQE_OK;
    }

    /* ─── Convert to final scores ─── */
    uint32_t n_scored = 0;
    for (uint32_t i = 0; i < WQE_MAX_CLASSES; i++) {
        if (class_votes[i] == 0) continue;
        WQE_CLASS_SCORE *s = &out->scores[n_scored];
        s->cls = (WQE_CLASS)i;
        s->score = (class_score[i] / total_weight) * 100.0;
        s->confidence = class_conf[i] / (double)class_votes[i];
        s->vote_count = class_votes[i];
        s->method_mask = class_mask[i];
        WqeStrCopy(s->top_reason, sizeof(s->top_reason),
                    class_reason[i]);
        n_scored++;
    }

    /* ─── Sort by score desc ─── */
    for (uint32_t i = 0; i < n_scored; i++) {
        for (uint32_t j = i + 1; j < n_scored; j++) {
            if (out->scores[j].score > out->scores[i].score) {
                WQE_CLASS_SCORE t = out->scores[i];
                out->scores[i] = out->scores[j];
                out->scores[j] = t;
            }
        }
    }

    out->class_count = n_scored;
    out->method_mask = method_mask;

    if (n_scored == 0) {
        out->cls = opts->fallback_class;
        out->confidence = opts->fallback_confidence;
        WqeStrCopy(out->reason, sizeof(out->reason), "empty");
        return WQE_OK;
    }

    /* ─── Top choice ─── */
    out->cls = out->scores[0].cls;
    double top1 = out->scores[0].score;
    double top2 = (n_scored >= 2) ? out->scores[1].score : 0.0;
    double agreement = WqeClsAgreement(hints, count);

    out->agreement = agreement;
    out->top1_confidence = out->scores[0].confidence;
    out->top2_confidence = (n_scored >= 2) ? out->scores[1].confidence : 0.0;
    out->margin = top1 - top2;

    out->confidence = WqeClsComputeConfidence(top1, top2, agreement);

    /* Reason string */
    if (n_scored >= 2) {
        _snprintf_s(out->reason, sizeof(out->reason), _TRUNCATE,
                     "%s top (%.1f) vs %s (%.1f) conf=%.2f",
                     WqeClassName(out->cls), top1,
                     WqeClassName(out->scores[1].cls), top2,
                     out->confidence);
    } else {
        _snprintf_s(out->reason, sizeof(out->reason), _TRUNCATE,
                     "%s (%.1f) conf=%.2f",
                     WqeClassName(out->cls), top1, out->confidence);
    }

    /* ─── Flags ─── */
    if (out->confidence < 0.35) out->flags |= WQE_CF_LOW_CONFIDENCE;
    if (n_scored >= 2 && (top1 - top2) < 15.0) {
        out->flags |= WQE_CF_UNKNOWN_TAIL;
        InterlockedIncrement64(&g_cls.unknown_tail);
    }
    if (method_mask & WQE_CM_RULE_OVERRIDE) out->flags |= WQE_CF_RULE_FORCED;
    if (method_mask & WQE_CM_DPI_SNI) out->flags |= WQE_CF_DPI_STRONG;

    /* ─── Add hints to result ─── */
    for (uint32_t i = 0; i < count &&
                        i < WQE_CLS_MAX_HINTS; i++) {
        _snprintf_s(out->hints[out->hint_count],
                     sizeof(out->hints[0]), _TRUNCATE,
                     "%s:%s", WqeClassName(hints[i].cls),
                     hints[i].reason);
        out->hint_count++;
    }

    out->version = WQE_CLS_VERSION;
    out->decided_at_ms = wqe_now_ms();

    return WQE_OK;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 17 — Hysteresis
 * ═══════════════════════════════════════════════════════════════════════ */

WQE_STATUS WqeClsHysteresis(WQE_CLS_STATE *st, WQE_CLS_RESULT *result,
                              WQE_TIME_MS now_ms)
{
    WQE_CLS_OPTS opts;
    WQE_TIME_MS elapsed;

    if (!st || !result) return WQE_ERR_PARAM;

    WqeClassifyGetOpts(&opts);

    /* Only hold if we have a previous decision */
    if (st->last_cls == WQE_CLASS_UNKNOWN) {
        return WQE_OK;
    }

    /* Only hold if we changed recently */
    if (st->last_change_ms == 0) return WQE_OK;
    if (now_ms < st->last_change_ms) return WQE_OK;

    elapsed = now_ms - st->last_change_ms;
    if (elapsed >= opts.hysteresis_ms) return WQE_OK;

    /* New class different from held? */
    if (result->cls == st->last_cls) return WQE_OK;

    /* If new class is very strong, allow change */
    if (result->confidence >= 0.85 &&
        result->margin >= 30.0) {
        st->last_cls = result->cls;
        st->last_conf_permille = (uint16_t)(result->confidence * 1000.0);
        st->last_change_ms = now_ms;
        return WQE_OK;
    }

    /* Otherwise hold previous class */
    result->cls = st->last_cls;
    result->confidence = (double)st->last_conf_permille / 1000.0;
    result->flags |= WQE_CF_HYSTERESIS_HELD;

    InterlockedIncrement64(&g_cls.hysteresis_held);
    st->held_count++;

    return WQE_OK;
}

VOID WqeClsForce(WQE_CLS_STATE *st, WQE_CLASS cls) {
    if (!st) return;
    st->last_cls = cls;
    st->last_conf_permille = 1000;
    st->last_change_ms = wqe_now_ms();
    st->forced_count++;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 18 — History
 * ═══════════════════════════════════════════════════════════════════════ */

VOID WqeClsHistoryPush(WQE_CLS_STATE *st, WQE_CLASS cls,
                        uint16_t conf_permille, uint32_t method_mask,
                        WQE_TIME_MS now_ms)
{
    if (!st) return;

    WQE_CLS_HIST_ENTRY *e = &st->history[st->history_head];
    e->cls = cls;
    e->confidence_permille = conf_permille;
    e->when_ms = now_ms;
    e->method_mask = method_mask;

    st->history_head = (st->history_head + 1) % WQE_CLS_HISTORY_LEN;
    if (st->history_count < WQE_CLS_HISTORY_LEN) st->history_count++;
}

WQE_CLASS WqeClsHistoryMode(const WQE_CLS_STATE *st) {
    if (!st || st->history_count == 0) return WQE_CLASS_UNKNOWN;

    uint32_t counts[WQE_MAX_CLASSES] = { 0 };
    for (uint32_t i = 0; i < st->history_count; i++) {
        WQE_CLASS c = st->history[i].cls;
        if ((uint32_t)c < WQE_MAX_CLASSES) counts[c]++;
    }
    uint32_t best = 0, best_cls = WQE_CLASS_UNKNOWN;
    for (uint32_t i = 0; i < WQE_MAX_CLASSES; i++) {
        if (counts[i] > best) {
            best = counts[i];
            best_cls = i;
        }
    }
    return (WQE_CLASS)best_cls;
}

WQE_CLASS WqeClsHistoryLast(const WQE_CLS_STATE *st) {
    if (!st || st->history_count == 0) return WQE_CLASS_UNKNOWN;
    uint32_t idx = (st->history_head + WQE_CLS_HISTORY_LEN - 1)
                 % WQE_CLS_HISTORY_LEN;
    return st->history[idx].cls;
}

VOID WqeClsHistoryClear(WQE_CLS_STATE *st) {
    if (!st) return;
    st->history_head = 0;
    st->history_count = 0;
    memset(st->history, 0, sizeof(st->history));
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 19 — Main classification
 * ═══════════════════════════════════════════════════════════════════════ */

WQE_STATUS WqeClassify(WQE_CLS_STATE *st,
                         const WQE_FEATURE_VEC *vec,
                         const WQE_DPI_RESULT *dpi,
                         const WQE_PERIOD_RESULT *period,
                         const WQE_FEAT_CTX *ctx,
                         const WQE_CLS_OPTS *opts_in,
                         WQE_CLS_RESULT *out)
{
    WQE_CLS_HINT      hints[WQE_CLS_MAX_HINTS];
    uint32_t          hint_count = 0;
    WQE_CLS_OPTS      opts;
    WQE_TIME_MS       now;
    WQE_TIME_US       t0;

    if (!vec || !out) return WQE_ERR_PARAM;
    if (!InterlockedCompareExchange(&g_cls.initialized, 0, 0)) {
        WqeClassifyInit();
    }

    if (opts_in) {
        opts = *opts_in;
    } else {
        WqeClassifyGetOpts(&opts);
    }

    t0 = WqeTimerNowUs();
    now = wqe_now_ms();
    InterlockedIncrement64(&g_cls.evaluations);

    memset(out, 0, sizeof(*out));

    /* ─── 1. Rule overrides (checked first) ─── */
    if (opts.enable_dpi && dpi) {
        int n = check_overrides(NULL, dpi, hints + hint_count,
                                 WQE_CLS_MAX_HINTS - hint_count);
        hint_count += (uint32_t)n;
    }

    /* ─── 2. DPI method ─── */
    if (opts.enable_dpi && dpi && hint_count < WQE_CLS_MAX_HINTS) {
        uint32_t n = WqeClsMethodDpi(dpi, hints + hint_count,
                                       WQE_CLS_MAX_HINTS - hint_count);
        hint_count += n;
    }

    /* ─── 3. Periodicity method ─── */
    if (opts.enable_periodicity && period &&
        hint_count < WQE_CLS_MAX_HINTS) {
        uint32_t n = WqeClsMethodPeriodicity(period, hints + hint_count,
                                                WQE_CLS_MAX_HINTS - hint_count);
        hint_count += n;
    }

    /* ─── 4. Heuristic method ─── */
    if (opts.enable_heuristic && hint_count < WQE_CLS_MAX_HINTS) {
        uint32_t n = WqeClsMethodHeuristic(vec, NULL,
                                             hints + hint_count,
                                             WQE_CLS_MAX_HINTS - hint_count);
        hint_count += n;
    }

    /* ─── 5. Crossflow method ─── */
    if (opts.enable_crossflow && ctx &&
        hint_count < WQE_CLS_MAX_HINTS) {
        uint32_t n = WqeClsMethodCrossflow(ctx, hints + hint_count,
                                             WQE_CLS_MAX_HINTS - hint_count);
        hint_count += n;
    }

    /* ─── 6. Score method ─── */
    if (opts.enable_score && hint_count < WQE_CLS_MAX_HINTS) {
        uint32_t n = WqeClsMethodScore(vec, hints + hint_count,
                                         WQE_CLS_MAX_HINTS - hint_count);
        hint_count += n;
    }

    /* ─── 7. History method ─── */
    if (opts.enable_history && st &&
        hint_count < WQE_CLS_MAX_HINTS) {
        uint32_t n = WqeClsMethodHistory(st, hints + hint_count,
                                           WQE_CLS_MAX_HINTS - hint_count);
        hint_count += n;
    }

    /* ─── 8. ML method (stub) ─── */
    if (opts.enable_ml && hint_count < WQE_CLS_MAX_HINTS) {
        uint32_t n = WqeClsMethodMl(vec, hints + hint_count,
                                      WQE_CLS_MAX_HINTS - hint_count);
        hint_count += n;
    }

    /* ─── Vote ─── */
    if (hint_count == 0) {
        out->cls = opts.fallback_class;
        out->confidence = opts.fallback_confidence;
        out->method_mask = WQE_CM_FALLBACK;
        WqeStrCopy(out->reason, sizeof(out->reason), "no_hints");
        out->version = WQE_CLS_VERSION;
        out->eval_time_us = (uint32_t)(WqeTimerNowUs() - t0);
        out->decided_at_ms = now;
        InterlockedIncrement64(&g_cls.fallback_used);
        return WQE_OK;
    }

    WqeClsVote(hints, hint_count, &opts, out);

    /* ─── Hysteresis ─── */
    if (st) {
        WqeClsHysteresis(st, out, now);
    }

    /* ─── Update state ─── */
    if (st) {
        st->evaluations++;
        st->version++;

        if (st->last_cls != out->cls) {
            st->last_cls = out->cls;
            st->last_conf_permille = (uint16_t)(out->confidence * 1000.0);
            st->last_change_ms = now;
        }

        WqeClsHistoryPush(st, out->cls,
                           (uint16_t)(out->confidence * 1000.0),
                           out->method_mask, now);

        /* Cache result */
        st->cached = *out;
        st->cached_at_ms = now;
        st->cached_version = st->version;
    }

    /* ─── Stats ─── */
    {
        uint32_t cp = (uint32_t)(out->confidence * 1000.0);
        if (cp >= WQE_CLS_CONF_HIGH)      InterlockedIncrement64(&g_cls.high_conf);
        else if (cp >= WQE_CLS_CONF_MED)  InterlockedIncrement64(&g_cls.med_conf);
        else if (cp >= WQE_CLS_CONF_LOW)  InterlockedIncrement64(&g_cls.low_conf);
        else                              InterlockedIncrement64(&g_cls.low_conf);

        if ((uint32_t)out->cls < WQE_MAX_CLASSES) {
            InterlockedIncrement64(&g_cls.per_class_count[out->cls]);
        }

        /* History agree/conflict */
        if (st && st->history_count >= 2) {
            WQE_CLASS prev = WqeClsHistoryLast(st);
            if (prev == out->cls) {
                out->flags |= WQE_CF_HISTORY_AGREES;
                InterlockedIncrement64(&g_cls.history_agrees);
            } else if (prev != WQE_CLASS_UNKNOWN) {
                out->flags |= WQE_CF_HISTORY_CONFLICTS;
                InterlockedIncrement64(&g_cls.history_conflicts);
            }
        }
    }

    out->version = WQE_CLS_VERSION;
    out->eval_time_us = (uint32_t)(WqeTimerNowUs() - t0);
    out->decided_at_ms = now;

    return WQE_OK;
}

WQE_STATUS WqeClassifyQuick(const WQE_FEATURE_VEC *vec,
                              WQE_CLS_RESULT *out)
{
    return WqeClassify(NULL, vec, NULL, NULL, NULL, NULL, out);
}

WQE_STATUS WqeClassifyReeval(WQE_CLS_STATE *st,
                               const WQE_DPI_RESULT *dpi,
                               WQE_CLS_RESULT *out)
{
    WQE_CLS_OPTS opts;
    if (!st || !out) return WQE_ERR_PARAM;

    WqeClassifyGetOpts(&opts);

    /* If we have a fresh cached result and no new DPI info, return it */
    if (dpi == NULL &&
        st->cached_version == st->version &&
        st->cached.cls != WQE_CLASS_UNKNOWN) {
        *out = st->cached;
        return WQE_OK;
    }

    /* Re-classify with available info */
    return WqeClassify(st, NULL, dpi, NULL, NULL, &opts, out);
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 20 — Override API
 * ═══════════════════════════════════════════════════════════════════════ */

static void override_table_init(void) {
    if (g_ovr.initialized) return;
    InitializeCriticalSection(&g_ovr.lock);
    g_ovr.capacity = CLS_MAX_OVERRIDES;
    g_ovr.items = (OVERRIDE *)WqeAllocZero(
                    g_ovr.capacity * sizeof(OVERRIDE));
    g_ovr.count = 0;
    g_ovr.initialized = 1;
}

WQE_STATUS WqeClassifyAddOverride(const char *kind,
                                    const char *pattern,
                                    WQE_CLASS cls,
                                    double confidence)
{
    if (!kind || !pattern) return WQE_ERR_PARAM;
    if (confidence < 0.0) confidence = 0.0;
    if (confidence > 1.0) confidence = 1.0;

    override_table_init();
    if (!g_ovr.items) return WQE_ERR_NOMEM;

    EnterCriticalSection(&g_ovr.lock);

    /* Check for existing pattern */
    for (uint32_t i = 0; i < g_ovr.count; i++) {
        if (WqeStrCaseCmp(g_ovr.items[i].kind, kind) == 0 &&
            WqeStrCaseCmp(g_ovr.items[i].pattern, pattern) == 0) {
            g_ovr.items[i].cls = cls;
            g_ovr.items[i].confidence = confidence;
            g_ovr.items[i].active = 1;
            LeaveCriticalSection(&g_ovr.lock);
            return WQE_OK;
        }
    }

    if (g_ovr.count >= g_ovr.capacity) {
        LeaveCriticalSection(&g_ovr.lock);
        return WQE_ERR_FULL;
    }

    OVERRIDE *o = &g_ovr.items[g_ovr.count];
    WqeStrCopy(o->kind, sizeof(o->kind), kind);
    WqeStrCopy(o->pattern, sizeof(o->pattern), pattern);
    o->cls = cls;
    o->confidence = confidence;
    o->active = 1;
    g_ovr.count++;

    LeaveCriticalSection(&g_ovr.lock);
    return WQE_OK;
}

WQE_STATUS WqeClassifyRemoveOverride(const char *kind,
                                       const char *pattern)
{
    if (!kind || !pattern || !g_ovr.initialized) return WQE_ERR_PARAM;

    EnterCriticalSection(&g_ovr.lock);
    for (uint32_t i = 0; i < g_ovr.count; i++) {
        if (WqeStrCaseCmp(g_ovr.items[i].kind, kind) == 0 &&
            WqeStrCaseCmp(g_ovr.items[i].pattern, pattern) == 0) {
            /* shift */
            for (uint32_t j = i; j + 1 < g_ovr.count; j++) {
                g_ovr.items[j] = g_ovr.items[j + 1];
            }
            g_ovr.count--;
            LeaveCriticalSection(&g_ovr.lock);
            return WQE_OK;
        }
    }
    LeaveCriticalSection(&g_ovr.lock);
    return WQE_ERR_NOTFOUND;
}

VOID WqeClassifyClearOverrides(VOID) {
    if (!g_ovr.initialized) return;
    EnterCriticalSection(&g_ovr.lock);
    g_ovr.count = 0;
    LeaveCriticalSection(&g_ovr.lock);
}

uint32_t WqeClassifyOverrideCount(VOID) {
    return g_ovr.initialized ? g_ovr.count : 0;
}

WQE_STATUS WqeClassifyLoadOverrides(const char *ini_path) {
    if (!ini_path) return WQE_ERR_PARAM;
    if (GetFileAttributesA(ini_path) == INVALID_FILE_ATTRIBUTES) {
        return WQE_ERR_NOTFOUND;
    }

    override_table_init();

    static const char *kinds[] = {
        "sni", "ja3", "dns", "cert_cn", "http_host", NULL
    };

    uint32_t loaded = 0;
    for (uint32_t k = 0; kinds[k]; k++) {
        for (uint32_t i = 0; i < 32; i++) {
            char key[64];
            char buf[256];

            _snprintf_s(key, sizeof(key), _TRUNCATE,
                         "%s_%u_pattern", kinds[k], i);
            buf[0] = 0;
            GetPrivateProfileStringA("override", key, "",
                                      buf, sizeof(buf), ini_path);
            WqeStrTrim(buf);
            if (!buf[0]) break;

            _snprintf_s(key, sizeof(key), _TRUNCATE,
                         "%s_%u_class", kinds[k], i);
            char cls_buf[64];
            cls_buf[0] = 0;
            GetPrivateProfileStringA("override", key, "",
                                      cls_buf, sizeof(cls_buf), ini_path);
            WqeStrTrim(cls_buf);
            WQE_CLASS cls = WqeClassFromName(cls_buf);

            _snprintf_s(key, sizeof(key), _TRUNCATE,
                         "%s_%u_conf", kinds[k], i);
            char conf_buf[64];
            GetPrivateProfileStringA("override", key, "0.95",
                                      conf_buf, sizeof(conf_buf), ini_path);
            double conf = strtod(conf_buf, NULL);
            if (conf <= 0.0 || conf > 1.0) conf = 0.95;

            if (cls != WQE_CLASS_UNKNOWN) {
                if (WqeClassifyAddOverride(kinds[k], buf, cls, conf)
                    == WQE_OK) {
                    loaded++;
                }
            }
        }
    }

    WqeLog(WQE_LOG_INFO, "Loaded %u override rules from %s",
            loaded, ini_path);
    return WQE_OK;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 21 — Debug / serialization
 * ═══════════════════════════════════════════════════════════════════════ */

VOID WqeClsDumpResult(const WQE_CLS_RESULT *r, WQE_LOG_LEVEL level,
                       const char *prefix)
{
    if (!r) return;
    const char *p = prefix ? prefix : "";

    WqeLog(level, "%sClassification result:", p);
    WqeLog(level, "%s  class=%s conf=%.3f agree=%.3f margin=%.3f",
            p, WqeClassName(r->cls), r->confidence, r->agreement,
            r->margin);

    char mask_str[128];
    WqeClsMethodMaskToString(r->method_mask, mask_str, sizeof(mask_str));
    WqeLog(level, "%s  method_mask=%s flags=0x%X",
            p, mask_str, r->flags);
    WqeLog(level, "%s  reason=%s", p, r->reason);

    if (r->class_count > 0) {
        WqeLog(level, "%s  scores (%u):", p, r->class_count);
        for (uint32_t i = 0; i < r->class_count; i++) {
            const WQE_CLASS_SCORE *s = &r->scores[i];
            WqeLog(level,
                    "%s    [%u] %-12s score=%6.2f conf=%.3f votes=%u",
                    p, i, WqeClassName(s->cls), s->score,
                    s->confidence, s->vote_count);
        }
    }

    if (r->hint_count > 0) {
        WqeLog(level, "%s  hints:", p);
        for (uint32_t i = 0; i < r->hint_count; i++) {
            WqeLog(level, "%s    %s", p, r->hints[i]);
        }
    }
}

VOID WqeClsDumpState(const WQE_CLS_STATE *st, WQE_LOG_LEVEL level) {
    if (!st) return;
    WqeLog(level, "Classifier state:");
    WqeLog(level, "  last_cls=%s conf=%u",
            WqeClassName(st->last_cls), st->last_conf_permille);
    WqeLog(level, "  evaluations=%u forced=%u held=%u",
            st->evaluations, st->forced_count, st->held_count);
    WqeLog(level, "  history_count=%u", st->history_count);

    for (uint32_t i = 0; i < st->history_count; i++) {
        const WQE_CLS_HIST_ENTRY *e = &st->history[i];
        WqeLog(level, "    [%u] %s conf=%u age=%llu",
                i, WqeClassName(e->cls), e->confidence_permille,
                (unsigned long long)(wqe_now_ms() - e->when_ms));
    }
}

WQE_STATUS WqeClsResultToJson(const WQE_CLS_RESULT *r, char *buf,
                                uint32_t buf_sz)
{
    if (!r || !buf) return WQE_ERR_PARAM;

    uint32_t pos = 0;
    int n = _snprintf_s(buf + pos, buf_sz - pos, _TRUNCATE,
        "{\"class\":\"%s\",\"confidence\":%.4f,\"agreement\":%.4f,"
        "\"margin\":%.4f,\"method_mask\":%u,\"flags\":%u,"
        "\"reason\":\"%s\",\"class_count\":%u,\"eval_us\":%u,\"scores\":[",
        WqeClassName(r->cls), r->confidence, r->agreement,
        r->margin, r->method_mask, r->flags, r->reason,
        r->class_count, r->eval_time_us);
    if (n < 0) return WQE_ERR_OVERFLOW;
    pos += (uint32_t)n;

    for (uint32_t i = 0; i < r->class_count; i++) {
        const WQE_CLASS_SCORE *s = &r->scores[i];
        n = _snprintf_s(buf + pos, buf_sz - pos, _TRUNCATE,
            "%s{\"cls\":\"%s\",\"score\":%.3f,\"conf\":%.4f,"
            "\"votes\":%u}",
            i == 0 ? "" : ",",
            WqeClassName(s->cls), s->score, s->confidence,
            s->vote_count);
        if (n < 0) return WQE_ERR_OVERFLOW;
        pos += (uint32_t)n;
        if (pos + 64 >= buf_sz) break;
    }

    _snprintf_s(buf + pos, buf_sz - pos, _TRUNCATE, "]}");
    return WQE_OK;
}

WQE_STATUS WqeClsExplain(const WQE_CLS_RESULT *r, char *buf,
                           uint32_t buf_sz)
{
    if (!r || !buf) return WQE_ERR_PARAM;

    uint32_t pos = 0;
    int n = _snprintf_s(buf + pos, buf_sz - pos, _TRUNCATE,
        "Classification: %s (confidence %.3f, agreement %.3f)\n"
        "Method mask: 0x%X\nReason: %s\n\n",
        WqeClassName(r->cls), r->confidence, r->agreement,
        r->method_mask, r->reason);
    if (n < 0) return WQE_ERR_OVERFLOW;
    pos += (uint32_t)n;

    if (r->class_count > 0) {
        n = _snprintf_s(buf + pos, buf_sz - pos, _TRUNCATE,
            "Scores:\n");
        if (n > 0) pos += (uint32_t)n;

        for (uint32_t i = 0; i < r->class_count; i++) {
            const WQE_CLASS_SCORE *s = &r->scores[i];
            n = _snprintf_s(buf + pos, buf_sz - pos, _TRUNCATE,
                "  %-12s score=%6.2f conf=%.3f votes=%u (%s)\n",
                WqeClassName(s->cls), s->score, s->confidence,
                s->vote_count, s->top_reason);
            if (n < 0) break;
            pos += (uint32_t)n;
        }
    }

    if (r->hint_count > 0) {
        n = _snprintf_s(buf + pos, buf_sz - pos, _TRUNCATE,
            "\nHints:\n");
        if (n > 0) pos += (uint32_t)n;

        for (uint32_t i = 0; i < r->hint_count; i++) {
            n = _snprintf_s(buf + pos, buf_sz - pos, _TRUNCATE,
                "  %s\n", r->hints[i]);
            if (n < 0) break;
            pos += (uint32_t)n;
        }
    }

    return WQE_OK;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 22 — Statistics
 * ═══════════════════════════════════════════════════════════════════════ */

VOID WqeClassifyGetStats(WQE_CLS_STATS *out) {
    if (!out) return;
    memset(out, 0, sizeof(*out));

    out->evaluations = (uint64_t)WQE_ATOMIC_GET64(&g_cls.evaluations);
    out->high_conf = (uint64_t)WQE_ATOMIC_GET64(&g_cls.high_conf);
    out->med_conf = (uint64_t)WQE_ATOMIC_GET64(&g_cls.med_conf);
    out->low_conf = (uint64_t)WQE_ATOMIC_GET64(&g_cls.low_conf);
    out->unknown_tail = (uint64_t)WQE_ATOMIC_GET64(&g_cls.unknown_tail);
    out->hysteresis_held = (uint64_t)WQE_ATOMIC_GET64(&g_cls.hysteresis_held);
    out->rule_overrides = (uint64_t)WQE_ATOMIC_GET64(&g_cls.rule_overrides);
    out->dpi_hits = (uint64_t)WQE_ATOMIC_GET64(&g_cls.dpi_hits);
    out->score_wins = (uint64_t)WQE_ATOMIC_GET64(&g_cls.score_wins);
    out->period_wins = (uint64_t)WQE_ATOMIC_GET64(&g_cls.period_wins);
    out->crossflow_wins = (uint64_t)WQE_ATOMIC_GET64(&g_cls.crossflow_wins);
    out->ml_wins = (uint64_t)WQE_ATOMIC_GET64(&g_cls.ml_wins);
    out->fallback_used = (uint64_t)WQE_ATOMIC_GET64(&g_cls.fallback_used);
    out->history_agrees = (uint64_t)WQE_ATOMIC_GET64(&g_cls.history_agrees);
    out->history_conflicts = (uint64_t)WQE_ATOMIC_GET64(&g_cls.history_conflicts);

    for (uint32_t i = 0; i < WQE_MAX_CLASSES; i++) {
        out->per_class_count[i] = (uint64_t)WQE_ATOMIC_GET64(
                                     &g_cls.per_class_count[i]);
    }

    out->states_live = (uint64_t)InterlockedCompareExchange(
                         &g_cls.states_live, 0, 0);
    out->states_peak = (uint64_t)InterlockedCompareExchange(
                         &g_cls.states_peak, 0, 0);
}

VOID WqeClassifyResetStats(VOID) {
    WQE_ATOMIC_SET64(&g_cls.evaluations, 0);
    WQE_ATOMIC_SET64(&g_cls.high_conf, 0);
    WQE_ATOMIC_SET64(&g_cls.med_conf, 0);
    WQE_ATOMIC_SET64(&g_cls.low_conf, 0);
    WQE_ATOMIC_SET64(&g_cls.unknown_tail, 0);
    WQE_ATOMIC_SET64(&g_cls.hysteresis_held, 0);
    WQE_ATOMIC_SET64(&g_cls.rule_overrides, 0);
    WQE_ATOMIC_SET64(&g_cls.dpi_hits, 0);
    WQE_ATOMIC_SET64(&g_cls.score_wins, 0);
    WQE_ATOMIC_SET64(&g_cls.period_wins, 0);
    WQE_ATOMIC_SET64(&g_cls.crossflow_wins, 0);
    WQE_ATOMIC_SET64(&g_cls.ml_wins, 0);
    WQE_ATOMIC_SET64(&g_cls.fallback_used, 0);
    WQE_ATOMIC_SET64(&g_cls.history_agrees, 0);
    WQE_ATOMIC_SET64(&g_cls.history_conflicts, 0);
    for (uint32_t i = 0; i < WQE_MAX_CLASSES; i++) {
        WQE_ATOMIC_SET64(&g_cls.per_class_count[i], 0);
    }
}