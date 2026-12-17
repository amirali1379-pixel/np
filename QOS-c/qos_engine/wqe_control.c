/* ═══════════════════════════════════════════════════════════════════════
 *  wqe_control.c
 *
 *  QoS Engine — Runtime control plane implementation.
 *
 *  STANDALONE: وابسته به wqe_control.h, wqe_config.h, wqe_policy.h,
 *              wqe_line.h, wqe_aqm.h, wqe_sched.h, wqe_shaper.h,
 *              wqe_stealth.h, wqe_adapt.h, wqe_stats.h, wqe_profiles.h,
 *              wqe_flow.h, wqe_util.h, wqe_types.h.
 *
 *  پیاده‌سازی شامل:
 *      - Named pipe server (Windows)
 *      - Minimal JSON parser (کافی برای command request/response)
 *      - Minimal JSON writer
 *      - Command dispatch (GET / PUT / POST / DELETE)
 *      - Programmatic API (بدون pipe)
 *      - Hot-patch global / rule / detection / AQM / sched / line
 *      - Status query (JSON)
 *      - Flow query (JSON)
 *      - Event subscription (broadcast به multiple clients)
 *
 *  نقاط اتصال به برنامه اصلی (یادداشت):
 *      - WqeControlInit: از WqeCoreInit
 *      - WqeControlSet*: از internal API یا IPC
 *      - Named pipe: external tools می‌تونن وصل شن
 *      - WqeControlGetStatusJson: از monitoring tools
 *
 *  Copyright (c) 2024-2025
 *  SPDX-License-Identifier: MIT
 * ═══════════════════════════════════════════════════════════════════════ */

#include "wqe_control.h"
#include "wqe_config.h"
#include "wqe_policy.h"
#include "wqe_line.h"
/* wqe_aqm.h, wqe_shaper.h, wqe_adapt.h removed from project */
#include "wqe_sched.h"
#include "wqe_stealth.h"
#include "wqe_stats.h"
#include "wqe_profiles.h"
#include "wqe_flow.h"
#include "wqe_util.h"
#include "wqe_types.h"

#include <string.h>
#include <stdio.h>
#include <stdlib.h>

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 1 — Constants
 * ═══════════════════════════════════════════════════════════════════════ */

#define CTRL_PIPE_BUFSIZE       (64 * 1024)
#define CTRL_MAX_HANDLERS       32
#define CTRL_MAX_SUBSCRIBERS    8
#define CTRL_READ_TIMEOUT_MS    1000
#define CTRL_WRITE_TIMEOUT_MS   2000
#define CTRL_MAX_LINE_LEN       (16 * 1024)

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 2 — Internal types
 * ═══════════════════════════════════════════════════════════════════════ */

typedef struct JSON_VALUE_S {
    int type;   /* 0=null 1=bool 2=num 3=str 4=obj 5=arr */
    union {
        int           b;
        double        n;
        char         *str;
        struct {
            char **keys;
            struct JSON_VALUE_S **vals;
            uint32_t count;
        } obj;
        struct {
            struct JSON_VALUE_S **items;
            uint32_t count;
        } arr;
    } v;
} JSON_VALUE;

typedef struct HANDLER_ENTRY_S {
    char             path[128];
    WQE_JSON_HANDLER fn;
    void            *user;
} HANDLER_ENTRY;

typedef struct SUBSCRIBER_S {
    HANDLE   pipe;
    int      active;
} SUBSCRIBER;

/* Global control state */
typedef struct CONTROL_STATE_S {
    CRITICAL_SECTION  lock;
    volatile LONG     initialized;

    HANDLE            pipe;
    HANDLE            thread;
    volatile LONG     stop;

    char              pipe_name[WQE_CONTROL_PIPE_MAX_NAME];

    HANDLER_ENTRY     handlers[CTRL_MAX_HANDLERS];
    uint32_t          handler_count;

    SUBSCRIBER        subscribers[CTRL_MAX_SUBSCRIBERS];

    volatile LONG64   requests_total;
    volatile LONG64   requests_ok;
    volatile LONG64   requests_err;
    volatile LONG64   events_broadcast;

    WQE_TIME_MS       start_ms;
} CONTROL_STATE;

static CONTROL_STATE g_ctrl = { 0 };

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 3 — Minimal JSON parser
 * ═══════════════════════════════════════════════════════════════════════ */

typedef struct PARSER_S {
    const char *p;
    const char *end;
    int         depth;
} PARSER;

static void json_skip_ws(PARSER *ps) {
    while (ps->p < ps->end) {
        char c = *ps->p;
        if (c == ' ' || c == '\t' || c == '\n' || c == '\r') ps->p++;
        else break;
    }
}

static char *json_parse_string(PARSER *ps) {
    if (ps->p >= ps->end || *ps->p != '"') return NULL;
    ps->p++;

    const char *start = ps->p;
    size_t len = 0;
    while (ps->p < ps->end && *ps->p != '"') {
        if (*ps->p == '\\' && ps->p + 1 < ps->end) {
            ps->p += 2;
        } else {
            ps->p++;
        }
        len++;
    }
    if (ps->p >= ps->end) return NULL;

    /* Allocate and copy with escape handling */
    char *out = (char *)WqeAlloc(len + 1);
    if (!out) return NULL;

    const char *q = start;
    size_t oi = 0;
    while (q < ps->p) {
        if (*q == '\\' && q + 1 < ps->p) {
            q++;
            switch (*q) {
            case 'n': out[oi++] = '\n'; break;
            case 't': out[oi++] = '\t'; break;
            case 'r': out[oi++] = '\r'; break;
            case '"': out[oi++] = '"'; break;
            case '\\': out[oi++] = '\\'; break;
            case '/': out[oi++] = '/'; break;
            case 'b': out[oi++] = '\b'; break;
            case 'f': out[oi++] = '\f'; break;
            default: out[oi++] = *q; break;
            }
            q++;
        } else {
            out[oi++] = *q++;
        }
    }
    out[oi] = 0;

    ps->p++;   /* skip closing quote */
    return out;
}

static JSON_VALUE *json_parse_value(PARSER *ps);

static JSON_VALUE *json_parse_object(PARSER *ps) {
    if (ps->p >= ps->end || *ps->p != '{') return NULL;
    ps->p++;
    ps->depth++;
    if (ps->depth > 32) return NULL;

    JSON_VALUE *v = (JSON_VALUE *)WqeAllocZero(sizeof(JSON_VALUE));
    if (!v) return NULL;
    v->type = 4;

    uint32_t cap = 8;
    v->v.obj.keys = (char **)WqeAllocZero(cap * sizeof(char *));
    v->v.obj.vals = (JSON_VALUE **)WqeAllocZero(cap * sizeof(JSON_VALUE *));
    if (!v->v.obj.keys || !v->v.obj.vals) {
        if (v->v.obj.keys) WqeFree(v->v.obj.keys);
        if (v->v.obj.vals) WqeFree(v->v.obj.vals);
        WqeFree(v);
        return NULL;
    }

    json_skip_ws(ps);
    if (ps->p < ps->end && *ps->p == '}') {
        ps->p++;
        ps->depth--;
        return v;
    }

    while (ps->p < ps->end) {
        json_skip_ws(ps);
        char *key = json_parse_string(ps);
        if (!key) break;

        json_skip_ws(ps);
        if (ps->p >= ps->end || *ps->p != ':') { WqeFree(key); break; }
        ps->p++;

        json_skip_ws(ps);
        JSON_VALUE *val = json_parse_value(ps);
        if (!val) { WqeFree(key); break; }

        if (v->v.obj.count >= cap) {
            uint32_t nc = cap * 2;
            char **nk = (char **)WqeRealloc(v->v.obj.keys,
                                              nc * sizeof(char *));
            JSON_VALUE **nv = (JSON_VALUE **)WqeRealloc(v->v.obj.vals,
                                                          nc * sizeof(JSON_VALUE *));
            if (!nk || !nv) {
                WqeFree(key);
                /* Cannot continue */
                break;
            }
            v->v.obj.keys = nk;
            v->v.obj.vals = nv;
            cap = nc;
        }

        v->v.obj.keys[v->v.obj.count] = key;
        v->v.obj.vals[v->v.obj.count] = val;
        v->v.obj.count++;

        json_skip_ws(ps);
        if (ps->p < ps->end && *ps->p == ',') {
            ps->p++;
            continue;
        }
        if (ps->p < ps->end && *ps->p == '}') {
            ps->p++;
            break;
        }
        break;
    }

    ps->depth--;
    return v;
}

static JSON_VALUE *json_parse_array(PARSER *ps) {
    if (ps->p >= ps->end || *ps->p != '[') return NULL;
    ps->p++;
    ps->depth++;
    if (ps->depth > 32) return NULL;

    JSON_VALUE *v = (JSON_VALUE *)WqeAllocZero(sizeof(JSON_VALUE));
    if (!v) return NULL;
    v->type = 5;

    uint32_t cap = 8;
    v->v.arr.items = (JSON_VALUE **)WqeAllocZero(cap * sizeof(JSON_VALUE *));
    if (!v->v.arr.items) { WqeFree(v); return NULL; }

    json_skip_ws(ps);
    if (ps->p < ps->end && *ps->p == ']') {
        ps->p++;
        ps->depth--;
        return v;
    }

    while (ps->p < ps->end) {
        json_skip_ws(ps);
        JSON_VALUE *item = json_parse_value(ps);
        if (!item) break;

        if (v->v.arr.count >= cap) {
            uint32_t nc = cap * 2;
            JSON_VALUE **ni = (JSON_VALUE **)WqeRealloc(v->v.arr.items,
                                                          nc * sizeof(JSON_VALUE *));
            if (!ni) break;
            v->v.arr.items = ni;
            cap = nc;
        }
        v->v.arr.items[v->v.arr.count++] = item;

        json_skip_ws(ps);
        if (ps->p < ps->end && *ps->p == ',') { ps->p++; continue; }
        if (ps->p < ps->end && *ps->p == ']') { ps->p++; break; }
        break;
    }
    ps->depth--;
    return v;
}

static JSON_VALUE *json_parse_value(PARSER *ps) {
    json_skip_ws(ps);
    if (ps->p >= ps->end) return NULL;

    char c = *ps->p;

    if (c == '{') return json_parse_object(ps);
    if (c == '[') return json_parse_array(ps);
    if (c == '"') {
        char *s = json_parse_string(ps);
        if (!s) return NULL;
        JSON_VALUE *v = (JSON_VALUE *)WqeAllocZero(sizeof(JSON_VALUE));
        if (!v) { WqeFree(s); return NULL; }
        v->type = 3;
        v->v.str = s;
        return v;
    }
    if (c == 't' && ps->p + 4 <= ps->end &&
        memcmp(ps->p, "true", 4) == 0) {
        ps->p += 4;
        JSON_VALUE *v = (JSON_VALUE *)WqeAllocZero(sizeof(JSON_VALUE));
        if (v) { v->type = 1; v->v.b = 1; }
        return v;
    }
    if (c == 'f' && ps->p + 5 <= ps->end &&
        memcmp(ps->p, "false", 5) == 0) {
        ps->p += 5;
        JSON_VALUE *v = (JSON_VALUE *)WqeAllocZero(sizeof(JSON_VALUE));
        if (v) { v->type = 1; v->v.b = 0; }
        return v;
    }
    if (c == 'n' && ps->p + 4 <= ps->end &&
        memcmp(ps->p, "null", 4) == 0) {
        ps->p += 4;
        JSON_VALUE *v = (JSON_VALUE *)WqeAllocZero(sizeof(JSON_VALUE));
        if (v) v->type = 0;
        return v;
    }

    /* Number */
    if (c == '-' || (c >= '0' && c <= '9')) {
        char *end = NULL;
        double n = strtod(ps->p, &end);
        if (end == ps->p) return NULL;
        ps->p = end;
        JSON_VALUE *v = (JSON_VALUE *)WqeAllocZero(sizeof(JSON_VALUE));
        if (v) { v->type = 2; v->v.n = n; }
        return v;
    }

    return NULL;
}

static void json_free(JSON_VALUE *v) {
    if (!v) return;
    switch (v->type) {
    case 3:
        if (v->v.str) WqeFree(v->v.str);
        break;
    case 4:
        for (uint32_t i = 0; i < v->v.obj.count; i++) {
            if (v->v.obj.keys[i]) WqeFree(v->v.obj.keys[i]);
            json_free(v->v.obj.vals[i]);
        }
        if (v->v.obj.keys) WqeFree(v->v.obj.keys);
        if (v->v.obj.vals) WqeFree(v->v.obj.vals);
        break;
    case 5:
        for (uint32_t i = 0; i < v->v.arr.count; i++) {
            json_free(v->v.arr.items[i]);
        }
        if (v->v.arr.items) WqeFree(v->v.arr.items);
        break;
    default:
        break;
    }
    WqeFree(v);
}

/* Find key in object */
static JSON_VALUE *json_obj_get(const JSON_VALUE *obj, const char *key) {
    if (!obj || obj->type != 4) return NULL;
    for (uint32_t i = 0; i < obj->v.obj.count; i++) {
        if (WqeStrCaseCmp(obj->v.obj.keys[i], key) == 0) {
            return obj->v.obj.vals[i];
        }
    }
    return NULL;
}

static const char *json_as_str(const JSON_VALUE *v, const char *def) {
    if (!v) return def;
    if (v->type == 3) return v->v.str;
    return def;
}

static double json_as_num(const JSON_VALUE *v, double def) {
    if (!v) return def;
    if (v->type == 2) return v->v.n;
    if (v->type == 1) return v->v.b ? 1.0 : 0.0;
    if (v->type == 3) return strtod(v->v.str, NULL);
    return def;
}

static uint32_t json_as_u32(const JSON_VALUE *v, uint32_t def) {
    double d = json_as_num(v, (double)def);
    if (d < 0) return 0;
    if (d > 0xFFFFFFFF) return 0xFFFFFFFF;
    return (uint32_t)d;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 4 — JSON writer (string escape)
 * ═══════════════════════════════════════════════════════════════════════ */

static int json_write_str(char *buf, uint32_t buf_sz, const char *s) {
    uint32_t pos = 0;
    if (buf_sz < 3) return -1;
    buf[pos++] = '"';
    while (*s && pos + 8 < buf_sz) {
        char c = *s++;
        if (c == '"' || c == '\\') {
            buf[pos++] = '\\'; buf[pos++] = c;
        } else if (c == '\n') {
            buf[pos++] = '\\'; buf[pos++] = 'n';
        } else if (c == '\r') {
            buf[pos++] = '\\'; buf[pos++] = 'r';
        } else if (c == '\t') {
            buf[pos++] = '\\'; buf[pos++] = 't';
        } else if ((unsigned char)c < 0x20) {
            pos += (uint32_t)_snprintf_s(buf + pos, buf_sz - pos, _TRUNCATE,
                                           "\\u%04X", (unsigned char)c);
        } else {
            buf[pos++] = c;
        }
    }
    buf[pos++] = '"';
    buf[pos] = 0;
    return (int)pos;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 5 — Path dispatch
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * We use a very simple routing scheme:
 *   - Path is matched exactly first (via registered handlers)
 *   - Otherwise falls back to built-in handlers.
 */

typedef WQE_STATUS (*BUILTIN_HANDLER_FN)(
    const char *method,
    const char *path,
    const JSON_VALUE *body,
    char *resp, uint32_t resp_sz);

typedef struct BUILTIN_ENTRY_S {
    const char           *method;
    const char           *path_prefix;
    BUILTIN_HANDLER_FN    fn;
} BUILTIN_ENTRY;

/* Forward declarations */
static WQE_STATUS builtin_get_status(const char *method, const char *path,
                                       const JSON_VALUE *body,
                                       char *resp, uint32_t resp_sz);
static WQE_STATUS builtin_get_rules(const char *method, const char *path,
                                      const JSON_VALUE *body,
                                      char *resp, uint32_t resp_sz);
static WQE_STATUS builtin_get_flows(const char *method, const char *path,
                                      const JSON_VALUE *body,
                                      char *resp, uint32_t resp_sz);
static WQE_STATUS builtin_get_rules_id(const char *method, const char *path,
                                         const JSON_VALUE *body,
                                         char *resp, uint32_t resp_sz);
static WQE_STATUS builtin_put_rule(const char *method, const char *path,
                                     const JSON_VALUE *body,
                                     char *resp, uint32_t resp_sz);
static WQE_STATUS builtin_put_global(const char *method, const char *path,
                                       const JSON_VALUE *body,
                                       char *resp, uint32_t resp_sz);
static WQE_STATUS builtin_put_detection(const char *method, const char *path,
                                          const JSON_VALUE *body,
                                          char *resp, uint32_t resp_sz);
static WQE_STATUS builtin_put_aqm(const char *method, const char *path,
                                    const JSON_VALUE *body,
                                    char *resp, uint32_t resp_sz);
static WQE_STATUS builtin_put_sched(const char *method, const char *path,
                                      const JSON_VALUE *body,
                                      char *resp, uint32_t resp_sz);
static WQE_STATUS builtin_put_line(const char *method, const char *path,
                                     const JSON_VALUE *body,
                                     char *resp, uint32_t resp_sz);
static WQE_STATUS builtin_post_reload(const char *method, const char *path,
                                        const JSON_VALUE *body,
                                        char *resp, uint32_t resp_sz);
static WQE_STATUS builtin_post_profile_switch(const char *method,
                                                 const char *path,
                                                 const JSON_VALUE *body,
                                                 char *resp, uint32_t resp_sz);
static WQE_STATUS builtin_post_stats_reset(const char *method,
                                              const char *path,
                                              const JSON_VALUE *body,
                                              char *resp, uint32_t resp_sz);

static const BUILTIN_ENTRY g_builtins[] = {
    { "GET",  "/status",          builtin_get_status },
    { "GET",  "/rules",           builtin_get_rules },
    { "GET",  "/rule/",           builtin_get_rules_id },
    { "GET",  "/flows",           builtin_get_flows },
    { "PUT",  "/rule/",           builtin_put_rule },
    { "PUT",  "/global/",         builtin_put_global },
    { "PUT",  "/detection/",      builtin_put_detection },
    { "PUT",  "/aqm/",            builtin_put_aqm },
    { "PUT",  "/sched/",          builtin_put_sched },
    { "PUT",  "/line/",           builtin_put_line },
    { "POST", "/reload",          builtin_post_reload },
    { "POST", "/profile/switch",  builtin_post_profile_switch },
    { "POST", "/stats/reset",     builtin_post_stats_reset },
    { NULL, NULL, NULL }
};

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 6 — Response helpers
 * ═══════════════════════════════════════════════════════════════════════ */

static WQE_STATUS ctrl_write_error(char *resp, uint32_t resp_sz,
                                     const char *err, int code)
{
    _snprintf_s(resp, resp_sz, _TRUNCATE,
                 "{\"ok\":false,\"error\":\"%s\",\"code\":%d}",
                 err ? err : "unknown", code);
    return WQE_ERR_GENERIC;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 7 — Builtin handlers
 * ═══════════════════════════════════════════════════════════════════════ */

/* ─── GET /status ─── */
static WQE_STATUS builtin_get_status(const char *method, const char *path,
                                       const JSON_VALUE *body,
                                       char *resp, uint32_t resp_sz)
{
    (VOID)method; (VOID)path; (VOID)body;

    uint32_t pos = 0;
    int n;

    n = _snprintf_s(resp + pos, resp_sz - pos, _TRUNCATE,
        "{\"ok\":true,"
        "\"uptime_ms\":%llu,"
        "\"requests_total\":%lld,\"requests_ok\":%lld,\"requests_err\":%lld,"
        "\"events_broadcast\":%lld,"
        "\"config\":",
        (unsigned long long)(wqe_now_ms() - g_ctrl.start_ms),
        (long long)WQE_ATOMIC_GET64(&g_ctrl.requests_total),
        (long long)WQE_ATOMIC_GET64(&g_ctrl.requests_ok),
        (long long)WQE_ATOMIC_GET64(&g_ctrl.requests_err),
        (long long)WQE_ATOMIC_GET64(&g_ctrl.events_broadcast));
    if (n < 0) return ctrl_write_error(resp, resp_sz, "overflow", -1);
    pos += (uint32_t)n;

    /* Include policy stats */
    WQE_POLICY *pol = WqePolicyGlobal();
    if (pol) {
        WQE_POLICY_STATS ps;
        WqePolicyGetStats(pol, &ps);
        n = _snprintf_s(resp + pos, resp_sz - pos, _TRUNCATE,
            "{\"rule_count\":%u,\"evaluations\":%llu},"
            "\"policy\":{\"evaluations\":%llu,\"matched_simple\":%llu,"
            "\"matched_advanced\":%llu,\"matched_dpi\":%llu}",
            WqePolicyRuleCount(pol),
            (unsigned long long)ps.evaluations,
            (unsigned long long)ps.evaluations,
            (unsigned long long)ps.matched_simple,
            (unsigned long long)ps.matched_advanced,
            (unsigned long long)ps.matched_dpi);
        if (n < 0) return ctrl_write_error(resp, resp_sz, "overflow", -1);
        pos += (uint32_t)n;
    } else {
        n = _snprintf_s(resp + pos, resp_sz - pos, _TRUNCATE,
                         "{\"rule_count\":0},\"policy\":null");
        if (n < 0) return ctrl_write_error(resp, resp_sz, "overflow", -1);
        pos += (uint32_t)n;
    }

    /* Close */
    n = _snprintf_s(resp + pos, resp_sz - pos, _TRUNCATE, "}");
    if (n < 0) return ctrl_write_error(resp, resp_sz, "overflow", -1);

    return WQE_OK;
}

/* ─── GET /rules ─── */
static WQE_STATUS builtin_get_rules(const char *method, const char *path,
                                      const JSON_VALUE *body,
                                      char *resp, uint32_t resp_sz)
{
    (VOID)method; (VOID)path; (VOID)body;

    WQE_POLICY *pol = WqePolicyGlobal();
    if (!pol) return ctrl_write_error(resp, resp_sz, "no_policy", -1);

    uint32_t pos = 0;
    int n = _snprintf_s(resp + pos, resp_sz - pos, _TRUNCATE,
                         "{\"ok\":true,\"rules\":[");
    if (n < 0) return ctrl_write_error(resp, resp_sz, "overflow", -1);
    pos += (uint32_t)n;

    uint32_t count = WqePolicyRuleCount(pol);
    for (uint32_t i = 0; i < count && pos + 256 < resp_sz; i++) {
        const WQE_RULE *r = WqePolicyRuleByIndex(pol, i);
        if (!r) continue;

        char name_esc[256];
        json_write_str(name_esc, sizeof(name_esc), r->name);

        n = _snprintf_s(resp + pos, resp_sz - pos, _TRUNCATE,
            "%s{\"id\":%u,\"name\":%s,\"enabled\":%d,"
            "\"priority\":%u,\"class\":%u,\"direction\":%u,"
            "\"proto\":%u,"
            "\"src_port_min\":%u,\"src_port_max\":%u,"
            "\"dst_port_min\":%u,\"dst_port_max\":%u,"
            "\"size_min\":%u,\"size_max\":%u,"
            "\"delay_ms\":%u,\"jitter_ms\":%u,"
            "\"sched_level\":%u,\"sched_weight\":%u,"
            "\"block\":%d,\"drop_percent\":%u}",
            i == 0 ? "" : ",",
            r->id, name_esc, r->enabled,
            r->priority, (unsigned)r->cls, r->direction,
            r->proto,
            r->src_port_min, r->src_port_max,
            r->dst_port_min, r->dst_port_max,
            r->size_min, r->size_max,
            r->delay_ms, r->jitter_ms,
            r->sched_level, r->sched_weight,
            r->block, r->drop_percent);
        if (n < 0) break;
        pos += (uint32_t)n;
    }

    _snprintf_s(resp + pos, resp_sz - pos, _TRUNCATE,
                 "],\"count\":%u}", count);

    return WQE_OK;
}

/* ─── GET /rule/{id} ─── */
static WQE_STATUS builtin_get_rules_id(const char *method, const char *path,
                                         const JSON_VALUE *body,
                                         char *resp, uint32_t resp_sz)
{
    (VOID)method; (VOID)body;

    WQE_POLICY *pol = WqePolicyGlobal();
    if (!pol) return ctrl_write_error(resp, resp_sz, "no_policy", -1);

    /* Extract ID from path: "/rule/42" */
    const char *id_str = path + 6;   /* skip "/rule/" */
    uint32_t rule_id = (uint32_t)strtoul(id_str, NULL, 10);
    if (rule_id == 0) return ctrl_write_error(resp, resp_sz, "bad_id", -1);

    const WQE_RULE *r = WqePolicyRuleById(pol, rule_id);
    if (!r) return ctrl_write_error(resp, resp_sz, "not_found", -1);

    char name_esc[256];
    json_write_str(name_esc, sizeof(name_esc), r->name);

    _snprintf_s(resp, resp_sz, _TRUNCATE,
        "{\"ok\":true,\"rule\":{\"id\":%u,\"name\":%s,\"enabled\":%d,"
        "\"priority\":%u,\"class\":%u,\"direction\":%u,"
        "\"proto\":%u,"
        "\"src_port_min\":%u,\"src_port_max\":%u,"
        "\"dst_port_min\":%u,\"dst_port_max\":%u,"
        "\"size_min\":%u,\"size_max\":%u,"
        "\"delay_ms\":%u,\"jitter_ms\":%u,"
        "\"sched_level\":%u,\"sched_weight\":%u,"
        "\"block\":%d,\"drop_percent\":%u,"
        "\"cir_kbps\":%u,\"pir_kbps\":%u,"
        "\"frag_drop\":%d,\"corrupt_percent\":%u,"
        "\"reorder_ms\":%u,\"reorder_prob\":%u,"
        "\"line_prefer\":\"%s\"}}",
        r->id, name_esc, r->enabled,
        r->priority, (unsigned)r->cls, r->direction,
        r->proto,
        r->src_port_min, r->src_port_max,
        r->dst_port_min, r->dst_port_max,
        r->size_min, r->size_max,
        r->delay_ms, r->jitter_ms,
        r->sched_level, r->sched_weight,
        r->block, r->drop_percent,
        r->cir_kbps, r->pir_kbps,
        r->frag_drop, r->corrupt_percent,
        r->reorder_ms, r->reorder_prob,
        r->line_prefer);

    return WQE_OK;
}

/* ─── GET /flows ─── */
static WQE_STATUS builtin_get_flows(const char *method, const char *path,
                                      const JSON_VALUE *body,
                                      char *resp, uint32_t resp_sz)
{
    (VOID)method; (VOID)path; (VOID)body;

    WQE_FLOW_SNAPSHOT snap[128];
    uint32_t n = WqeFlowSnapshot(snap, 128, WQE_CLASS_UNKNOWN,
                                  UINT32_MAX, 0);

    uint32_t pos = 0;
    int rc = _snprintf_s(resp + pos, resp_sz - pos, _TRUNCATE,
                           "{\"ok\":true,\"count\":%u,\"flows\":[", n);
    if (rc < 0) return ctrl_write_error(resp, resp_sz, "overflow", -1);
    pos += (uint32_t)rc;

    for (uint32_t i = 0; i < n && pos + 256 < resp_sz; i++) {
        const WQE_FLOW_SNAPSHOT *f = &snap[i];
        char sip[24], dip[24];
        WqeFormatIp(f->tuple.src_ip, sip, sizeof(sip));
        WqeFormatIp(f->tuple.dst_ip, dip, sizeof(dip));

        rc = _snprintf_s(resp + pos, resp_sz - pos, _TRUNCATE,
            "%s{\"sip\":\"%s\",\"dip\":\"%s\","
            "\"sport\":%u,\"dport\":%u,\"proto\":%u,"
            "\"cls\":%u,\"pkts_in\":%llu,\"pkts_out\":%llu,"
            "\"bytes_in\":%llu,\"bytes_out\":%llu,"
            "\"pps_in\":%u,\"pps_out\":%u,"
            "\"rtt_ms\":%u,\"state\":%u,"
            "\"line_id\":%u}",
            i == 0 ? "" : ",",
            sip, dip,
            f->tuple.src_port, f->tuple.dst_port, f->tuple.proto,
            f->cls,
            (unsigned long long)f->pkt_in,
            (unsigned long long)f->pkt_out,
            (unsigned long long)f->bytes_in,
            (unsigned long long)f->bytes_out,
            f->pps_in, f->pps_out,
            f->rtt_ms, f->tcp_state,
            f->line_assigned);
        if (rc < 0) break;
        pos += (uint32_t)rc;
    }

    _snprintf_s(resp + pos, resp_sz - pos, _TRUNCATE, "]}");
    return WQE_OK;
}

/* ─── PUT /rule/{id} ─── */
static WQE_STATUS builtin_put_rule(const char *method, const char *path,
                                     const JSON_VALUE *body,
                                     char *resp, uint32_t resp_sz)
{
    (VOID)method;
    if (!body || body->type != 4) {
        return ctrl_write_error(resp, resp_sz, "body_required", -1);
    }

    /* Parse rule ID from path */
    const char *id_str = path + 6;
    uint32_t rule_id = (uint32_t)strtoul(id_str, NULL, 10);
    if (rule_id == 0) return ctrl_write_error(resp, resp_sz, "bad_id", -1);

    WQE_POLICY *pol = WqePolicyGlobal();
    if (!pol) return ctrl_write_error(resp, resp_sz, "no_policy", -1);

    /* Iterate body keys and patch rule */
    uint32_t applied = 0;
    uint32_t failed = 0;

    for (uint32_t i = 0; i < body->v.obj.count; i++) {
        const char *key = body->v.obj.keys[i];
        const JSON_VALUE *val = body->v.obj.vals[i];

        char value_buf[128];
        if (val->type == 3) {
            WqeStrCopy(value_buf, sizeof(value_buf), val->v.str);
        } else if (val->type == 2) {
            _snprintf_s(value_buf, sizeof(value_buf), _TRUNCATE,
                         "%.0f", val->v.n);
        } else if (val->type == 1) {
            WqeStrCopy(value_buf, sizeof(value_buf),
                        val->v.b ? "1" : "0");
        } else {
            failed++;
            continue;
        }

        WQE_STATUS s = WqePolicyPatchRule(pol, rule_id, key, value_buf);
        if (s == WQE_OK) applied++;
        else failed++;
    }

    _snprintf_s(resp, resp_sz, _TRUNCATE,
        "{\"ok\":true,\"rule_id\":%u,\"applied\":%u,\"failed\":%u}",
        rule_id, applied, failed);
    return WQE_OK;
}

/* ─── PUT /global/{key} ─── */
static WQE_STATUS builtin_put_global(const char *method, const char *path,
                                       const JSON_VALUE *body,
                                       char *resp, uint32_t resp_sz)
{
    (VOID)method;
    if (!body || body->type != 4) {
        return ctrl_write_error(resp, resp_sz, "body_required", -1);
    }

    /* Path: "/global/{key}" — but also support body with multiple keys */
    const char *key = path + 8;   /* skip "/global/" */

    uint32_t applied = 0;
    uint32_t failed = 0;

    if (key[0]) {
        /* Single key from path — value must come from body[value] or body[key] */
        JSON_VALUE *v = json_obj_get(body, "value");
        if (!v) v = json_obj_get(body, key);
        if (v) {
            char val_buf[128];
            if (v->type == 3) WqeStrCopy(val_buf, sizeof(val_buf), v->v.str);
            else if (v->type == 2) _snprintf_s(val_buf, sizeof(val_buf),
                                                 _TRUNCATE, "%.0f", v->v.n);
            else if (v->type == 1) WqeStrCopy(val_buf, sizeof(val_buf),
                                                v->v.b ? "1" : "0");
            else val_buf[0] = 0;

            if (val_buf[0]) {
                if (WqeConfigSetGlobalField(key, val_buf) == WQE_OK) applied++;
                else failed++;
            }
        }
    } else {
        /* Multiple keys in body */
        for (uint32_t i = 0; i < body->v.obj.count; i++) {
            const char *k = body->v.obj.keys[i];
            const JSON_VALUE *v = body->v.obj.vals[i];
            char val_buf[128];
            if (v->type == 3) WqeStrCopy(val_buf, sizeof(val_buf), v->v.str);
            else if (v->type == 2) _snprintf_s(val_buf, sizeof(val_buf),
                                                 _TRUNCATE, "%.0f", v->v.n);
            else if (v->type == 1) WqeStrCopy(val_buf, sizeof(val_buf),
                                                v->v.b ? "1" : "0");
            else continue;

            if (WqeConfigSetGlobalField(k, val_buf) == WQE_OK) applied++;
            else failed++;
        }
    }

    _snprintf_s(resp, resp_sz, _TRUNCATE,
        "{\"ok\":true,\"applied\":%u,\"failed\":%u}",
        applied, failed);
    return WQE_OK;
}

/* ─── PUT /detection/{flag} ─── */
static WQE_STATUS builtin_put_detection(const char *method, const char *path,
                                          const JSON_VALUE *body,
                                          char *resp, uint32_t resp_sz)
{
    (VOID)method; (VOID)path;
    if (!body || body->type != 4) {
        return ctrl_write_error(resp, resp_sz, "body_required", -1);
    }

    uint32_t applied = 0;
    uint32_t failed = 0;

    for (uint32_t i = 0; i < body->v.obj.count; i++) {
        const char *flag = body->v.obj.keys[i];
        const JSON_VALUE *v = body->v.obj.vals[i];
        int value = (int)json_as_num(v, 0);

        if (WqeConfigSetDetectionFlag(flag, value) == WQE_OK) applied++;
        else failed++;
    }

    _snprintf_s(resp, resp_sz, _TRUNCATE,
        "{\"ok\":true,\"applied\":%u,\"failed\":%u}",
        applied, failed);
    return WQE_OK;
}

/* ─── PUT /aqm/{key} ─── */
static WQE_STATUS builtin_put_aqm(const char *method, const char *path,
                                    const JSON_VALUE *body,
                                    char *resp, uint32_t resp_sz)
{
    (VOID)method;
    if (!body || body->type != 4) {
        return ctrl_write_error(resp, resp_sz, "body_required", -1);
    }

    const char *path_key = (path[5]) ? (path + 5) : NULL;   /* skip "/aqm/" */

    uint32_t applied = 0;
    uint32_t failed = 0;

    if (path_key && path_key[0]) {
        JSON_VALUE *v = json_obj_get(body, "value");
        if (v) {
            char val_buf[128];
            if (v->type == 3) WqeStrCopy(val_buf, sizeof(val_buf), v->v.str);
            else if (v->type == 2) _snprintf_s(val_buf, sizeof(val_buf),
                                                 _TRUNCATE, "%.0f", v->v.n);
            else val_buf[0] = 0;

            if (val_buf[0] &&
                WqeConfigSetAqmField(path_key, val_buf) == WQE_OK) applied++;
            else failed++;
        }
    } else {
        for (uint32_t i = 0; i < body->v.obj.count; i++) {
            const char *k = body->v.obj.keys[i];
            const JSON_VALUE *v = body->v.obj.vals[i];
            char val_buf[128];
            if (v->type == 3) WqeStrCopy(val_buf, sizeof(val_buf), v->v.str);
            else if (v->type == 2) _snprintf_s(val_buf, sizeof(val_buf),
                                                 _TRUNCATE, "%.0f", v->v.n);
            else continue;

            if (WqeConfigSetAqmField(k, val_buf) == WQE_OK) applied++;
            else failed++;
        }
    }

    _snprintf_s(resp, resp_sz, _TRUNCATE,
        "{\"ok\":true,\"applied\":%u,\"failed\":%u}",
        applied, failed);
    return WQE_OK;
}

/* ─── PUT /sched/{key} ─── */
static WQE_STATUS builtin_put_sched(const char *method, const char *path,
                                      const JSON_VALUE *body,
                                      char *resp, uint32_t resp_sz)
{
    (VOID)method;
    if (!body || body->type != 4) {
        return ctrl_write_error(resp, resp_sz, "body_required", -1);
    }

    const char *path_key = path[6] ? (path + 6) : NULL;

    uint32_t applied = 0;
    uint32_t failed = 0;

    if (path_key && path_key[0]) {
        JSON_VALUE *v = json_obj_get(body, "value");
        if (v) {
            char val_buf[128];
            if (v->type == 3) WqeStrCopy(val_buf, sizeof(val_buf), v->v.str);
            else if (v->type == 2) _snprintf_s(val_buf, sizeof(val_buf),
                                                 _TRUNCATE, "%.0f", v->v.n);
            else val_buf[0] = 0;

            if (val_buf[0] &&
                WqeConfigSetSchedField(path_key, val_buf) == WQE_OK) applied++;
            else failed++;
        }
    } else {
        for (uint32_t i = 0; i < body->v.obj.count; i++) {
            const char *k = body->v.obj.keys[i];
            const JSON_VALUE *v = body->v.obj.vals[i];
            char val_buf[128];
            if (v->type == 3) WqeStrCopy(val_buf, sizeof(val_buf), v->v.str);
            else if (v->type == 2) _snprintf_s(val_buf, sizeof(val_buf),
                                                 _TRUNCATE, "%.0f", v->v.n);
            else continue;

            if (WqeConfigSetSchedField(k, val_buf) == WQE_OK) applied++;
            else failed++;
        }
    }

    _snprintf_s(resp, resp_sz, _TRUNCATE,
        "{\"ok\":true,\"applied\":%u,\"failed\":%u}",
        applied, failed);
    return WQE_OK;
}

/* ─── PUT /line/{id}/{key} ─── */
static WQE_STATUS builtin_put_line(const char *method, const char *path,
                                     const JSON_VALUE *body,
                                     char *resp, uint32_t resp_sz)
{
    (VOID)method;
    if (!body || body->type != 4) {
        return ctrl_write_error(resp, resp_sz, "body_required", -1);
    }

    /* Path: "/line/{id}/{key}" OR "/line/{id}" with body {key:value} */
    const char *p = path + 6;   /* skip "/line/" */
    uint32_t line_id = (uint32_t)strtoul(p, (char **)&p, 10);
    while (*p == '/') p++;
    const char *key = (*p) ? p : NULL;

    uint32_t applied = 0;
    uint32_t failed = 0;

    if (key && key[0]) {
        JSON_VALUE *v = json_obj_get(body, "value");
        if (v) {
            char val_buf[128];
            if (v->type == 3) WqeStrCopy(val_buf, sizeof(val_buf), v->v.str);
            else if (v->type == 2) _snprintf_s(val_buf, sizeof(val_buf),
                                                 _TRUNCATE, "%.0f", v->v.n);
            else val_buf[0] = 0;

            if (val_buf[0] &&
                WqeConfigSetLineField(line_id, key, val_buf) == WQE_OK) applied++;
            else failed++;
        }
    } else {
        for (uint32_t i = 0; i < body->v.obj.count; i++) {
            const char *k = body->v.obj.keys[i];
            const JSON_VALUE *v = body->v.obj.vals[i];
            char val_buf[128];
            if (v->type == 3) WqeStrCopy(val_buf, sizeof(val_buf), v->v.str);
            else if (v->type == 2) _snprintf_s(val_buf, sizeof(val_buf),
                                                 _TRUNCATE, "%.0f", v->v.n);
            else continue;

            if (WqeConfigSetLineField(line_id, k, val_buf) == WQE_OK) applied++;
            else failed++;
        }
    }

    _snprintf_s(resp, resp_sz, _TRUNCATE,
        "{\"ok\":true,\"line_id\":%u,\"applied\":%u,\"failed\":%u}",
        line_id, applied, failed);
    return WQE_OK;
}

/* ─── POST /reload ─── */
static WQE_STATUS builtin_post_reload(const char *method, const char *path,
                                        const JSON_VALUE *body,
                                        char *resp, uint32_t resp_sz)
{
    (VOID)method; (VOID)path;

    /* Reload config from file if specified in body, else from current */
    const char *path_arg = NULL;
    if (body && body->type == 4) {
        JSON_VALUE *v = json_obj_get(body, "path");
        if (v && v->type == 3) path_arg = v->v.str;
    }

    const WQE_CONFIG *cur = WqeConfigGet();
    if (!path_arg && cur) path_arg = cur->source_path;

    if (!path_arg) return ctrl_write_error(resp, resp_sz, "no_path", -1);

    WQE_STATUS s = WqeConfigReload(path_arg);

    /* Also reload policy */
    if (s == WQE_OK) {
        WQE_POLICY *pol = WqePolicyGlobal();
        const WQE_CONFIG *newcfg = WqeConfigGet();
        if (pol && newcfg) {
            WqePolicyReload(pol, newcfg);
        }
    }

    _snprintf_s(resp, resp_sz, _TRUNCATE,
                 "{\"ok\":%s,\"path\":\"%s\"}",
                 s == WQE_OK ? "true" : "false", path_arg);
    return s;
}

/* ─── POST /profile/switch ─── */
static WQE_STATUS builtin_post_profile_switch(const char *method,
                                                 const char *path,
                                                 const JSON_VALUE *body,
                                                 char *resp, uint32_t resp_sz)
{
    (VOID)method; (VOID)path;
    if (!body || body->type != 4) {
        return ctrl_write_error(resp, resp_sz, "body_required", -1);
    }

    JSON_VALUE *name_v = json_obj_get(body, "name");
    if (!name_v || name_v->type != 3) {
        return ctrl_write_error(resp, resp_sz, "name_required", -1);
    }

    WQE_PROFILES *pm = WqeProfilesGlobal();
    if (!pm) return ctrl_write_error(resp, resp_sz, "no_profiles", -1);

    int rc = WqeProfilesActivate(pm, name_v->v.str, WQE_TRIGGER_MANUAL, 1);

    _snprintf_s(resp, resp_sz, _TRUNCATE,
                 "{\"ok\":%s,\"profile\":\"%s\",\"rc\":%d}",
                 rc == WQE_PROFILE_RC_OK ? "true" : "false",
                 name_v->v.str, rc);
    return (rc == WQE_PROFILE_RC_OK) ? WQE_OK : WQE_ERR_GENERIC;
}

/* ─── POST /stats/reset ─── */
static WQE_STATUS builtin_post_stats_reset(const char *method,
                                              const char *path,
                                              const JSON_VALUE *body,
                                              char *resp, uint32_t resp_sz)
{
    (VOID)method; (VOID)path; (VOID)body;

    WQE_STATS *st = WqeStatsGlobal();
    if (st) WqeStatsReset(st);

    _snprintf_s(resp, resp_sz, _TRUNCATE, "{\"ok\":true}");
    return WQE_OK;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 8 — Command dispatch
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * Request format (single line JSON):
 *   { "method":"GET|PUT|POST|DELETE", "path":"/status", "body":{...} }
 *
 * Response format (single line JSON):
 *   { "ok":true|false, ... }
 */

static WQE_STATUS dispatch_request(const char *req, uint32_t req_len,
                                     char *resp, uint32_t resp_sz)
{
    InterlockedIncrement64(&g_ctrl.requests_total);

    PARSER ps;
    ps.p = req;
    ps.end = req + req_len;
    ps.depth = 0;

    JSON_VALUE *root = json_parse_value(&ps);
    if (!root || root->type != 4) {
        json_free(root);
        InterlockedIncrement64(&g_ctrl.requests_err);
        return ctrl_write_error(resp, resp_sz, "invalid_json", -1);
    }

    const char *method = json_as_str(json_obj_get(root, "method"), "GET");
    const char *path = json_as_str(json_obj_get(root, "path"), "/status");
    const JSON_VALUE *body = json_obj_get(root, "body");

    /* ─── Try user handlers first ─── */
    WQE_STATUS rc = WQE_ERR_NOTFOUND;
    EnterCriticalSection(&g_ctrl.lock);
    for (uint32_t i = 0; i < g_ctrl.handler_count; i++) {
        if (WqeStrCaseCmp(g_ctrl.handlers[i].path, path) == 0) {
            WQE_JSON_HANDLER fn = g_ctrl.handlers[i].fn;
            void *user = g_ctrl.handlers[i].user;
            LeaveCriticalSection(&g_ctrl.lock);
            rc = fn(path, req, resp, resp_sz, user);
            goto done;
        }
    }
    LeaveCriticalSection(&g_ctrl.lock);

    /* ─── Then builtins ─── */
    for (uint32_t i = 0; g_builtins[i].method; i++) {
        if (WqeStrCaseCmp(g_builtins[i].method, method) != 0) continue;

        const char *prefix = g_builtins[i].path_prefix;
        size_t plen = strlen(prefix);

        int match = 0;
        if (plen > 0 && prefix[plen - 1] == '/') {
            /* prefix ends with slash → prefix match */
            if (strncmp(path, prefix, plen) == 0) match = 1;
        } else {
            /* exact match */
            if (WqeStrCaseCmp(path, prefix) == 0) match = 1;
        }

        if (match) {
            rc = g_builtins[i].fn(method, path, body, resp, resp_sz);
            goto done;
        }
    }

    rc = ctrl_write_error(resp, resp_sz, "not_found", -1);

done:
    json_free(root);

    if (rc == WQE_OK) {
        InterlockedIncrement64(&g_ctrl.requests_ok);
    } else {
        InterlockedIncrement64(&g_ctrl.requests_err);
    }

    return rc;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 9 — Named pipe server
 * ═══════════════════════════════════════════════════════════════════════ */

static BOOL read_request(HANDLE pipe, char *buf, uint32_t buf_sz,
                           uint32_t *out_len)
{
    DWORD total = 0;
    DWORD chunk = 0;

    /* Read until '\n' or EOF */
    while (total + 1 < buf_sz) {
        if (!ReadFile(pipe, buf + total, buf_sz - total - 1,
                       &chunk, NULL)) {
            DWORD err = GetLastError();
            if (err == ERROR_BROKEN_PIPE || err == ERROR_PIPE_NOT_CONNECTED) {
                return FALSE;
            }
            return FALSE;
        }
        if (chunk == 0) return FALSE;

        /* Scan for newline */
        for (DWORD i = 0; i < chunk; i++) {
            if (buf[total + i] == '\n') {
                buf[total + i] = 0;
                *out_len = total + i;
                return TRUE;
            }
        }

        total += chunk;
    }

    buf[buf_sz - 1] = 0;
    *out_len = buf_sz - 1;
    return TRUE;
}

static BOOL write_response(HANDLE pipe, const char *resp) {
    size_t len = strlen(resp);
    DWORD written = 0;

    if (!WriteFile(pipe, resp, (DWORD)len, &written, NULL)) {
        return FALSE;
    }
    /* Terminator */
    WriteFile(pipe, "\n", 1, &written, NULL);
    FlushFileBuffers(pipe);
    return TRUE;
}

static DWORD WINAPI pipe_thread_proc(LPVOID param) {
    (VOID)param;

    char *req_buf = (char *)WqeAlloc(CTRL_PIPE_BUFSIZE);
    char *resp_buf = (char *)WqeAlloc(CTRL_PIPE_BUFSIZE);
    if (!req_buf || !resp_buf) {
        if (req_buf) WqeFree(req_buf);
        if (resp_buf) WqeFree(resp_buf);
        return 0;
    }

    while (!InterlockedCompareExchange(&g_ctrl.stop, 0, 0)) {
        HANDLE conn = CreateNamedPipeA(
            g_ctrl.pipe_name,
            PIPE_ACCESS_DUPLEX,
            PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_WAIT,
            PIPE_UNLIMITED_INSTANCES,
            CTRL_PIPE_BUFSIZE, CTRL_PIPE_BUFSIZE,
            CTRL_READ_TIMEOUT_MS, NULL);

        if (conn == INVALID_HANDLE_VALUE) {
            Sleep(200);
            continue;
        }

        BOOL ok = ConnectNamedPipe(conn, NULL) ?
                  TRUE : (GetLastError() == ERROR_PIPE_CONNECTED);

        if (!ok) {
            CloseHandle(conn);
            continue;
        }

        /* Read request */
        uint32_t req_len = 0;
        if (read_request(conn, req_buf, CTRL_PIPE_BUFSIZE, &req_len)) {
            memset(resp_buf, 0, CTRL_PIPE_BUFSIZE);
            dispatch_request(req_buf, req_len, resp_buf,
                              CTRL_PIPE_BUFSIZE);
            write_response(conn, resp_buf);
        }

        DisconnectNamedPipe(conn);
        CloseHandle(conn);
    }

    WqeFree(req_buf);
    WqeFree(resp_buf);
    return 0;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 10 — Lifecycle
 * ═══════════════════════════════════════════════════════════════════════ */

WQE_STATUS WqeControlInit(const char *pipe_name) {
    if (InterlockedCompareExchange(&g_ctrl.initialized, 0, 0)) {
        return WQE_OK;
    }

    memset(&g_ctrl, 0, sizeof(g_ctrl));
    InitializeCriticalSection(&g_ctrl.lock);

    const char *name = pipe_name && pipe_name[0]
                     ? pipe_name : WQE_CONTROL_PIPE_DEFAULT;
    WqeStrCopy(g_ctrl.pipe_name, sizeof(g_ctrl.pipe_name), name);

    g_ctrl.start_ms = wqe_now_ms();

    InterlockedExchange(&g_ctrl.initialized, 1);
    InterlockedExchange(&g_ctrl.stop, 0);

    /* Start pipe thread */
    g_ctrl.thread = CreateThread(NULL, 0, pipe_thread_proc, NULL, 0, NULL);
    if (!g_ctrl.thread) {
        DeleteCriticalSection(&g_ctrl.lock);
        InterlockedExchange(&g_ctrl.initialized, 0);
        return WQE_ERR_GENERIC;
    }

    WqeLog(WQE_LOG_INFO, "Control plane started on pipe %s", name);
    return WQE_OK;
}

VOID WqeControlShutdown(void) {
    if (!InterlockedCompareExchange(&g_ctrl.initialized, 0, 0)) return;

    InterlockedExchange(&g_ctrl.stop, 1);

    /* Unblock pending ConnectNamedPipe by opening and closing */
    {
        HANDLE h = CreateFileA(g_ctrl.pipe_name, GENERIC_READ | GENERIC_WRITE,
                                0, NULL, OPEN_EXISTING, 0, NULL);
        if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
    }

    if (g_ctrl.thread) {
        WaitForSingleObject(g_ctrl.thread, 3000);
        CloseHandle(g_ctrl.thread);
        g_ctrl.thread = NULL;
    }

    DeleteCriticalSection(&g_ctrl.lock);
    InterlockedExchange(&g_ctrl.initialized, 0);
    WqeLog(WQE_LOG_INFO, "Control plane stopped");
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 11 — Handler registration
 * ═══════════════════════════════════════════════════════════════════════ */

WQE_STATUS WqeControlRegister(const char *path, WQE_JSON_HANDLER h,
                                void *user)
{
    if (!path || !h) return WQE_ERR_PARAM;
    if (!InterlockedCompareExchange(&g_ctrl.initialized, 0, 0)) {
        WqeControlInit(NULL);
    }

    EnterCriticalSection(&g_ctrl.lock);
    if (g_ctrl.handler_count >= CTRL_MAX_HANDLERS) {
        LeaveCriticalSection(&g_ctrl.lock);
        return WQE_ERR_FULL;
    }
    WqeStrCopy(g_ctrl.handlers[g_ctrl.handler_count].path,
                sizeof(g_ctrl.handlers[0].path), path);
    g_ctrl.handlers[g_ctrl.handler_count].fn = h;
    g_ctrl.handlers[g_ctrl.handler_count].user = user;
    g_ctrl.handler_count++;
    LeaveCriticalSection(&g_ctrl.lock);
    return WQE_OK;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 12 — Programmatic API (no pipe)
 * ═══════════════════════════════════════════════════════════════════════ */

WQE_STATUS WqeControlSetRuleField(uint32_t rule_id,
                                    const char *key,
                                    const char *value)
{
    if (!key || !value) return WQE_ERR_PARAM;
    WQE_POLICY *pol = WqePolicyGlobal();
    if (!pol) return WQE_ERR_NOT_READY;
    return WqePolicyPatchRule(pol, rule_id, key, value);
}

WQE_STATUS WqeControlSetGlobalField(const char *key, const char *value) {
    if (!key || !value) return WQE_ERR_PARAM;
    return WqeConfigSetGlobalField(key, value);
}

WQE_STATUS WqeControlSetDetectionFlag(const char *flag, int value) {
    if (!flag) return WQE_ERR_PARAM;
    return WqeConfigSetDetectionFlag(flag, value);
}

WQE_STATUS WqeControlSetAqmField(const char *key, const char *value) {
    if (!key || !value) return WQE_ERR_PARAM;
    return WqeConfigSetAqmField(key, value);
}

WQE_STATUS WqeControlSetSchedField(const char *key, const char *value) {
    if (!key || !value) return WQE_ERR_PARAM;
    return WqeConfigSetSchedField(key, value);
}

WQE_STATUS WqeControlSetLineField(uint32_t line_id, const char *key,
                                    const char *value)
{
    if (!key || !value) return WQE_ERR_PARAM;
    return WqeConfigSetLineField(line_id, key, value);
}

WQE_STATUS WqeControlGetStatusJson(char *out, uint32_t out_sz) {
    if (!out) return WQE_ERR_PARAM;
    return builtin_get_status("GET", "/status", NULL, out, out_sz);
}

WQE_STATUS WqeControlGetRulesJson(char *out, uint32_t out_sz) {
    if (!out) return WQE_ERR_PARAM;
    return builtin_get_rules("GET", "/rules", NULL, out, out_sz);
}

WQE_STATUS WqeControlGetFlowsJson(char *out, uint32_t out_sz) {
    if (!out) return WQE_ERR_PARAM;
    return builtin_get_flows("GET", "/flows", NULL, out, out_sz);
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 13 — Direct request dispatch (for testing)
 * ═══════════════════════════════════════════════════════════════════════ */

WQE_STATUS WqeControlDispatch(const char *request_json,
                                char *resp, uint32_t resp_sz)
{
    if (!request_json || !resp) return WQE_ERR_PARAM;
    return dispatch_request(request_json, (uint32_t)strlen(request_json),
                              resp, resp_sz);
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 14 — Stats / debug
 * ═══════════════════════════════════════════════════════════════════════ */

WQE_STATUS WqeControlStatsJson(char *out, uint32_t out_sz) {
    if (!out) return WQE_ERR_PARAM;

    int n = _snprintf_s(out, out_sz, _TRUNCATE,
        "{\"uptime_ms\":%llu,"
        "\"requests_total\":%lld,"
        "\"requests_ok\":%lld,"
        "\"requests_err\":%lld,"
        "\"events_broadcast\":%lld,"
        "\"handlers\":%u,"
        "\"subscribers\":%u}",
        (unsigned long long)(wqe_now_ms() - g_ctrl.start_ms),
        (long long)WQE_ATOMIC_GET64(&g_ctrl.requests_total),
        (long long)WQE_ATOMIC_GET64(&g_ctrl.requests_ok),
        (long long)WQE_ATOMIC_GET64(&g_ctrl.requests_err),
        (long long)WQE_ATOMIC_GET64(&g_ctrl.events_broadcast),
        g_ctrl.handler_count,
        (uint32_t)0);
    return (n > 0) ? WQE_OK : WQE_ERR_OVERFLOW;
}