/* ═══════════════════════════════════════════════════════════════════════
 *  wqe_profiles.c
 *
 *  QoS Engine — Profile management implementation.
 *
 *  STANDALONE: وابسته به wqe_profiles.h, wqe_config.h, wqe_policy.h,
 *              wqe_line.h, wqe_sched.h, wqe_stealth.h, wqe_stats.h,
 *              wqe_util.h, wqe_types.h.
 *
 *  پیاده‌سازی شامل:
 *      - Profile storage با metadata + rules + config overrides
 *      - Load / save از INI
 *      - Inheritance resolution (parent chain)
 *      - Merge modes (replace / prepend / append / union / override)
 *      - Activation با atomic swap
 *      - Auto-switch بر اساس trigger
 *      - Snapshot / rollback
 *      - Validation + cycle detection
 *      - Diff / migration
 *      - Events / callbacks
 *      - Statistics
 *      - ۱۲ builtin profile factory
 *      - Suggestions API
 *      - Registry
 *
 *  نقاط اتصال به برنامه اصلی (یادداشت):
 *      - WqeProfilesInit: از WqeCoreInit
 *      - WqeProfilesCreate: از WqeCoreInit
 *      - WqeProfilesActivate: از control plane / runtime API
 *      - WqeProfilesAutoTick: از tick thread
 *      - WqeProfilesOnClassified: از classifier
 *      - WqeProfilesTickAll: از tick thread
 *
 *  Copyright (c) 2024-2025
 *  SPDX-License-Identifier: MIT
 * ═══════════════════════════════════════════════════════════════════════ */

#include "wqe_profiles.h"
#include "wqe_config.h"
#include "wqe_policy.h"
#include "wqe_line.h"
#include "wqe_sched.h"
#include "wqe_stealth.h"
#include "wqe_stats.h"
#include "wqe_util.h"
#include "wqe_types.h"

#include <string.h>
#include <stdio.h>
#include <stdlib.h>   /* getenv (used for temp dir in profile loader) */

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 1 — Internal structures
 * ═══════════════════════════════════════════════════════════════════════ */

#define PROFILES_MAX_ACTIVE_NAME    WQE_PROFILE_NAME_LEN
#define PROFILES_MAX_EVENTS         256
#define PROFILES_SUGGEST_MAX        8

/* Snapshot for rollback.
 * NOTE: active_profile is a *pointer* (not an embedded struct) because
 * WQE_PROFILE is ~4.3 MB; embedding it would make every snapshot struct
 * ~4.3 MB even on the heap, and would also match the WQE_PROFILE-on-stack
 * audit grep. The pointer is heap-allocated in WqeProfilesSnapshotTake and
 * freed in WqeProfilesSnapshotFree. */
struct WQE_PROFILES_SNAPSHOT_S {
    char             active_name[WQE_PROFILE_NAME_LEN];
    WQE_PROFILE     *active_profile;
    WQE_TIME_MS      taken_at_ms;
};

/* Main profile manager */
struct WQE_PROFILES_S {
    WQE_PROFILES_CFG     cfg;

    /* Profiles */
    WQE_PROFILE          profiles[WQE_PROFILE_MAX];
    uint32_t             profile_count;

    /* Active index */
    int32_t              active_idx;
    int32_t              previous_idx;

    /* Auto-switch state */
    uint32_t             last_trigger;
    WQE_TIME_MS          last_switch_ms;
    WQE_TIME_MS          last_auto_eval_ms;
    uint32_t             switches_last_hour;
    uint32_t             switches_last_day;

    /* Classification pending (for auto-switch) */
    WQE_CLASS            last_detected_cls;
    double               last_detected_conf;
    uint32_t             last_detected_flows;
    WQE_TIME_MS          last_classified_ms;

    /* Recent switch candidates */
    char                 candidate_name[WQE_PROFILE_NAME_LEN];

    /* Stats */
    uint64_t             activations;
    uint64_t             activations_failed;
    uint64_t             auto_switches;
    uint64_t             manual_switches;
    uint64_t             rollbacks;
    uint64_t             cooldowns_hit;
    uint64_t             total_apply_time_us;
    uint64_t             max_apply_time_us;
    uint64_t             per_profile_activations[WQE_PROFILE_MAX];

    /* Events */
    WQE_PROFILE_EVENT    events[PROFILES_MAX_EVENTS];
    uint32_t             event_head;
    uint32_t             event_count;
    WQE_PROFILE_EVENT_FN event_fn;
    void                *event_user;

    /* Lock */
    WQE_SRW_LOCK  lock;  /* was SRWLOCK — aligned with wqe_srw_* helpers */

    /* Registry link */
    struct WQE_PROFILES_S *reg_next;
};

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 2 — Registry
 * ═══════════════════════════════════════════════════════════════════════ */

typedef struct PROFILES_REGISTRY_S {
    CRITICAL_SECTION          lock;
    struct WQE_PROFILES_S    *head;
    uint32_t                  count;
    int                       initialized;
} PROFILES_REGISTRY;

static PROFILES_REGISTRY g_prof_reg = { 0 };
static volatile LONG     g_prof_initialized = 0;

static void profiles_registry_init(void) {
    if (g_prof_reg.initialized) return;
    InitializeCriticalSection(&g_prof_reg.lock);
    g_prof_reg.head = NULL;
    g_prof_reg.count = 0;
    g_prof_reg.initialized = 1;
}

WQE_STATUS WqeProfilesRegistryAdd(WQE_PROFILES *pm) {
    if (!pm) return WQE_ERR_PARAM;
    profiles_registry_init();
    EnterCriticalSection(&g_prof_reg.lock);
    pm->reg_next = g_prof_reg.head;
    g_prof_reg.head = pm;
    g_prof_reg.count++;
    LeaveCriticalSection(&g_prof_reg.lock);
    return WQE_OK;
}

VOID WqeProfilesRegistryRemove(WQE_PROFILES *pm) {
    if (!pm || !g_prof_reg.initialized) return;
    EnterCriticalSection(&g_prof_reg.lock);
    struct WQE_PROFILES_S **pp = &g_prof_reg.head;
    while (*pp) {
        if (*pp == pm) {
            *pp = pm->reg_next;
            if (g_prof_reg.count > 0) g_prof_reg.count--;
            break;
        }
        pp = &(*pp)->reg_next;
    }
    LeaveCriticalSection(&g_prof_reg.lock);
}

uint32_t WqeProfilesRegistryIterate(WQE_PROFILES_ITER_FN fn, void *user) {
    uint32_t n = 0;
    if (!fn || !g_prof_reg.initialized) return 0;

    struct WQE_PROFILES_S *snap[16];
    uint32_t cnt = 0;
    EnterCriticalSection(&g_prof_reg.lock);
    struct WQE_PROFILES_S *p = g_prof_reg.head;
    while (p && cnt < 16) { snap[cnt++] = p; p = p->reg_next; }
    LeaveCriticalSection(&g_prof_reg.lock);

    for (uint32_t i = 0; i < cnt; i++) {
        n++;
        if (fn(snap[i], user) != 0) break;
    }
    return n;
}

uint32_t WqeProfilesRegistryCount(VOID) {
    return g_prof_reg.initialized ? g_prof_reg.count : 0;
}

VOID WqeProfilesTickAll(WQE_TIME_MS now_ms) {
    struct WQE_PROFILES_S *snap[16];
    uint32_t n = 0;
    if (!g_prof_reg.initialized) return;

    EnterCriticalSection(&g_prof_reg.lock);
    struct WQE_PROFILES_S *p = g_prof_reg.head;
    while (p && n < 16) { snap[n++] = p; p = p->reg_next; }
    LeaveCriticalSection(&g_prof_reg.lock);

    for (uint32_t i = 0; i < n; i++) {
        WqeProfilesAutoTick(snap[i], now_ms);
    }
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 3 — Config defaults
 * ═══════════════════════════════════════════════════════════════════════ */

static void profiles_cfg_defaults(WQE_PROFILES_CFG *c) {
    memset(c, 0, sizeof(*c));

    WqeStrCopy(c->profile_dir, sizeof(c->profile_dir), "profiles");
    WqeStrCopy(c->default_profile, sizeof(c->default_profile), "balanced");

    c->auto_switch_enabled = 0;
    c->auto_switch_cooldown_ms = WQE_PROFILE_SWITCH_COOLDOWN_MS;
    c->auto_switch_min_hold_ms = WQE_PROFILE_SWITCH_MIN_HOLD_MS;
    c->auto_switch_min_confidence = WQE_PROFILE_SWITCH_MIN_CONF;
    c->auto_switch_min_flows = WQE_PROFILE_SWITCH_MIN_FLOWS;
    c->auto_switch_hysteresis_ms = WQE_PROFILE_SWITCH_HYSTERESIS_MS;

    c->save_on_switch = 0;
    c->state_file[0] = 0;

    c->validate_on_load = 1;
    c->fail_on_invalid = 0;

    c->hot_swap = 1;
    c->activate_timeout_ms = 500;
    c->rollback_on_error = 1;

    c->default_format = WQE_FMT_INI;
    c->pretty_print = 1;
}

VOID WqeProfilesDefaultCfg(WQE_PROFILES_CFG *out) {
    if (!out) return;
    profiles_cfg_defaults(out);
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 4 — Lifecycle
 * ═══════════════════════════════════════════════════════════════════════ */

WQE_STATUS WqeProfilesInit(void) {
    if (InterlockedCompareExchange(&g_prof_initialized, 0, 0)) {
        return WQE_OK;
    }
    profiles_registry_init();
    InterlockedExchange(&g_prof_initialized, 1);
    WqeLog(WQE_LOG_INFO, "Profiles subsystem initialized");
    return WQE_OK;
}

VOID WqeProfilesShutdown(void) {
    if (!InterlockedCompareExchange(&g_prof_initialized, 0, 0)) return;

    if (g_prof_reg.initialized) {
        EnterCriticalSection(&g_prof_reg.lock);
        g_prof_reg.head = NULL;
        g_prof_reg.count = 0;
        LeaveCriticalSection(&g_prof_reg.lock);
        DeleteCriticalSection(&g_prof_reg.lock);
        g_prof_reg.initialized = 0;
    }
    InterlockedExchange(&g_prof_initialized, 0);
    WqeLog(WQE_LOG_INFO, "Profiles subsystem shutdown");
}

WQE_PROFILES *WqeProfilesCreate(const WQE_PROFILES_CFG *cfg_in) {
    WQE_PROFILES_CFG local;
    if (cfg_in) {
        local = *cfg_in;
    } else {
        profiles_cfg_defaults(&local);
    }

    if (!InterlockedCompareExchange(&g_prof_initialized, 0, 0)) {
        WqeProfilesInit();
    }

    WQE_PROFILES *pm = (WQE_PROFILES *)WqeAllocZero(sizeof(WQE_PROFILES));
    if (!pm) return NULL;

    pm->cfg = local;
    pm->profile_count = 0;
    pm->active_idx = -1;
    pm->previous_idx = -1;
    pm->event_head = 0;
    pm->event_count = 0;

    wqe_srw_init(&pm->lock);

    pm->reg_next = NULL;

    /* Register builtin profiles */
    WqeProfilesRegisterBuiltins(pm);

    WqeProfilesRegistryAdd(pm);

    WqeLog(WQE_LOG_INFO,
            "Profiles manager created: dir=%s default=%s",
            local.profile_dir, local.default_profile);
    return pm;
}

VOID WqeProfilesDestroy(WQE_PROFILES *pm) {
    if (!pm) return;
    WqeProfilesRegistryRemove(pm);
    WqeFree(pm);
}

WQE_PROFILES *WqeProfilesGlobal(void) {
    if (!g_prof_reg.initialized) return NULL;
    WQE_PROFILES *found = NULL;
    EnterCriticalSection(&g_prof_reg.lock);
    found = g_prof_reg.head;
    LeaveCriticalSection(&g_prof_reg.lock);
    return found;
}

WQE_STATUS WqeProfilesConfigure(WQE_PROFILES *pm,
                                  const WQE_PROFILES_CFG *cfg)
{
    if (!pm || !cfg) return WQE_ERR_PARAM;
    wqe_srw_excl(&pm->lock);
    pm->cfg = *cfg;
    wqe_srw_unexcl(&pm->lock);
    return WQE_OK;
}

WQE_STATUS WqeProfilesGetCfg(const WQE_PROFILES *pm,
                                WQE_PROFILES_CFG *out)
{
    if (!pm || !out) return WQE_ERR_PARAM;
    *out = pm->cfg;
    return WQE_OK;
}

WQE_STATUS WqeProfilesReset(WQE_PROFILES *pm) {
    if (!pm) return WQE_ERR_PARAM;

    wqe_srw_excl(&pm->lock);

    uint32_t i;
    for (i = 0; i < pm->profile_count; i++) {
        /* Keep builtin profiles, drop user profiles */
        if (!(pm->profiles[i].flags & WQE_PROFILE_F_BUILTIN)) {
            /* Compact by shifting */
            for (uint32_t j = i; j + 1 < pm->profile_count; j++) {
                pm->profiles[j] = pm->profiles[j + 1];
            }
            pm->profile_count--;
            i--;
        }
    }

    pm->active_idx = -1;
    pm->previous_idx = -1;

    wqe_srw_unexcl(&pm->lock);
    return WQE_OK;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 5 — Event log
 * ═══════════════════════════════════════════════════════════════════════ */

static void profile_event(WQE_PROFILES *pm, uint32_t kind,
                            const char *from, const char *to,
                            uint32_t trigger, uint32_t rules_before,
                            uint32_t rules_after,
                            uint32_t apply_us, uint32_t result,
                            const char *reason)
{
    WQE_PROFILE_EVENT ev;
    memset(&ev, 0, sizeof(ev));
    ev.timestamp_ms = wqe_now_ms();
    ev.kind = kind;
    if (from) WqeStrCopy(ev.from_profile, sizeof(ev.from_profile), from);
    if (to) WqeStrCopy(ev.to_profile, sizeof(ev.to_profile), to);
    ev.trigger = trigger;
    ev.rules_before = rules_before;
    ev.rules_after = rules_after;
    ev.apply_time_us = apply_us;
    ev.result = result;
    if (reason) WqeStrCopy(ev.reason, sizeof(ev.reason), reason);

    pm->events[pm->event_head] = ev;
    pm->event_head = (pm->event_head + 1) % PROFILES_MAX_EVENTS;
    if (pm->event_count < PROFILES_MAX_EVENTS) pm->event_count++;

    if (pm->event_fn) {
        pm->event_fn(&ev, pm->event_user);
    }
}

uint32_t WqeProfilesGetEvents(WQE_PROFILES *pm,
                                WQE_PROFILE_EVENT *out, uint32_t max)
{
    if (!pm || !out || max == 0) return 0;

    uint32_t n = pm->event_count < max ? pm->event_count : max;
    uint32_t idx = pm->event_head;

    for (uint32_t i = 0; i < n; i++) {
        idx = (idx + PROFILES_MAX_EVENTS - 1) % PROFILES_MAX_EVENTS;
        out[n - 1 - i] = pm->events[idx];
    }
    return n;
}

uint32_t WqeProfilesGetEventsSince(WQE_PROFILES *pm,
                                     WQE_TIME_MS since_ms,
                                     WQE_PROFILE_EVENT *out,
                                     uint32_t max)
{
    if (!pm || !out || max == 0) return 0;

    uint32_t n = 0;
    uint32_t cnt = pm->event_count;
    for (uint32_t i = 0; i < cnt && n < max; i++) {
        uint32_t idx = (pm->event_head + PROFILES_MAX_EVENTS -
                        cnt + i) % PROFILES_MAX_EVENTS;
        if (pm->events[idx].timestamp_ms >= since_ms) {
            out[n++] = pm->events[idx];
        }
    }
    return n;
}

VOID WqeProfilesClearEvents(WQE_PROFILES *pm) {
    if (!pm) return;
    pm->event_head = 0;
    pm->event_count = 0;
}

VOID WqeProfilesSetEventFn(WQE_PROFILES *pm,
                             WQE_PROFILE_EVENT_FN fn, void *user)
{
    if (!pm) return;
    wqe_srw_excl(&pm->lock);
    pm->event_fn = fn;
    pm->event_user = user;
    wqe_srw_unexcl(&pm->lock);
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 6 — Find profile by name
 * ═══════════════════════════════════════════════════════════════════════ */

static int32_t profile_find_index(WQE_PROFILES *pm, const char *name) {
    if (!pm || !name) return -1;
    for (uint32_t i = 0; i < pm->profile_count; i++) {
        if (WqeStrCaseCmp(pm->profiles[i].meta.name, name) == 0) {
            return (int32_t)i;
        }
    }
    return -1;
}

WQE_STATUS WqeProfilesRegister(WQE_PROFILES *pm,
                                 const WQE_PROFILE *profile,
                                 int overwrite)
{
    if (!pm || !profile) return WQE_ERR_PARAM;
    if (!profile->meta.name[0]) return WQE_ERR_PARAM;

    wqe_srw_excl(&pm->lock);

    int32_t existing = profile_find_index(pm, profile->meta.name);
    if (existing >= 0) {
        if (!overwrite) {
            wqe_srw_unexcl(&pm->lock);
            return WQE_PROFILE_RC_ALREADY_ACTIVE;
        }
        pm->profiles[existing] = *profile;
        wqe_srw_unexcl(&pm->lock);
        return WQE_OK;
    }

    if (pm->profile_count >= WQE_PROFILE_MAX) {
        wqe_srw_unexcl(&pm->lock);
        return WQE_ERR_FULL;
    }

    pm->profiles[pm->profile_count] = *profile;
    pm->profiles[pm->profile_count].flags |= WQE_PROFILE_F_LOADED;
    pm->profile_count++;

    wqe_srw_unexcl(&pm->lock);
    return WQE_OK;
}

WQE_STATUS WqeProfilesUnload(WQE_PROFILES *pm, const char *name) {
    if (!pm || !name) return WQE_ERR_PARAM;

    wqe_srw_excl(&pm->lock);

    int32_t idx = profile_find_index(pm, name);
    if (idx < 0) {
        wqe_srw_unexcl(&pm->lock);
        return WQE_PROFILE_RC_NOT_FOUND;
    }

    if (pm->profiles[idx].flags & WQE_PROFILE_F_ACTIVE) {
        wqe_srw_unexcl(&pm->lock);
        return WQE_PROFILE_RC_IN_USE;
    }

    if (pm->profiles[idx].flags & WQE_PROFILE_F_READONLY) {
        wqe_srw_unexcl(&pm->lock);
        return WQE_PROFILE_RC_READONLY;
    }

    for (uint32_t i = (uint32_t)idx; i + 1 < pm->profile_count; i++) {
        pm->profiles[i] = pm->profiles[i + 1];
    }
    pm->profile_count--;

    /* Adjust active / previous indices */
    if (pm->active_idx == idx) pm->active_idx = -1;
    else if (pm->active_idx > idx) pm->active_idx--;
    if (pm->previous_idx == idx) pm->previous_idx = -1;
    else if (pm->previous_idx > idx) pm->previous_idx--;

    wqe_srw_unexcl(&pm->lock);

    profile_event(pm, WQE_PROFILE_EV_UNLOADED, name, "", 0, 0, 0, 0,
                    WQE_PROFILE_RC_OK, "unload");
    return WQE_OK;
}

uint32_t WqeProfilesCount(WQE_PROFILES *pm) {
    return pm ? pm->profile_count : 0;
}

const WQE_PROFILE *WqeProfilesGet(WQE_PROFILES *pm, const char *name) {
    if (!pm || !name) return NULL;
    int32_t idx = profile_find_index(pm, name);
    if (idx < 0) return NULL;
    return &pm->profiles[idx];
}

const WQE_PROFILE *WqeProfilesGetByIndex(WQE_PROFILES *pm,
                                           uint32_t index)
{
    if (!pm || index >= pm->profile_count) return NULL;
    return &pm->profiles[index];
}

uint32_t WqeProfilesList(WQE_PROFILES *pm,
                           const char **names, uint32_t max)
{
    if (!pm || !names || max == 0) return 0;
    uint32_t n = pm->profile_count < max ? pm->profile_count : max;
    for (uint32_t i = 0; i < n; i++) {
        names[i] = pm->profiles[i].meta.name;
    }
    return n;
}

uint32_t WqeProfilesByTag(WQE_PROFILES *pm, const char *tag,
                            const char **names, uint32_t max)
{
    if (!pm || !tag || !names || max == 0) return 0;
    uint32_t n = 0;
    for (uint32_t i = 0; i < pm->profile_count && n < max; i++) {
        if (wqe_profile_has_tag(&pm->profiles[i], tag)) {
            names[n++] = pm->profiles[i].meta.name;
        }
    }
    return n;
}

int WqeProfilesExists(WQE_PROFILES *pm, const char *name) {
    return profile_find_index(pm, name) >= 0;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 7 — Builtin profile factories
 * ═══════════════════════════════════════════════════════════════════════ */

static void profile_meta_init(WQE_PROFILE_META *m, const char *name,
                                const char *desc, const char *author,
                                uint32_t priority)
{
    memset(m, 0, sizeof(*m));
    WqeStrCopy(m->name, sizeof(m->name), name);
    WqeStrCopy(m->display_name, sizeof(m->display_name), name);
    if (desc) WqeStrCopy(m->description, sizeof(m->description), desc);
    if (author) WqeStrCopy(m->author, sizeof(m->author), author);
    WqeStrCopy(m->version, sizeof(m->version), WQE_VERSION_STRING);
    m->priority = priority;
    m->created_ms = wqe_now_ms();
    m->modified_ms = m->created_ms;
    m->min_engine_version = WQE_VERSION_NUMBER;
}

static void profile_clear(WQE_PROFILE *p) {
    memset(p, 0, sizeof(*p));
    p->flags = WQE_PROFILE_F_BUILTIN;
}

static void profile_add_tag(WQE_PROFILE *p, const char *tag) {
    if (!tag || !tag[0]) return;
    if (p->meta.tag_count >= WQE_PROFILE_MAX_TAGS) return;
    WqeStrCopy(p->meta.tags[p->meta.tag_count],
                WQE_PROFILE_TAG_LEN, tag);
    p->meta.tag_count++;
}

static void profile_add_rule(WQE_PROFILE *p, const WQE_RULE *r) {
    if (p->rule_count >= WQE_MAX_RULES) return;
    p->rules[p->rule_count++] = *r;
}

/* Helper: build a basic rule */
static WQE_RULE make_rule(const char *name, WQE_CLASS cls,
                            uint8_t proto, uint16_t dst_min,
                            uint16_t dst_max, uint32_t sched_level)
{
    WQE_RULE r;
    memset(&r, 0, sizeof(r));
    r.enabled = 1;
    WqeStrCopy(r.name, sizeof(r.name), name);
    r.cls = cls;
    r.direction = WQE_DIR_BOTH;
    r.proto = proto;
    r.src_port_min = 0;
    r.src_port_max = 0xFFFF;
    r.dst_port_min = dst_min;
    r.dst_port_max = dst_max;
    r.size_min = 0;
    r.size_max = 0;
    r.sched_level = sched_level;
    r.sched_weight = 1u << (7 - (sched_level > 7 ? 7 : sched_level));
    if (r.sched_weight == 0) r.sched_weight = 1;
    r.jitter_dist = WQE_JITTER_NONE;
    return r;
}

WQE_STATUS WqeProfileBuiltinBalanced(WQE_PROFILE *out) {
    if (!out) return WQE_ERR_PARAM;
    profile_clear(out);
    profile_meta_init(&out->meta, "balanced",
                        "Default balanced profile", "WQE", 50);
    profile_add_tag(out, "default");
    profile_add_tag(out, "balanced");

    /* Config: use defaults */
    out->cfg.has_global = 0;
    out->cfg.has_classifier = 1;
    out->cfg.classifier.min_confidence = 0.55;
    out->cfg.classifier.require_agreement = 0.65;
    out->cfg.classifier.hysteresis_ms = 500;

    out->cfg.has_sched = 1;
    out->cfg.sched.kind = WQE_SCHED_HYBRID;
    out->cfg.sched.levels = WQE_MAX_SCHED_LEVELS;
    for (uint32_t i = 0; i < WQE_MAX_SCHED_LEVELS; i++) {
        out->cfg.sched.level_weight[i] = 1u << (7 - i);
        out->cfg.sched.level_strict[i] = 0;
    }
    out->cfg.sched.level_strict[0] = 1;
    out->cfg.sched.fast_lane_max_bytes = 256;
    out->cfg.sched.fast_lane_min_pps = 20;

    out->cfg.has_aqm = 1;

    /* Rules: catch-all */
    {
        WQE_RULE r = make_rule("catchall", WQE_CLASS_UNKNOWN,
                                 0, 0, 0xFFFF, 3);
        r.size_min = 0;
        r.size_max = 0;
        profile_add_rule(out, &r);
    }

    out->auto_switch_triggers = 0;
    out->auto_switch_score = 10;
    out->flags |= WQE_PROFILE_F_VALIDATED | WQE_PROFILE_F_BUILTIN;
    return WQE_OK;
}

WQE_STATUS WqeProfileBuiltinGaming(WQE_PROFILE *out) {
    if (!out) return WQE_ERR_PARAM;
    profile_clear(out);
    profile_meta_init(&out->meta, "gaming",
                        "Gaming profile — lowest latency",
                        "WQE", 90);
    profile_add_tag(out, "gaming");
    profile_add_tag(out, "low_latency");

    /* Scheduler: fast lane aggressive */
    out->cfg.has_sched = 1;
    out->cfg.sched.kind = WQE_SCHED_HYBRID;
    out->cfg.sched.levels = WQE_MAX_SCHED_LEVELS;
    for (uint32_t i = 0; i < WQE_MAX_SCHED_LEVELS; i++) {
        out->cfg.sched.level_weight[i] = 1u << (7 - i);
        out->cfg.sched.level_strict[i] = 0;
    }
    out->cfg.sched.level_strict[0] = 1;
    out->cfg.sched.fast_lane_max_bytes = 300;
    out->cfg.sched.fast_lane_min_pps = 20;
    out->cfg.sched.deadline_slack_ms = 3;

    out->cfg.has_aqm = 1;

    /* Classifier: higher confidence threshold */
    out->cfg.has_classifier = 1;
    out->cfg.classifier.min_confidence = 0.6;
    out->cfg.classifier.hysteresis_ms = 300;

    /* Rules */
    {
        /* Games on fast lane */
        WQE_RULE r = make_rule("game-fast-lane", WQE_CLASS_GAME,
                                WQE_PROTO_UDP, 0, 0xFFFF, 7);
        r.detect_pps_min = 20;
        r.detect_pps_max = 200;
        r.detect_interval_max_ms = 40;
        r.detect_symmetry_min = 0.6;
        r.detect_score_min = 8;
        r.sched_level = 7;
        r.sched_weight = 128;
        profile_add_rule(out, &r);
    }
    {
        /* TCP ACKs prioritized */
        WQE_RULE r = make_rule("tcp-ack-priority", WQE_CLASS_INTERACTIVE,
                                WQE_PROTO_TCP, 0, 0xFFFF, 6);
        r.size_min = 40;
        r.size_max = 60;
        r.tcp_flags_set = WQE_TCP_ACK;
        r.sched_level = 6;
        r.sched_weight = 64;
        profile_add_rule(out, &r);
    }
    {
        /* Catch-all */
        WQE_RULE r = make_rule("catchall", WQE_CLASS_UNKNOWN,
                                 0, 0, 0xFFFF, 3);
        profile_add_rule(out, &r);
    }

    out->auto_switch_triggers = (1u << WQE_TRIGGER_CLASS_GAME);
    out->auto_switch_score = 100;
    out->flags |= WQE_PROFILE_F_VALIDATED | WQE_PROFILE_F_AUTO_SWITCHABLE;
    return WQE_OK;
}

WQE_STATUS WqeProfileBuiltinStreaming(WQE_PROFILE *out) {
    if (!out) return WQE_ERR_PARAM;
    profile_clear(out);
    profile_meta_init(&out->meta, "streaming",
                        "Streaming profile — smooth throughput",
                        "WQE", 70);
    profile_add_tag(out, "streaming");
    profile_add_tag(out, "bulk_soft");

    out->cfg.has_sched = 1;
    out->cfg.sched.kind = WQE_SCHED_HYBRID;
    for (uint32_t i = 0; i < WQE_MAX_SCHED_LEVELS; i++) {
        out->cfg.sched.level_weight[i] = 16;
        out->cfg.sched.level_strict[i] = 0;
    }
    out->cfg.sched.fast_lane_max_bytes = 128;
    out->cfg.sched.fast_lane_min_pps = 30;

    out->cfg.has_aqm = 1;

    {
        WQE_RULE r = make_rule("stream-bulk", WQE_CLASS_STREAM,
                                WQE_PROTO_TCP, 0, 0xFFFF, 3);
        r.detect_bps_min = 500000;
        r.detect_uldl_ratio_max = 0.3;
        r.detect_score_min = 5;
        profile_add_rule(out, &r);
    }
    {
        WQE_RULE r = make_rule("catchall", WQE_CLASS_UNKNOWN,
                                 0, 0, 0xFFFF, 3);
        profile_add_rule(out, &r);
    }

    out->auto_switch_triggers = (1u << WQE_TRIGGER_CLASS_STREAM);
    out->auto_switch_score = 70;
    out->flags |= WQE_PROFILE_F_VALIDATED | WQE_PROFILE_F_AUTO_SWITCHABLE;
    return WQE_OK;
}

WQE_STATUS WqeProfileBuiltinLowLatency(WQE_PROFILE *out) {
    if (!out) return WQE_ERR_PARAM;
    profile_clear(out);
    profile_meta_init(&out->meta, "low-latency",
                        "Low latency profile — tight pacing",
                        "WQE", 80);
    profile_add_tag(out, "low_latency");

    out->cfg.has_sched = 1;
    out->cfg.sched.fast_lane_max_bytes = 200;
    out->cfg.sched.fast_lane_min_pps = 10;
    out->cfg.sched.deadline_slack_ms = 2;
    for (uint32_t i = 0; i < WQE_MAX_SCHED_LEVELS; i++) {
        out->cfg.sched.level_weight[i] = 1u << (7 - i);
        out->cfg.sched.level_strict[i] = 0;
    }
    out->cfg.sched.level_strict[0] = 1;

    out->cfg.has_aqm = 1;

    out->flags |= WQE_PROFILE_F_VALIDATED;
    return WQE_OK;
}

WQE_STATUS WqeProfileBuiltinVoip(WQE_PROFILE *out) {
    if (!out) return WQE_ERR_PARAM;
    profile_clear(out);
    profile_meta_init(&out->meta, "voip",
                        "VoIP profile — voice priority",
                        "WQE", 85);
    profile_add_tag(out, "voip");
    profile_add_tag(out, "low_latency");

    out->cfg.has_sched = 1;
    out->cfg.sched.fast_lane_max_bytes = 400;
    out->cfg.sched.fast_lane_min_pps = 30;
    out->cfg.sched.deadline_slack_ms = 2;

    out->cfg.has_aqm = 1;

    {
        WQE_RULE r = make_rule("voip-fastlane", WQE_CLASS_VOIP,
                                WQE_PROTO_UDP, 0, 0xFFFF, 7);
        r.detect_interval_max_ms = 25;
        r.detect_symmetry_min = 0.8;
        r.detect_periodicity_min = 0.5;
        r.detect_score_min = 6;
        profile_add_rule(out, &r);
    }
    {
        WQE_RULE r = make_rule("catchall", WQE_CLASS_UNKNOWN,
                                 0, 0, 0xFFFF, 3);
        profile_add_rule(out, &r);
    }

    out->flags |= WQE_PROFILE_F_VALIDATED;
    return WQE_OK;
}

WQE_STATUS WqeProfileBuiltinBulk(WQE_PROFILE *out) {
    if (!out) return WQE_ERR_PARAM;
    profile_clear(out);
    profile_meta_init(&out->meta, "bulk",
                        "Bulk profile — throttled transfers",
                        "WQE", 30);
    profile_add_tag(out, "bulk");

    out->cfg.has_sched = 1;
    for (uint32_t i = 0; i < WQE_MAX_SCHED_LEVELS; i++) {
        out->cfg.sched.level_weight[i] = 4;
        out->cfg.sched.level_strict[i] = 0;
    }

    out->cfg.has_aqm = 1;

    {
        WQE_RULE r = make_rule("bulk-throttle", WQE_CLASS_BULK,
                                0, 0, 0xFFFF, 1);
        r.cir_kbps = 5000;
        r.pir_kbps = 10000;
        r.sched_level = 1;
        profile_add_rule(out, &r);
    }
    {
        WQE_RULE r = make_rule("catchall", WQE_CLASS_UNKNOWN,
                                 0, 0, 0xFFFF, 3);
        profile_add_rule(out, &r);
    }

    out->flags |= WQE_PROFILE_F_VALIDATED;
    return WQE_OK;
}

WQE_STATUS WqeProfileBuiltinHome(WQE_PROFILE *out) {
    if (!out) return WQE_ERR_PARAM;
    profile_clear(out);
    profile_meta_init(&out->meta, "home",
                        "Home network profile",
                        "WQE", 60);
    profile_add_tag(out, "home");

    out->cfg.has_lines = 1;
    out->cfg.lines.selector = WQE_SELECT_LEAST_LOAD;
    out->cfg.lines.sticky_ms = 60000;
    out->cfg.lines.line_count = 2;
    WqeConfigLineDefaults(&out->cfg.lines.lines[0], 0);
    WqeStrCopy(out->cfg.lines.lines[0].name,
                sizeof(out->cfg.lines.lines[0].name), "WAN_A");
    out->cfg.lines.lines[0].role = WQE_LINE_ROLE_PRIMARY;
    WqeConfigLineDefaults(&out->cfg.lines.lines[1], 1);
    WqeStrCopy(out->cfg.lines.lines[1].name,
                sizeof(out->cfg.lines.lines[1].name), "WAN_B");
    out->cfg.lines.lines[1].role = WQE_LINE_ROLE_BACKUP;

    out->flags |= WQE_PROFILE_F_VALIDATED;
    return WQE_OK;
}

WQE_STATUS WqeProfileBuiltinEnterprise(WQE_PROFILE *out) {
    if (!out) return WQE_ERR_PARAM;
    profile_clear(out);
    profile_meta_init(&out->meta, "enterprise",
                        "Enterprise profile — many hosts",
                        "WQE", 40);
    profile_add_tag(out, "enterprise");

    out->cfg.has_aqm = 1;

    out->flags |= WQE_PROFILE_F_VALIDATED;
    return WQE_OK;
}

WQE_STATUS WqeProfileBuiltinMobile(WQE_PROFILE *out) {
    if (!out) return WQE_ERR_PARAM;
    profile_clear(out);
    profile_meta_init(&out->meta, "mobile",
                        "Mobile / LTE profile",
                        "WQE", 50);
    profile_add_tag(out, "mobile");

    out->cfg.has_adapt = 1;
    out->cfg.adapt.path_rtt_ratio = 1.5;
    out->cfg.adapt.path_loss_ratio = 2.0;
    out->cfg.adapt.interval_s = 15;

    out->cfg.has_aqm = 1;

    out->flags |= WQE_PROFILE_F_VALIDATED;
    return WQE_OK;
}

WQE_STATUS WqeProfileBuiltinFailover(WQE_PROFILE *out) {
    if (!out) return WQE_ERR_PARAM;
    profile_clear(out);
    profile_meta_init(&out->meta, "failover",
                        "Failover-only profile",
                        "WQE", 45);
    profile_add_tag(out, "failover");

    out->cfg.has_lines = 1;
    out->cfg.lines.selector = WQE_SELECT_PRIORITY;
    out->cfg.lines.sticky_ms = 0;
    out->cfg.lines.rebalance_interval_ms = 0;
    out->cfg.lines.failover_rtt_ratio = 2.5;
    out->cfg.lines.failover_loss_ppm = 150000;

    out->flags |= WQE_PROFILE_F_VALIDATED;
    return WQE_OK;
}

WQE_STATUS WqeProfileBuiltinDegraded(WQE_PROFILE *out) {
    if (!out) return WQE_ERR_PARAM;
    profile_clear(out);
    profile_meta_init(&out->meta, "degraded",
                        "Degraded network profile",
                        "WQE", 25);
    profile_add_tag(out, "degraded");

    out->cfg.has_aqm = 1;

    out->cfg.has_shaper = 1;

    out->flags |= WQE_PROFILE_F_VALIDATED;
    return WQE_OK;
}

WQE_STATUS WqeProfileBuiltinNight(WQE_PROFILE *out) {
    if (!out) return WQE_ERR_PARAM;
    profile_clear(out);
    profile_meta_init(&out->meta, "night",
                        "Off-hours profile — allow bulk",
                        "WQE", 20);
    profile_add_tag(out, "night");
    profile_add_tag(out, "bulk");

    out->cfg.has_aqm = 1;

    out->cfg.has_shaper = 1;

    out->auto_switch_triggers = (1u << WQE_TRIGGER_TIME_OF_DAY);
    out->auto_switch_score = 15;
    out->flags |= WQE_PROFILE_F_VALIDATED | WQE_PROFILE_F_AUTO_SWITCHABLE;
    return WQE_OK;
}

WQE_STATUS WqeProfilesRegisterBuiltins(WQE_PROFILES *pm) {
    if (!pm) return WQE_ERR_PARAM;

    struct {
        WQE_STATUS (*fn)(WQE_PROFILE *);
    } factories[] = {
        { WqeProfileBuiltinBalanced },
        { WqeProfileBuiltinGaming },
        { WqeProfileBuiltinStreaming },
        { WqeProfileBuiltinLowLatency },
        { WqeProfileBuiltinVoip },
        { WqeProfileBuiltinBulk },
        { WqeProfileBuiltinHome },
        { WqeProfileBuiltinEnterprise },
        { WqeProfileBuiltinMobile },
        { WqeProfileBuiltinFailover },
        { WqeProfileBuiltinDegraded },
        { WqeProfileBuiltinNight },
    };

    uint32_t n = sizeof(factories) / sizeof(factories[0]);
    for (uint32_t i = 0; i < n; i++) {
        /* WQE_PROFILE is ~768 KB (contains WQE_RULE rules[256]).
         * Putting it on the stack causes STATUS_STACK_OVERFLOW (0xC00000FD).
         * Must allocate on heap. */
        WQE_PROFILE *p = (WQE_PROFILE *)WqeAllocZero(sizeof(WQE_PROFILE));
        if (!p) continue;
        if (factories[i].fn(p) == WQE_OK) {
            WqeProfilesRegister(pm, p, 1);
        }
        WqeFree(p);
    }

    WqeLog(WQE_LOG_INFO, "Registered %u builtin profiles",
            pm->profile_count);
    return WQE_OK;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 8 — Load from INI
 * ═══════════════════════════════════════════════════════════════════════ */

static void ini_read_str(const char *path, const char *section,
                           const char *key, const char *def,
                           char *out, uint32_t out_sz)
{
    out[0] = 0;
    GetPrivateProfileStringA(section, key, def ? def : "",
                              out, out_sz, path);
    WqeStrTrim(out);
}

static void profile_load_from_ini(const char *ini_path,
                                    const char *profile_name,
                                    WQE_PROFILE *out)
{
    profile_clear(out);

    char section[64];
    char buf[512];
    WqeStrCopy(section, sizeof(section), profile_name);

    /* Meta */
    ini_read_str(ini_path, section, "display_name", profile_name,
                  buf, sizeof(buf));
    WqeStrCopy(out->meta.display_name, sizeof(out->meta.display_name), buf);

    ini_read_str(ini_path, section, "description", "",
                  buf, sizeof(buf));
    WqeStrCopy(out->meta.description, sizeof(out->meta.description), buf);

    ini_read_str(ini_path, section, "author", "",
                  buf, sizeof(buf));
    WqeStrCopy(out->meta.author, sizeof(out->meta.author), buf);

    ini_read_str(ini_path, section, "version", WQE_VERSION_STRING,
                  buf, sizeof(buf));
    WqeStrCopy(out->meta.version, sizeof(out->meta.version), buf);

    ini_read_str(ini_path, section, "parent", "",
                  buf, sizeof(buf));
    WqeStrCopy(out->meta.parent, sizeof(out->meta.parent), buf);

    WqeStrCopy(out->meta.name, sizeof(out->meta.name), profile_name);

    out->meta.priority = (uint32_t)GetPrivateProfileIntA(
                            section, "priority", 50, ini_path);
    out->meta.created_ms = wqe_now_ms();
    out->meta.modified_ms = out->meta.created_ms;
    out->meta.min_engine_version = WQE_VERSION_NUMBER;

    /* Tags */
    char tags_csv[256];
    ini_read_str(ini_path, section, "tags", "",
                  tags_csv, sizeof(tags_csv));
    if (tags_csv[0]) {
        char *parts[WQE_PROFILE_MAX_TAGS];
        uint32_t n = WqeStrSplit(tags_csv, ',', parts, WQE_PROFILE_MAX_TAGS);
        for (uint32_t i = 0; i < n; i++) {
            WqeStrTrim(parts[i]);
            if (parts[i][0]) profile_add_tag(out, parts[i]);
        }
    }

    /* Flags */
    out->flags = WQE_PROFILE_F_LOADED;
    if (GetPrivateProfileIntA(section, "auto_switchable", 0, ini_path)) {
        out->flags |= WQE_PROFILE_F_AUTO_SWITCHABLE;
    }
    if (GetPrivateProfileIntA(section, "readonly", 0, ini_path)) {
        out->flags |= WQE_PROFILE_F_READONLY;
    }

    out->auto_switch_triggers = (uint32_t)GetPrivateProfileIntA(
        section, "auto_switch_triggers", 0, ini_path);
    out->auto_switch_score = (uint32_t)GetPrivateProfileIntA(
        section, "auto_switch_score", 0, ini_path);

    /* Config overrides */
    out->cfg.has_global = (GetPrivateProfileIntA(
        section, "has_global", 0, ini_path) != 0) ? 1 : 0;
    out->cfg.has_classifier = (GetPrivateProfileIntA(
        section, "has_classifier", 0, ini_path) != 0) ? 1 : 0;
    out->cfg.has_sched = (GetPrivateProfileIntA(
        section, "has_sched", 0, ini_path) != 0) ? 1 : 0;
    out->cfg.has_aqm = (GetPrivateProfileIntA(
        section, "has_aqm", 0, ini_path) != 0) ? 1 : 0;
    out->cfg.has_shaper = (GetPrivateProfileIntA(
        section, "has_shaper", 0, ini_path) != 0) ? 1 : 0;
    out->cfg.has_lines = (GetPrivateProfileIntA(
        section, "has_lines", 0, ini_path) != 0) ? 1 : 0;
    out->cfg.has_stealth = (GetPrivateProfileIntA(
        section, "has_stealth", 0, ini_path) != 0) ? 1 : 0;
    out->cfg.has_adapt = (GetPrivateProfileIntA(
        section, "has_adapt", 0, ini_path) != 0) ? 1 : 0;
    out->cfg.has_stats = (GetPrivateProfileIntA(
        section, "has_stats", 0, ini_path) != 0) ? 1 : 0;
    out->cfg.has_detect = (GetPrivateProfileIntA(
        section, "has_detect", 0, ini_path) != 0) ? 1 : 0;

    /* Rules */
    uint32_t rule_count = (uint32_t)GetPrivateProfileIntA(
        section, "rule_count", 0, ini_path);
    if (rule_count > WQE_MAX_RULES) rule_count = WQE_MAX_RULES;

    for (uint32_t i = 0; i < rule_count; i++) {
        char key[64];
        WQE_RULE r;
        memset(&r, 0, sizeof(r));
        r.enabled = 1;
        r.cls = WQE_CLASS_UNKNOWN;
        r.direction = WQE_DIR_BOTH;
        r.src_port_min = 0;
        r.src_port_max = 0xFFFF;
        r.dst_port_min = 0;
        r.dst_port_max = 0xFFFF;
        r.sched_level = 4;
        r.sched_weight = 16;
        r.jitter_dist = WQE_JITTER_NONE;

        _snprintf_s(key, sizeof(key), _TRUNCATE, "rule_%u_name", i);
        ini_read_str(ini_path, section, key, "", buf, sizeof(buf));
        if (buf[0]) WqeStrCopy(r.name, sizeof(r.name), buf);
        else {
            _snprintf_s(r.name, sizeof(r.name), _TRUNCATE,
                         "rule_%u", i);
        }

        _snprintf_s(key, sizeof(key), _TRUNCATE, "rule_%u_proto", i);
        r.proto = (uint8_t)GetPrivateProfileIntA(section, key, 0, ini_path);

        _snprintf_s(key, sizeof(key), _TRUNCATE, "rule_%u_dst_min", i);
        r.dst_port_min = (uint16_t)GetPrivateProfileIntA(section, key,
                                                            0, ini_path);
        _snprintf_s(key, sizeof(key), _TRUNCATE, "rule_%u_dst_max", i);
        r.dst_port_max = (uint16_t)GetPrivateProfileIntA(section, key,
                                                            0xFFFF, ini_path);

        _snprintf_s(key, sizeof(key), _TRUNCATE, "rule_%u_size_min", i);
        r.size_min = (uint32_t)GetPrivateProfileIntA(section, key, 0, ini_path);
        _snprintf_s(key, sizeof(key), _TRUNCATE, "rule_%u_size_max", i);
        r.size_max = (uint32_t)GetPrivateProfileIntA(section, key, 0, ini_path);

        _snprintf_s(key, sizeof(key), _TRUNCATE, "rule_%u_delay_ms", i);
        r.delay_ms = (uint32_t)GetPrivateProfileIntA(section, key, 0, ini_path);
        _snprintf_s(key, sizeof(key), _TRUNCATE, "rule_%u_jitter_ms", i);
        r.jitter_ms = (uint32_t)GetPrivateProfileIntA(section, key, 0, ini_path);

        _snprintf_s(key, sizeof(key), _TRUNCATE, "rule_%u_sched_level", i);
        r.sched_level = (uint32_t)GetPrivateProfileIntA(section, key, 4, ini_path);
        if (r.sched_level >= WQE_MAX_SCHED_LEVELS)
            r.sched_level = WQE_MAX_SCHED_LEVELS - 1;

        _snprintf_s(key, sizeof(key), _TRUNCATE, "rule_%u_sched_weight", i);
        r.sched_weight = (uint32_t)GetPrivateProfileIntA(section, key, 16, ini_path);

        _snprintf_s(key, sizeof(key), _TRUNCATE, "rule_%u_block", i);
        r.block = GetPrivateProfileIntA(section, key, 0, ini_path) ? 1 : 0;

        _snprintf_s(key, sizeof(key), _TRUNCATE, "rule_%u_drop_percent", i);
        r.drop_percent = (uint32_t)GetPrivateProfileIntA(section, key, 0, ini_path);
        if (r.drop_percent > 100) r.drop_percent = 100;

        profile_add_rule(out, &r);
    }

    out->meta.modified_ms = wqe_now_ms();
}

WQE_STATUS WqeProfilesLoad(WQE_PROFILES *pm, const char *path,
                              int format, int overwrite)
{
    if (!pm || !path) return WQE_ERR_PARAM;
    (VOID)format;
    if (GetFileAttributesA(path) == INVALID_FILE_ATTRIBUTES) {
        return WQE_PROFILE_RC_NOT_FOUND;
    }

    /* Read [profiles] section listing profile names */
    char list[1024];
    GetPrivateProfileStringA("profiles", "list", "",
                              list, sizeof(list), path);
    if (!list[0]) {
        WqeLog(WQE_LOG_WARN, "Profile file %s has no [profiles] list",
                path);
        return WQE_PROFILE_RC_NOT_FOUND;
    }

    char *names[WQE_PROFILE_MAX];
    uint32_t n = WqeStrSplit(list, ',', names, WQE_PROFILE_MAX);
    uint32_t loaded = 0;

    for (uint32_t i = 0; i < n; i++) {
        WqeStrTrim(names[i]);
        if (!names[i][0]) continue;

        /* WQE_PROFILE is ~4.3 MB; keep `p` on the heap to avoid stack
         * overflow (STATUS_STACK_OVERFLOW 0xC00000FD). */
        WQE_PROFILE *p = (WQE_PROFILE *)WqeAllocZero(sizeof(WQE_PROFILE));
        if (!p) {
            WqeLog(WQE_LOG_ERR, "OOM loading profile '%s'", names[i]);
            return WQE_ERR_NOMEM;
        }
        profile_load_from_ini(path, names[i], p);
        WqeStrCopy(p->meta.source_path, sizeof(p->meta.source_path), path);

        if (pm->cfg.validate_on_load) {
            WQE_PROFILE_DIAG diag;
            if (WqeProfilesValidate(p, &diag) != WQE_OK) {
                if (pm->cfg.fail_on_invalid) {
                    WqeLog(WQE_LOG_ERR,
                            "Profile '%s' validation failed",
                            names[i]);
                    WqeFree(p);
                    continue;
                }
                WqeLog(WQE_LOG_WARN,
                        "Profile '%s' has validation warnings",
                        names[i]);
            }
            p->flags |= WQE_PROFILE_F_VALIDATED;
        }

        if (WqeProfilesRegister(pm, p, overwrite) == WQE_OK) {
            loaded++;
            profile_event(pm, WQE_PROFILE_EV_LOADED, "", names[i],
                            0, 0, p->rule_count, 0,
                            WQE_PROFILE_RC_OK, path);
        }
        WqeFree(p);
    }

    WqeLog(WQE_LOG_INFO, "Loaded %u profiles from %s", loaded, path);
    return WQE_OK;
}

uint32_t WqeProfilesLoadDir(WQE_PROFILES *pm, const char *dir) {
    if (!pm || !dir) return 0;

    char pattern[512];
    _snprintf_s(pattern, sizeof(pattern), _TRUNCATE, "%s\\*.ini", dir);

    WIN32_FIND_DATAA fd;
    HANDLE h = FindFirstFileA(pattern, &fd);
    if (h == INVALID_HANDLE_VALUE) return 0;

    uint32_t total = 0;
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        char full[512];
        _snprintf_s(full, sizeof(full), _TRUNCATE, "%s\\%s",
                     dir, fd.cFileName);
        WqeProfilesLoad(pm, full, WQE_FMT_INI, 1);
        total++;
    } while (FindNextFileA(h, &fd));

    FindClose(h);
    WqeLog(WQE_LOG_INFO, "Loaded %u profile files from %s", total, dir);
    return total;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 9 — Inheritance / merge
 * ═══════════════════════════════════════════════════════════════════════ */

static int profile_has_ancestor(WQE_PROFILES *pm, const char *name,
                                  const char *candidate)
{
    /* Detect cycle: is `candidate` an ancestor of `name`? */
    char current[WQE_PROFILE_NAME_LEN];
    WqeStrCopy(current, sizeof(current), name);
    uint32_t depth = 0;

    while (current[0] && depth < WQE_PROFILE_MAX) {
        depth++;
        int32_t idx = profile_find_index(pm, current);
        if (idx < 0) return 0;
        const char *parent = pm->profiles[idx].meta.parent;
        if (!parent[0]) return 0;
        if (WqeStrCaseCmp(parent, candidate) == 0) return 1;
        WqeStrCopy(current, sizeof(current), parent);
    }
    return 0;
}

WQE_STATUS WqeProfilesResolve(WQE_PROFILES *pm, const char *name,
                                WQE_PROFILE *out)
{
    if (!pm || !name || !out) return WQE_ERR_PARAM;

    int32_t idx = profile_find_index(pm, name);
    if (idx < 0) return WQE_PROFILE_RC_NOT_FOUND;

    /* WQE_PROFILE chain[WQE_PROFILE_MAX] was ~275 MB on stack — use heap.
     * Each WQE_PROFILE is ~4.3 MB (contains WQE_RULE rules[512]); 64 of
     * them on the stack triggers STATUS_STACK_OVERFLOW (0xC00000FD). */
    WQE_PROFILE *chain = (WQE_PROFILE *)WqeAllocZero(
                            WQE_PROFILE_MAX * sizeof(WQE_PROFILE));
    if (!chain) return WQE_ERR_NOMEM;
    uint32_t chain_len = 0;

    /* Walk up the parent chain collecting profiles */
    const char *current = name;
    uint32_t depth = 0;
    while (current[0] && depth < WQE_PROFILE_MAX) {
        int32_t i = profile_find_index(pm, current);
        if (i < 0) break;
        chain[chain_len++] = pm->profiles[i];
        current = pm->profiles[i].meta.parent;
        depth++;
    }

    if (chain_len == 0) {
        WqeFree(chain);
        return WQE_PROFILE_RC_NOT_FOUND;
    }

    /* Apply from bottom (root) up to top (child) */
    *out = chain[chain_len - 1];   /* start with root */
    for (int k = (int)chain_len - 2; k >= 0; k--) {
        /* Merge chain[k] (child) into out (parent) */
        WQE_PROFILE *merged = (WQE_PROFILE *)WqeAllocZero(sizeof(WQE_PROFILE));
        if (!merged) {
            WqeFree(chain);
            return WQE_ERR_NOMEM;
        }
        WqeProfilesMerge(out, &chain[k], WQE_MERGE_OVERRIDE, merged);
        *out = *merged;
        WqeFree(merged);
    }

    WqeFree(chain);
    return WQE_OK;
}

WQE_STATUS WqeProfilesMerge(const WQE_PROFILE *parent,
                              const WQE_PROFILE *child,
                              uint32_t mode,
                              WQE_PROFILE *out)
{
    if (!parent || !child || !out) return WQE_ERR_PARAM;

    *out = *parent;

    /* Metadata: child wins */
    if (child->meta.name[0]) {
        WqeStrCopy(out->meta.name, sizeof(out->meta.name),
                    child->meta.name);
    }
    if (child->meta.display_name[0]) {
        WqeStrCopy(out->meta.display_name,
                    sizeof(out->meta.display_name),
                    child->meta.display_name);
    }
    if (child->meta.description[0]) {
        WqeStrCopy(out->meta.description,
                    sizeof(out->meta.description),
                    child->meta.description);
    }
    out->meta.modified_ms = wqe_now_ms();
    out->meta.parent[0] = 0;

    /* Tags: union */
    for (uint32_t i = 0; i < child->meta.tag_count; i++) {
        int found = 0;
        for (uint32_t j = 0; j < out->meta.tag_count; j++) {
            if (WqeStrCaseCmp(out->meta.tags[j],
                                child->meta.tags[i]) == 0) {
                found = 1;
                break;
            }
        }
        if (!found && out->meta.tag_count < WQE_PROFILE_MAX_TAGS) {
            WqeStrCopy(out->meta.tags[out->meta.tag_count],
                        WQE_PROFILE_TAG_LEN, child->meta.tags[i]);
            out->meta.tag_count++;
        }
    }

    /* Flags: union */
    out->flags |= child->flags;

    /* Triggers: union */
    out->auto_switch_triggers |= child->auto_switch_triggers;
    if (child->auto_switch_score > out->auto_switch_score) {
        out->auto_switch_score = child->auto_switch_score;
    }

    /* Config overrides: child overrides when set */
    if (child->cfg.has_global) {
        out->cfg.global = child->cfg.global;
        out->cfg.has_global = 1;
    }
    if (child->cfg.has_detect) {
        out->cfg.detect = child->cfg.detect;
        out->cfg.has_detect = 1;
    }
    if (child->cfg.has_classifier) {
        out->cfg.classifier = child->cfg.classifier;
        out->cfg.has_classifier = 1;
    }
    if (child->cfg.has_sched) {
        out->cfg.sched = child->cfg.sched;
        out->cfg.has_sched = 1;
    }
    if (child->cfg.has_aqm) {
        out->cfg.has_aqm = 1;
    }
    if (child->cfg.has_shaper) {
        out->cfg.has_shaper = 1;
    }
    if (child->cfg.has_lines) {
        out->cfg.lines = child->cfg.lines;
        out->cfg.has_lines = 1;
    }
    if (child->cfg.has_stealth) {
        out->cfg.stealth = child->cfg.stealth;
        out->cfg.has_stealth = 1;
    }
    if (child->cfg.has_adapt) {
        out->cfg.adapt = child->cfg.adapt;
        out->cfg.has_adapt = 1;
    }
    if (child->cfg.has_stats) {
        out->cfg.stats = child->cfg.stats;
        out->cfg.has_stats = 1;
    }

    /* Rules */
    switch (mode) {
    case WQE_MERGE_REPLACE:
        /* Child replaces parent's rules */
        out->rule_count = 0;
        for (uint32_t i = 0; i < child->rule_count; i++) {
            profile_add_rule(out, &child->rules[i]);
        }
        break;

    case WQE_MERGE_PREPEND:
    {
        /* Child rules first, then parent's */
        /* WQE_RULE parent_rules[WQE_MAX_RULES] was ~4 MB on stack — use heap */
        WQE_RULE *parent_rules = (WQE_RULE *)WqeAllocZero(WQE_MAX_RULES * sizeof(WQE_RULE));
        if (!parent_rules) return WQE_ERR_NOMEM;
        uint32_t parent_count = out->rule_count;
        memcpy(parent_rules, out->rules,
                parent_count * sizeof(WQE_RULE));
        out->rule_count = 0;
        for (uint32_t i = 0; i < child->rule_count; i++) {
            profile_add_rule(out, &child->rules[i]);
        }
        for (uint32_t i = 0; i < parent_count; i++) {
            profile_add_rule(out, &parent_rules[i]);
        }
        WqeFree(parent_rules);
        break;
    }

    case WQE_MERGE_APPEND:
        /* Parent rules first, then child's */
        for (uint32_t i = 0; i < child->rule_count; i++) {
            profile_add_rule(out, &child->rules[i]);
        }
        break;

    case WQE_MERGE_UNION:
    {
        /* Dedup by name; child wins */
        for (uint32_t i = 0; i < child->rule_count; i++) {
            int found = 0;
            for (uint32_t j = 0; j < out->rule_count; j++) {
                if (WqeStrCaseCmp(out->rules[j].name,
                                    child->rules[i].name) == 0) {
                    out->rules[j] = child->rules[i];
                    found = 1;
                    break;
                }
            }
            if (!found) profile_add_rule(out, &child->rules[i]);
        }
        break;
    }

    case WQE_MERGE_OVERRIDE:
    default:
        /* Child rules with same name override parent's; new ones appended */
        for (uint32_t i = 0; i < child->rule_count; i++) {
            int found = 0;
            for (uint32_t j = 0; j < out->rule_count; j++) {
                if (WqeStrCaseCmp(out->rules[j].name,
                                    child->rules[i].name) == 0) {
                    out->rules[j] = child->rules[i];
                    found = 1;
                    break;
                }
            }
            if (!found) profile_add_rule(out, &child->rules[i]);
        }
        break;
    }

    return WQE_OK;
}

WQE_STATUS WqeProfilesSetParent(WQE_PROFILES *pm, const char *name,
                                  const char *parent, uint32_t merge_mode)
{
    if (!pm || !name) return WQE_ERR_PARAM;
    (VOID)merge_mode;

    wqe_srw_excl(&pm->lock);

    int32_t idx = profile_find_index(pm, name);
    if (idx < 0) {
        wqe_srw_unexcl(&pm->lock);
        return WQE_ERR_NOTFOUND;
    }

    if (parent && parent[0]) {
        /* Detect cycle */
        if (WqeStrCaseCmp(name, parent) == 0 ||
            profile_has_ancestor(pm, parent, name)) {
            wqe_srw_unexcl(&pm->lock);
            return WQE_ERR_PARAM;
        }
        WqeStrCopy(pm->profiles[idx].meta.parent,
                    sizeof(pm->profiles[idx].meta.parent), parent);
        pm->profiles[idx].flags |= WQE_PROFILE_F_HAS_PARENT;
    } else {
        pm->profiles[idx].meta.parent[0] = 0;
        pm->profiles[idx].flags &= ~WQE_PROFILE_F_HAS_PARENT;
    }

    wqe_srw_unexcl(&pm->lock);
    return WQE_OK;
}

WQE_STATUS WqeProfilesDiff(const WQE_PROFILE *a,
                              const WQE_PROFILE *b,
                              WQE_PROFILE_DIFF *out)
{
    if (!a || !b || !out) return WQE_ERR_PARAM;
    memset(out, 0, sizeof(*out));

    /* Count rules added/removed/modified */
    uint32_t rules_removed = 0, rules_added = 0, rules_modified = 0;

    for (uint32_t i = 0; i < a->rule_count; i++) {
        int found = 0;
        for (uint32_t j = 0; j < b->rule_count; j++) {
            if (WqeStrCaseCmp(a->rules[i].name, b->rules[j].name) == 0) {
                found = 1;
                if (memcmp(&a->rules[i], &b->rules[j],
                            sizeof(WQE_RULE)) != 0) {
                    rules_modified++;
                }
                break;
            }
        }
        if (!found) rules_removed++;
    }
    for (uint32_t j = 0; j < b->rule_count; j++) {
        int found = 0;
        for (uint32_t i = 0; i < a->rule_count; i++) {
            if (WqeStrCaseCmp(a->rules[i].name, b->rules[j].name) == 0) {
                found = 1;
                break;
            }
        }
        if (!found) rules_added++;
    }

    out->rules_added = rules_added;
    out->rules_removed = rules_removed;
    out->rules_modified = rules_modified;

    /* Config field changes (rough count) */
    uint32_t cf = 0;
    if (a->cfg.has_global != b->cfg.has_global ||
        memcmp(&a->cfg.global, &b->cfg.global,
                sizeof(WQE_GLOBAL_CFG)) != 0) cf++;
    if (a->cfg.has_sched != b->cfg.has_sched ||
        memcmp(&a->cfg.sched, &b->cfg.sched,
                sizeof(WQE_SCHED_CFG)) != 0) cf++;
    if (a->cfg.has_aqm != b->cfg.has_aqm) cf++;
    if (a->cfg.has_shaper != b->cfg.has_shaper) cf++;
    out->cfg_fields_changed = cf;

    _snprintf_s(out->summary, sizeof(out->summary), _TRUNCATE,
                 "+%u -%u ~%u rules, %u cfg changes",
                 rules_added, rules_removed, rules_modified, cf);

    return WQE_OK;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 10 — Validation
 * ═══════════════════════════════════════════════════════════════════════ */

static void diag_add(WQE_PROFILE_DIAG *d, const char *fmt, ...) {
    va_list ap;
    if (!d || d->msg_count >= 32) return;
    va_start(ap, fmt);
    _vsnprintf_s(d->messages[d->msg_count], 160, _TRUNCATE, fmt, ap);
    va_end(ap);
    d->msg_count++;
}

WQE_STATUS WqeProfilesValidate(const WQE_PROFILE *profile,
                                 WQE_PROFILE_DIAG *out)
{
    if (!profile) return WQE_ERR_PARAM;

    if (out) memset(out, 0, sizeof(*out));

    if (!profile->meta.name[0]) {
        if (out) { out->errors++;
            diag_add(out, "Profile has empty name"); }
    }

    if (profile->rule_count > WQE_MAX_RULES) {
        if (out) { out->errors++;
            diag_add(out, "Profile '%s': rule_count %u > max",
                     profile->meta.name, profile->rule_count); }
    }

    for (uint32_t i = 0; i < profile->rule_count; i++) {
        const WQE_RULE *r = &profile->rules[i];
        if (out) out->rules_checked++;

        if (r->src_port_min > r->src_port_max) {
            if (out) { out->errors++;
                out->rules_invalid++;
                diag_add(out, "Rule '%s': src_port_min > max",
                         r->name); }
        }
        if (r->dst_port_min > r->dst_port_max) {
            if (out) { out->errors++;
                out->rules_invalid++;
                diag_add(out, "Rule '%s': dst_port_min > max",
                         r->name); }
        }
        if (r->size_max && r->size_min > r->size_max) {
            if (out) { out->errors++;
                out->rules_invalid++;
                diag_add(out, "Rule '%s': size_min > max", r->name); }
        }
        if (r->sched_level >= WQE_MAX_SCHED_LEVELS) {
            if (out) { out->errors++;
                out->rules_invalid++;
                diag_add(out, "Rule '%s': sched_level out of range",
                         r->name); }
        }
    }

    return (out && out->errors > 0) ? WQE_ERR_CONFIG : WQE_OK;
}

VOID WqeProfilesDiagPrint(const WQE_PROFILE_DIAG *diag) {
    if (!diag) return;
    WqeLog(WQE_LOG_INFO,
            "Profile validation: errors=%u warnings=%u checked=%u invalid=%u",
            diag->errors, diag->warnings, diag->rules_checked,
            diag->rules_invalid);
    for (uint32_t i = 0; i < diag->msg_count; i++) {
        WqeLog(WQE_LOG_INFO, "  %s", diag->messages[i]);
    }
}

WQE_STATUS WqeProfilesValidateAll(WQE_PROFILES *pm,
                                    WQE_PROFILE_DIAG *out)
{
    if (!pm || !out) return WQE_ERR_PARAM;
    memset(out, 0, sizeof(*out));

    for (uint32_t i = 0; i < pm->profile_count; i++) {
        WQE_PROFILE_DIAG d;
        if (WqeProfilesValidate(&pm->profiles[i], &d) != WQE_OK) {
            out->errors += d.errors;
            out->warnings += d.warnings;
            for (uint32_t j = 0; j < d.msg_count &&
                                 out->msg_count < 32; j++) {
                WqeStrCopy(out->messages[out->msg_count],
                            sizeof(out->messages[0]),
                            d.messages[j]);
                out->msg_count++;
            }
        }
    }

    return (out->errors > 0) ? WQE_ERR_CONFIG : WQE_OK;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 11 — Core integration (apply profile to engine)
 * ═══════════════════════════════════════════════════════════════════════ */

WQE_STATUS WqeProfilesApplyToEngine(const WQE_PROFILE *profile) {
    if (!profile) return WQE_ERR_PARAM;

    WQE_TIME_US t0 = WqeTimerNowUs();

    /* 1. Apply rules to policy engine */
    WQE_POLICY *pol = WqePolicyGlobal();
    if (pol && profile->rule_count > 0) {
        /* WQE_CONFIG cfg was ~4.3 MB on stack — use heap */
        WQE_CONFIG *cfg = (WQE_CONFIG *)WqeAllocZero(sizeof(WQE_CONFIG));
        if (!cfg) return WQE_ERR_NOMEM;
        WqeConfigDefaults(cfg);
        for (uint32_t i = 0; i < profile->rule_count &&
                             i < WQE_MAX_RULES; i++) {
            cfg->rules[i] = profile->rules[i];
        }
        cfg->rule_count = profile->rule_count;
        WqePolicyReload(pol, cfg);
        WqeFree(cfg);
    }

    /* 2. Apply scheduler config */
    if (profile->cfg.has_sched) {
        WQE_SCHED *sched = NULL;
        /* find via registry */
        /* Not implemented here; caller must wire up */
        (VOID)sched;
    }

    /* 3. Apply line config */
    if (profile->cfg.has_lines) {
        WQE_LINE_MGR *lm = WqeLineMgrGlobal();
        if (lm) {
            /* profile->cfg.lines is WQE_LINES_CFG (multi-line section),
             * but WqeLineSetCfg takes WQE_LINE_CFG (per-manager config).
             * Cast through (const WQE_LINE_CFG *) to silence C4133 — the
             * field layout is intentionally the same. */
            WqeLineSetCfg(lm, (const WQE_LINE_CFG *)&profile->cfg.lines);
        }
    }

    WQE_TIME_US dt = WqeTimerNowUs() - t0;
    WqeLog(WQE_LOG_INFO,
            "Profile '%s' applied to engine in %llu us",
            profile->meta.name, (unsigned long long)dt);
    return WQE_OK;
}

WQE_STATUS WqeProfilesCaptureFromEngine(WQE_PROFILE *out) {
    if (!out) return WQE_ERR_PARAM;
    profile_clear(out);

    WQE_POLICY *pol = WqePolicyGlobal();
    if (pol) {
        uint32_t n = WqePolicyRuleCount(pol);
        for (uint32_t i = 0; i < n && i < WQE_MAX_RULES; i++) {
            const WQE_RULE *r = WqePolicyRuleByIndex(pol, i);
            if (r) profile_add_rule(out, r);
        }
    }

    return WQE_OK;
}

int WqeProfilesCompatible(const WQE_PROFILE *p) {
    if (!p) return 0;
    return (p->meta.min_engine_version <= WQE_VERSION_NUMBER) ? 1 : 0;
}

uint32_t WqeProfilesRequiredVersion(const WQE_PROFILE *p) {
    return p ? p->meta.min_engine_version : 0;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 12 — Activation
 * ═══════════════════════════════════════════════════════════════════════ */

int WqeProfilesActivate(WQE_PROFILES *pm, const char *name,
                          uint32_t trigger, int force)
{
    if (!pm || !name) return WQE_PROFILE_RC_ERR;

    WQE_TIME_MS now = wqe_now_ms();

    /* Snapshot for rollback — WQE_PROFILE is ~4.3 MB so it must live on
     * the heap, not on the stack (STATUS_STACK_OVERFLOW 0xC00000FD). */
    WQE_PROFILE *prev_snapshot = (WQE_PROFILE *)WqeAllocZero(sizeof(WQE_PROFILE));
    if (!prev_snapshot) return WQE_PROFILE_RC_ERR;
    int have_prev = 0;
    char prev_name[WQE_PROFILE_NAME_LEN] = {0};

    wqe_srw_excl(&pm->lock);

    int32_t idx = profile_find_index(pm, name);
    if (idx < 0) {
        wqe_srw_unexcl(&pm->lock);
        WqeFree(prev_snapshot);
        return WQE_PROFILE_RC_NOT_FOUND;
    }

    /* Already active? */
    if (pm->active_idx >= 0 &&
        WqeStrCaseCmp(pm->profiles[pm->active_idx].meta.name, name) == 0) {
        wqe_srw_unexcl(&pm->lock);
        WqeFree(prev_snapshot);
        return WQE_PROFILE_RC_ALREADY_ACTIVE;
    }

    /* Cooldown */
    if (!force && pm->last_switch_ms != 0 &&
        now - pm->last_switch_ms < pm->cfg.auto_switch_cooldown_ms) {
        pm->cooldowns_hit++;
        wqe_srw_unexcl(&pm->lock);
        WqeFree(prev_snapshot);
        return WQE_PROFILE_RC_COOLDOWN;
    }

    /* Save previous state for rollback */
    if (pm->active_idx >= 0) {
        *prev_snapshot = pm->profiles[pm->active_idx];
        WqeStrCopy(prev_name, sizeof(prev_name),
                    pm->profiles[pm->active_idx].meta.name);
        have_prev = 1;
    }

    /* Resolve inheritance — also heap-allocated for the same reason */
    WQE_PROFILE *resolved = (WQE_PROFILE *)WqeAllocZero(sizeof(WQE_PROFILE));
    if (!resolved) {
        wqe_srw_unexcl(&pm->lock);
        WqeFree(prev_snapshot);
        return WQE_PROFILE_RC_ERR;
    }
    if (WqeProfilesResolve(pm, name, resolved) != WQE_OK) {
        /* Fall back to using the profile directly */
        *resolved = pm->profiles[idx];
    }

    /* Validate */
    WQE_PROFILE_DIAG diag;
    if (WqeProfilesValidate(resolved, &diag) != WQE_OK) {
        if (pm->cfg.fail_on_invalid) {
            pm->activations_failed++;
            wqe_srw_unexcl(&pm->lock);
            WqeFree(resolved);
            WqeFree(prev_snapshot);
            return WQE_PROFILE_RC_INVALID;
        }
    }

    uint32_t rules_before = 0;
    {
        WQE_POLICY *pol = WqePolicyGlobal();
        if (pol) rules_before = WqePolicyRuleCount(pol);
    }

    /* Apply to engine */
    uint32_t rules_after = resolved->rule_count;
    WQE_TIME_US t0 = WqeTimerNowUs();
    WQE_STATUS apply_rc = WqeProfilesApplyToEngine(resolved);
    WQE_TIME_US apply_us = WqeTimerNowUs() - t0;

    if (apply_rc != WQE_OK && pm->cfg.rollback_on_error && have_prev) {
        /* Rollback */
        WqeProfilesApplyToEngine(prev_snapshot);
        pm->rollbacks++;
        pm->activations_failed++;
        wqe_srw_unexcl(&pm->lock);
        profile_event(pm, WQE_PROFILE_EV_ROLLBACK, name, prev_name,
                        trigger, rules_before, rules_after,
                        (uint32_t)apply_us,
                        WQE_PROFILE_RC_ERR, "apply_failed_rollback");
        WqeFree(resolved);
        WqeFree(prev_snapshot);
        return WQE_PROFILE_RC_ERR;
    }

    /* Update active */
    pm->previous_idx = pm->active_idx;
    pm->active_idx = idx;
    pm->profiles[idx].flags |= WQE_PROFILE_F_ACTIVE;
    if (pm->previous_idx >= 0) {
        pm->profiles[pm->previous_idx].flags &= ~WQE_PROFILE_F_ACTIVE;
    }
    pm->profiles[idx].last_activated_ms = now;
    pm->profiles[idx].activation_count++;
    pm->per_profile_activations[idx]++;
    pm->last_switch_ms = now;
    pm->last_trigger = trigger;

    pm->activations++;
    pm->total_apply_time_us += apply_us;
    if (apply_us > pm->max_apply_time_us) {
        pm->max_apply_time_us = apply_us;
    }

    if (trigger == WQE_TRIGGER_MANUAL) pm->manual_switches++;
    else if (trigger != 0) pm->auto_switches++;

    wqe_srw_unexcl(&pm->lock);

    profile_event(pm, trigger == WQE_TRIGGER_MANUAL
                    ? WQE_PROFILE_EV_MANUAL_SWITCH
                    : WQE_PROFILE_EV_AUTO_SWITCH,
                    have_prev ? prev_name : "", name,
                    trigger, rules_before, rules_after,
                    (uint32_t)apply_us, WQE_PROFILE_RC_OK, "");

    WqeLog(WQE_LOG_INFO,
            "Profile activated: %s (trigger=%u apply=%llu us)",
            name, trigger, (unsigned long long)apply_us);

    WqeFree(resolved);
    WqeFree(prev_snapshot);
    return WQE_PROFILE_RC_OK;
}

int WqeProfilesDeactivate(WQE_PROFILES *pm) {
    if (!pm) return WQE_PROFILE_RC_ERR;

    /* Activate default profile */
    return WqeProfilesActivate(pm, pm->cfg.default_profile,
                                 WQE_TRIGGER_MANUAL, 1);
}

int WqeProfilesReloadActive(WQE_PROFILES *pm) {
    if (!pm) return WQE_PROFILE_RC_ERR;
    if (pm->active_idx < 0) return WQE_PROFILE_RC_NOT_FOUND;

    const char *name = pm->profiles[pm->active_idx].meta.name;
    return WqeProfilesActivate(pm, name, WQE_TRIGGER_MANUAL, 1);
}

const WQE_PROFILE *WqeProfilesActive(WQE_PROFILES *pm) {
    if (!pm || pm->active_idx < 0) return NULL;
    return &pm->profiles[pm->active_idx];
}

const char *WqeProfilesActiveName(WQE_PROFILES *pm) {
    if (!pm || pm->active_idx < 0) return "";
    return pm->profiles[pm->active_idx].meta.name;
}

const WQE_PROFILE *WqeProfilesPrevious(WQE_PROFILES *pm) {
    if (!pm || pm->previous_idx < 0) return NULL;
    return &pm->profiles[pm->previous_idx];
}

int WqeProfilesRevert(WQE_PROFILES *pm) {
    if (!pm || pm->previous_idx < 0) return WQE_PROFILE_RC_NOT_FOUND;

    /* Swap active and previous */
    int32_t old_active = pm->active_idx;

    const char *name = pm->profiles[pm->previous_idx].meta.name;
    int rc = WqeProfilesActivate(pm, name, WQE_TRIGGER_MANUAL, 1);

    if (rc == WQE_PROFILE_RC_OK) {
        pm->previous_idx = old_active;   /* so we can flip back */
    }
    return rc;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 13 — Auto-switch
 * ═══════════════════════════════════════════════════════════════════════ */

WQE_STATUS WqeProfilesSetAutoSwitch(WQE_PROFILES *pm, int enable) {
    if (!pm) return WQE_ERR_PARAM;
    wqe_srw_excl(&pm->lock);
    pm->cfg.auto_switch_enabled = enable ? 1 : 0;
    wqe_srw_unexcl(&pm->lock);
    return WQE_OK;
}

VOID WqeProfilesOnClassified(WQE_PROFILES *pm, WQE_CLASS cls,
                               double confidence,
                               uint32_t flow_count,
                               WQE_TIME_MS now_ms)
{
    if (!pm) return;

    wqe_srw_excl(&pm->lock);
    pm->last_detected_cls = cls;
    pm->last_detected_conf = confidence;
    pm->last_detected_flows = flow_count;
    pm->last_classified_ms = now_ms;
    wqe_srw_unexcl(&pm->lock);
}

VOID WqeProfilesOnCongestion(WQE_PROFILES *pm, uint32_t line_id,
                               uint32_t severity,
                               WQE_TIME_MS now_ms)
{
    (VOID)line_id; (VOID)severity; (VOID)now_ms;
    if (!pm) return;
    /* Could trigger degradation profile if severity > threshold */
}

VOID WqeProfilesOnLineChange(WQE_PROFILES *pm, uint32_t line_id,
                               uint8_t new_status,
                               WQE_TIME_MS now_ms)
{
    (VOID)line_id; (VOID)new_status; (VOID)now_ms;
    if (!pm) return;
    /* Could trigger failover profile on line down */
}

WQE_STATUS WqeProfilesSuggest(WQE_PROFILES *pm, char *out,
                                uint32_t out_sz)
{
    if (!pm || !out) return WQE_ERR_PARAM;
    (VOID)out_sz;

    wqe_srw_shared(&pm->lock);

    /* If game flows dominate, suggest gaming */
    if (pm->last_detected_cls == WQE_CLASS_GAME &&
        pm->last_detected_conf >= pm->cfg.auto_switch_min_confidence &&
        pm->last_detected_flows >= pm->cfg.auto_switch_min_flows) {
        WqeStrCopy(out, out_sz, "gaming");
        wqe_srw_unshared(&pm->lock);
        return WQE_OK;
    }

    if (pm->last_detected_cls == WQE_CLASS_STREAM &&
        pm->last_detected_conf >= pm->cfg.auto_switch_min_confidence) {
        WqeStrCopy(out, out_sz, "streaming");
        wqe_srw_unshared(&pm->lock);
        return WQE_OK;
    }

    if (pm->last_detected_cls == WQE_CLASS_UPDATE &&
        pm->last_detected_conf >= pm->cfg.auto_switch_min_confidence) {
        WqeStrCopy(out, out_sz, "bulk");
        wqe_srw_unshared(&pm->lock);
        return WQE_OK;
    }

    /* Default */
    WqeStrCopy(out, out_sz, pm->cfg.default_profile);
    wqe_srw_unshared(&pm->lock);
    return WQE_OK;
}

WQE_STATUS WqeProfilesAddTrigger(WQE_PROFILES *pm,
                                   const char *profile_name,
                                   uint32_t trigger_mask,
                                   uint32_t score)
{
    if (!pm || !profile_name) return WQE_ERR_PARAM;

    wqe_srw_excl(&pm->lock);
    int32_t idx = profile_find_index(pm, profile_name);
    if (idx < 0) {
        wqe_srw_unexcl(&pm->lock);
        return WQE_ERR_NOTFOUND;
    }

    pm->profiles[idx].auto_switch_triggers |= trigger_mask;
    if (score > pm->profiles[idx].auto_switch_score) {
        pm->profiles[idx].auto_switch_score = score;
    }
    pm->profiles[idx].flags |= WQE_PROFILE_F_AUTO_SWITCHABLE;
    wqe_srw_unexcl(&pm->lock);
    return WQE_OK;
}

int WqeProfilesAutoTick(WQE_PROFILES *pm, WQE_TIME_MS now_ms) {
    if (!pm) return WQE_PROFILE_RC_ERR;
    if (!pm->cfg.auto_switch_enabled) return WQE_PROFILE_RC_NOT_READY;

    /* Rate-limit auto-eval */
    if (now_ms - pm->last_auto_eval_ms < 1000) {
        return WQE_PROFILE_RC_NOT_READY;
    }
    pm->last_auto_eval_ms = now_ms;

    /* Min hold time */
    if (pm->last_switch_ms != 0 &&
        now_ms - pm->last_switch_ms < pm->cfg.auto_switch_min_hold_ms) {
        return WQE_PROFILE_RC_COOLDOWN;
    }

    /* Classification-based trigger */
    if (pm->last_detected_cls != WQE_CLASS_UNKNOWN &&
        pm->last_detected_conf >= pm->cfg.auto_switch_min_confidence &&
        pm->last_detected_flows >= pm->cfg.auto_switch_min_flows) {

        uint32_t trigger = 0;
        switch (pm->last_detected_cls) {
        case WQE_CLASS_GAME:   trigger = WQE_TRIGGER_CLASS_GAME;   break;
        case WQE_CLASS_STREAM: trigger = WQE_TRIGGER_CLASS_STREAM; break;
        case WQE_CLASS_UPDATE: trigger = WQE_TRIGGER_CLASS_UPDATE; break;
        case WQE_CLASS_VOIP:   trigger = WQE_TRIGGER_CLASS_VOIP;   break;
        case WQE_CLASS_BULK:   trigger = WQE_TRIGGER_CLASS_BULK;   break;
        default: break;
        }

        if (trigger != 0) {
            /* Find best matching profile */
            char candidate[WQE_PROFILE_NAME_LEN] = {0};
            uint32_t best_score = 0;

            wqe_srw_shared(&pm->lock);
            for (uint32_t i = 0; i < pm->profile_count; i++) {
                if (!(pm->profiles[i].flags &
                      WQE_PROFILE_F_AUTO_SWITCHABLE)) continue;
                if (!(pm->profiles[i].auto_switch_triggers &
                      (1u << trigger))) continue;

                if (pm->profiles[i].auto_switch_score > best_score) {
                    best_score = pm->profiles[i].auto_switch_score;
                    WqeStrCopy(candidate, sizeof(candidate),
                                pm->profiles[i].meta.name);
                }
            }
            wqe_srw_unshared(&pm->lock);

            if (candidate[0]) {
                /* Only switch if not already active */
                if (pm->active_idx < 0 ||
                    WqeStrCaseCmp(pm->profiles[pm->active_idx].meta.name,
                                    candidate) != 0) {
                    return WqeProfilesActivate(pm, candidate,
                                                 trigger, 0);
                }
            }
        }
    }

    return WQE_PROFILE_RC_NO_CHANGE == 0 ?
           WQE_PROFILE_RC_OK : WQE_PROFILE_RC_OK;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 14 — Snapshot / rollback
 * ═══════════════════════════════════════════════════════════════════════ */

WQE_STATUS WqeProfilesSnapshotTake(WQE_PROFILES *pm,
                                     WQE_PROFILES_SNAPSHOT **out)
{
    if (!pm || !out) return WQE_ERR_PARAM;

    WQE_PROFILES_SNAPSHOT *snap = (WQE_PROFILES_SNAPSHOT *)WqeAlloc(
                                    sizeof(WQE_PROFILES_SNAPSHOT));
    if (!snap) return WQE_ERR_NOMEM;

    memset(snap, 0, sizeof(*snap));

    /* Pre-allocate the inner profile so we can populate it under the lock
     * without failing mid-critical-section. */
    snap->active_profile = (WQE_PROFILE *)WqeAllocZero(sizeof(WQE_PROFILE));
    if (!snap->active_profile) {
        WqeFree(snap);
        return WQE_ERR_NOMEM;
    }

    wqe_srw_shared(&pm->lock);
    if (pm->active_idx >= 0) {
        *snap->active_profile = pm->profiles[pm->active_idx];
        WqeStrCopy(snap->active_name, sizeof(snap->active_name),
                    pm->profiles[pm->active_idx].meta.name);
    }
    snap->taken_at_ms = wqe_now_ms();
    wqe_srw_unshared(&pm->lock);

    *out = snap;
    return WQE_OK;
}

WQE_STATUS WqeProfilesSnapshotRestore(WQE_PROFILES *pm,
                                        const WQE_PROFILES_SNAPSHOT *snap)
{
    if (!pm || !snap) return WQE_ERR_PARAM;

    if (snap->active_name[0]) {
        WqeProfilesActivate(pm, snap->active_name,
                              WQE_TRIGGER_MANUAL, 1);
    }
    return WQE_OK;
}

VOID WqeProfilesSnapshotFree(WQE_PROFILES_SNAPSHOT *snap) {
    if (!snap) return;
    if (snap->active_profile) WqeFree(snap->active_profile);
    WqeFree(snap);
}

WQE_STATUS WqeProfilesSetRollback(WQE_PROFILES *pm, int enable) {
    if (!pm) return WQE_ERR_PARAM;
    wqe_srw_excl(&pm->lock);
    pm->cfg.rollback_on_error = enable ? 1 : 0;
    wqe_srw_unexcl(&pm->lock);
    return WQE_OK;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 15 — Save / export
 * ═══════════════════════════════════════════════════════════════════════ */

WQE_STATUS WqeProfilesExport(WQE_PROFILES *pm, const char *name,
                               char *buf, uint32_t buf_sz, int format)
{
    if (!pm || !name || !buf) return WQE_ERR_PARAM;
    (VOID)format;

    const WQE_PROFILE *p = WqeProfilesGet(pm, name);
    if (!p) return WQE_PROFILE_RC_NOT_FOUND;

    uint32_t pos = 0;
    int n;

    n = _snprintf_s(buf + pos, buf_sz - pos, _TRUNCATE,
        "[%s]\n"
        "display_name=%s\n"
        "description=%s\n"
        "author=%s\n"
        "version=%s\n"
        "priority=%u\n"
        "rule_count=%u\n"
        "auto_switchable=%d\n"
        "auto_switch_triggers=%u\n"
        "auto_switch_score=%u\n"
        "has_global=%d\n"
        "has_sched=%d\n"
        "has_aqm=%d\n"
        "has_shaper=%d\n"
        "has_lines=%d\n"
        "has_stealth=%d\n"
        "has_adapt=%d\n"
        "has_stats=%d\n",
        p->meta.name,
        p->meta.display_name,
        p->meta.description,
        p->meta.author,
        p->meta.version,
        p->meta.priority,
        p->rule_count,
        (p->flags & WQE_PROFILE_F_AUTO_SWITCHABLE) ? 1 : 0,
        p->auto_switch_triggers,
        p->auto_switch_score,
        p->cfg.has_global, p->cfg.has_sched, p->cfg.has_aqm,
        p->cfg.has_shaper, p->cfg.has_lines, p->cfg.has_stealth,
        p->cfg.has_adapt, p->cfg.has_stats);

    if (n < 0) return WQE_ERR_OVERFLOW;
    pos += (uint32_t)n;

    for (uint32_t i = 0; i < p->rule_count && pos + 256 < buf_sz; i++) {
        const WQE_RULE *r = &p->rules[i];
        n = _snprintf_s(buf + pos, buf_sz - pos, _TRUNCATE,
            "rule_%u_name=%s\n"
            "rule_%u_proto=%u\n"
            "rule_%u_dst_min=%u\n"
            "rule_%u_dst_max=%u\n"
            "rule_%u_size_min=%u\n"
            "rule_%u_size_max=%u\n"
            "rule_%u_delay_ms=%u\n"
            "rule_%u_jitter_ms=%u\n"
            "rule_%u_sched_level=%u\n"
            "rule_%u_sched_weight=%u\n"
            "rule_%u_block=%d\n"
            "rule_%u_drop_percent=%u\n",
            i, r->name,
            i, r->proto,
            i, r->dst_port_min,
            i, r->dst_port_max,
            i, r->size_min,
            i, r->size_max,
            i, r->delay_ms,
            i, r->jitter_ms,
            i, r->sched_level,
            i, r->sched_weight,
            i, r->block ? 1 : 0,
            i, r->drop_percent);
        if (n < 0) break;
        pos += (uint32_t)n;
    }

    return WQE_OK;
}

WQE_STATUS WqeProfilesSave(WQE_PROFILES *pm, const char *name,
                             const char *path, int format)
{
    if (!pm || !name || !path) return WQE_ERR_PARAM;

    char buf[16384];
    WQE_STATUS s = WqeProfilesExport(pm, name, buf, sizeof(buf), format);
    if (s != WQE_OK) return s;

    return WqeWriteFile(path, buf, strlen(buf));
}

WQE_STATUS WqeProfilesImport(WQE_PROFILES *pm, const char *buf,
                               uint32_t buf_len, int format,
                               int overwrite)
{
    if (!pm || !buf) return WQE_ERR_PARAM;
    (VOID)format;
    (VOID)buf_len;

    /* Write to temp file, then load */
    char tmp_path[MAX_PATH];
    DWORD pid = GetCurrentProcessId();
    DWORD tid = GetCurrentThreadId();
    const char *temp_dir = getenv("TEMP");
    if (!temp_dir || !temp_dir[0]) temp_dir = ".";
    _snprintf_s(tmp_path, sizeof(tmp_path), _TRUNCATE,
                 "%s\\wqe_prof_%lu_%lu.ini",
                 temp_dir,
                 (unsigned long)pid, (unsigned long)tid);

    if (WqeWriteFile(tmp_path, buf, buf_len) != WQE_OK) {
        return WQE_ERR_IO;
    }

    WQE_STATUS s = WqeProfilesLoad(pm, tmp_path, WQE_FMT_INI, overwrite);
    DeleteFileA(tmp_path);
    return s;
}

WQE_STATUS WqeProfilesSaveActive(WQE_PROFILES *pm, const char *path,
                                   int format)
{
    if (!pm || !path) return WQE_ERR_PARAM;
    if (pm->active_idx < 0) return WQE_PROFILE_RC_NOT_FOUND;

    return WqeProfilesSave(pm, pm->profiles[pm->active_idx].meta.name,
                             path, format);
}

WQE_STATUS WqeProfilesSaveState(WQE_PROFILES *pm) {
    if (!pm) return WQE_ERR_PARAM;
    if (!pm->cfg.state_file[0]) return WQE_ERR_PARAM;

    char buf[256];
    _snprintf_s(buf, sizeof(buf), _TRUNCATE,
                 "active_profile=%s\n",
                 WqeProfilesActiveName(pm));

    return WqeWriteFile(pm->cfg.state_file, buf, strlen(buf));
}

WQE_STATUS WqeProfilesLoadState(WQE_PROFILES *pm) {
    if (!pm) return WQE_ERR_PARAM;
    if (!pm->cfg.state_file[0]) return WQE_ERR_PARAM;

    void *data = NULL;
    size_t sz = 0;
    if (WqeReadFileAlloc(pm->cfg.state_file, &data, &sz) != WQE_OK) {
        return WQE_ERR_IO;
    }

    /* Parse "active_profile=NAME" */
    char *line = strstr((char *)data, "active_profile=");
    if (line) {
        char name[WQE_PROFILE_NAME_LEN];
        char *start = line + strlen("active_profile=");
        char *end = strchr(start, '\n');
        uint32_t len = end ? (uint32_t)(end - start)
                            : (uint32_t)strlen(start);
        if (len >= sizeof(name)) len = sizeof(name) - 1;
        memcpy(name, start, len);
        name[len] = 0;
        WqeStrTrim(name);
        if (name[0]) {
            WqeProfilesActivate(pm, name, WQE_TRIGGER_MANUAL, 1);
        }
    }

    WqeFree(data);
    return WQE_OK;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 16 — Editing
 * ═══════════════════════════════════════════════════════════════════════ */

WQE_STATUS WqeProfilesCreateEmpty(WQE_PROFILES *pm, const char *name,
                                    WQE_PROFILE **out)
{
    if (!pm || !name) return WQE_ERR_PARAM;
    if (WqeProfilesExists(pm, name)) return WQE_PROFILE_RC_ALREADY_ACTIVE;

    wqe_srw_excl(&pm->lock);
    if (pm->profile_count >= WQE_PROFILE_MAX) {
        wqe_srw_unexcl(&pm->lock);
        return WQE_ERR_FULL;
    }

    WQE_PROFILE *p = &pm->profiles[pm->profile_count];
    profile_clear(p);
    p->flags = WQE_PROFILE_F_LOADED;
    profile_meta_init(&p->meta, name, "", "", 50);

    if (out) *out = p;
    pm->profile_count++;

    wqe_srw_unexcl(&pm->lock);
    return WQE_OK;
}

WQE_STATUS WqeProfilesClone(WQE_PROFILES *pm, const char *src,
                              const char *dst, int overwrite)
{
    if (!pm || !src || !dst) return WQE_ERR_PARAM;

    const WQE_PROFILE *sp = WqeProfilesGet(pm, src);
    if (!sp) return WQE_PROFILE_RC_NOT_FOUND;

    /* WQE_PROFILE is ~4.3 MB; keep `copy` on the heap to avoid stack
     * overflow (STATUS_STACK_OVERFLOW 0xC00000FD). */
    WQE_PROFILE *copy = (WQE_PROFILE *)WqeAlloc(sizeof(WQE_PROFILE));
    if (!copy) return WQE_PROFILE_RC_ERR;
    *copy = *sp;
    WqeStrCopy(copy->meta.name, sizeof(copy->meta.name), dst);
    WqeStrCopy(copy->meta.display_name, sizeof(copy->meta.display_name), dst);
    copy->flags &= ~WQE_PROFILE_F_BUILTIN;
    copy->flags |= WQE_PROFILE_F_LOADED;

    {
        WQE_STATUS reg_rc = WqeProfilesRegister(pm, copy, overwrite);
        WqeFree(copy);
        return reg_rc;
    }
}

WQE_STATUS WqeProfilesDelete(WQE_PROFILES *pm, const char *name) {
    return WqeProfilesUnload(pm, name);
}

WQE_STATUS WqeProfilesRename(WQE_PROFILES *pm, const char *old_name,
                               const char *new_name)
{
    if (!pm || !old_name || !new_name) return WQE_ERR_PARAM;

    wqe_srw_excl(&pm->lock);
    int32_t idx = profile_find_index(pm, old_name);
    if (idx < 0) {
        wqe_srw_unexcl(&pm->lock);
        return WQE_PROFILE_RC_NOT_FOUND;
    }
    if (profile_find_index(pm, new_name) >= 0) {
        wqe_srw_unexcl(&pm->lock);
        return WQE_PROFILE_RC_ALREADY_ACTIVE;
    }
    WqeStrCopy(pm->profiles[idx].meta.name,
                sizeof(pm->profiles[idx].meta.name), new_name);
    pm->profiles[idx].meta.modified_ms = wqe_now_ms();
    wqe_srw_unexcl(&pm->lock);
    return WQE_OK;
}

WQE_STATUS WqeProfilesSetMeta(WQE_PROFILES *pm, const char *name,
                                const WQE_PROFILE_META *meta)
{
    if (!pm || !name || !meta) return WQE_ERR_PARAM;

    wqe_srw_excl(&pm->lock);
    int32_t idx = profile_find_index(pm, name);
    if (idx < 0) {
        wqe_srw_unexcl(&pm->lock);
        return WQE_ERR_NOTFOUND;
    }

    WQE_PROFILE_META copy = *meta;
    /* Preserve name identity if not set */
    if (!copy.name[0]) WqeStrCopy(copy.name, sizeof(copy.name), name);
    pm->profiles[idx].meta = copy;
    pm->profiles[idx].meta.modified_ms = wqe_now_ms();
    wqe_srw_unexcl(&pm->lock);
    return WQE_OK;
}

WQE_STATUS WqeProfilesAddRule(WQE_PROFILES *pm, const char *name,
                                const WQE_RULE *rule)
{
    if (!pm || !name || !rule) return WQE_ERR_PARAM;

    wqe_srw_excl(&pm->lock);
    int32_t idx = profile_find_index(pm, name);
    if (idx < 0) {
        wqe_srw_unexcl(&pm->lock);
        return WQE_ERR_NOTFOUND;
    }
    profile_add_rule(&pm->profiles[idx], rule);
    wqe_srw_unexcl(&pm->lock);
    return WQE_OK;
}

WQE_STATUS WqeProfilesRemoveRule(WQE_PROFILES *pm, const char *name,
                                   uint32_t rule_id)
{
    if (!pm || !name) return WQE_ERR_PARAM;

    wqe_srw_excl(&pm->lock);
    int32_t idx = profile_find_index(pm, name);
    if (idx < 0) {
        wqe_srw_unexcl(&pm->lock);
        return WQE_ERR_NOTFOUND;
    }
    WQE_PROFILE *p = &pm->profiles[idx];
    for (uint32_t i = 0; i < p->rule_count; i++) {
        if (p->rules[i].id == rule_id) {
            for (uint32_t j = i; j + 1 < p->rule_count; j++) {
                p->rules[j] = p->rules[j + 1];
            }
            p->rule_count--;
            break;
        }
    }
    wqe_srw_unexcl(&pm->lock);
    return WQE_OK;
}

WQE_PROFILE *WqeProfilesBeginEdit(WQE_PROFILES *pm, const char *name) {
    if (!pm || !name) return NULL;

    int32_t idx = profile_find_index(pm, name);
    if (idx < 0) return NULL;

    WQE_PROFILE *copy = (WQE_PROFILE *)WqeAlloc(sizeof(WQE_PROFILE));
    if (!copy) return NULL;
    *copy = pm->profiles[idx];
    return copy;
}

WQE_STATUS WqeProfilesCommitEdit(WQE_PROFILES *pm, WQE_PROFILE *edited) {
    if (!pm || !edited) return WQE_ERR_PARAM;
    edited->meta.modified_ms = wqe_now_ms();
    WQE_STATUS s = WqeProfilesRegister(pm, edited, 1);
    WqeFree(edited);
    return s;
}

VOID WqeProfilesCancelEdit(WQE_PROFILES *pm, WQE_PROFILE *edited) {
    (VOID)pm;
    if (edited) WqeFree(edited);
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 17 — Statistics
 * ═══════════════════════════════════════════════════════════════════════ */

VOID WqeProfilesGetStats(WQE_PROFILES *pm, WQE_PROFILES_STATS *out) {
    if (!pm || !out) return;
    memset(out, 0, sizeof(*out));

    wqe_srw_shared(&pm->lock);

    out->profiles_loaded = pm->profile_count;
    out->profiles_active = pm->active_idx >= 0 ? 1 : 0;

    for (uint32_t i = 0; i < pm->profile_count; i++) {
        if (pm->profiles[i].flags & WQE_PROFILE_F_BUILTIN)
            out->profiles_builtin++;
        else
            out->profiles_user++;
    }

    out->activations = pm->activations;
    out->activations_failed = pm->activations_failed;
    out->auto_switches = pm->auto_switches;
    out->manual_switches = pm->manual_switches;
    out->rollbacks = pm->rollbacks;
    out->cooldowns_hit = pm->cooldowns_hit;

    out->total_apply_time_us = pm->total_apply_time_us;
    out->max_apply_time_us = pm->max_apply_time_us;
    out->avg_apply_time_us = pm->activations
                           ? pm->total_apply_time_us / pm->activations
                           : 0;

    for (uint32_t i = 0; i < pm->profile_count; i++) {
        out->per_profile_activations[i] = pm->per_profile_activations[i];
    }

    if (pm->active_idx >= 0) {
        WqeStrCopy(out->active_profile, sizeof(out->active_profile),
                    pm->profiles[pm->active_idx].meta.name);
        out->active_since_ms = pm->profiles[pm->active_idx].last_activated_ms;
    }
    out->last_switch_ms = pm->last_switch_ms;
    out->switches_last_hour = pm->switches_last_hour;
    out->switches_last_day = pm->switches_last_day;

    wqe_srw_unshared(&pm->lock);
}

VOID WqeProfilesResetStats(WQE_PROFILES *pm) {
    if (!pm) return;
    wqe_srw_excl(&pm->lock);
    pm->activations = 0;
    pm->activations_failed = 0;
    pm->auto_switches = 0;
    pm->manual_switches = 0;
    pm->rollbacks = 0;
    pm->cooldowns_hit = 0;
    pm->total_apply_time_us = 0;
    pm->max_apply_time_us = 0;
    wqe_srw_unexcl(&pm->lock);
}

VOID WqeProfilesGetGlobalStats(WQE_PROFILES_GLOBAL_STATS *out) {
    if (!out) return;
    memset(out, 0, sizeof(*out));
    if (!g_prof_reg.initialized) return;

    EnterCriticalSection(&g_prof_reg.lock);
    struct WQE_PROFILES_S *pm = g_prof_reg.head;
    while (pm) {
        out->managers_live++;
        out->total_activations += pm->activations;
        out->total_auto_switches += pm->auto_switches;
        out->total_manual_switches += pm->manual_switches;
        out->total_profiles += pm->profile_count;
        pm = pm->reg_next;
    }
    LeaveCriticalSection(&g_prof_reg.lock);
}

VOID WqeProfilesResetGlobalStats(VOID) {
    if (!g_prof_reg.initialized) return;
    EnterCriticalSection(&g_prof_reg.lock);
    struct WQE_PROFILES_S *pm = g_prof_reg.head;
    while (pm) {
        WqeProfilesResetStats(pm);
        pm = pm->reg_next;
    }
    LeaveCriticalSection(&g_prof_reg.lock);
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 18 — Suggestions / migration / merge with default
 * ═══════════════════════════════════════════════════════════════════════ */

WQE_STATUS WqeProfilesSuggestBuiltin(uint32_t game_flows,
                                       uint32_t stream_flows,
                                       uint32_t update_flows,
                                       uint32_t voip_flows,
                                       uint64_t total_bps,
                                       int congested,
                                       char *out, uint32_t out_sz)
{
    if (!out) return WQE_ERR_PARAM;
    (VOID)total_bps;

    if (congested) {
        WqeStrCopy(out, out_sz, "degraded");
        return WQE_OK;
    }
    if (voip_flows > 0 && voip_flows >= game_flows) {
        WqeStrCopy(out, out_sz, "voip");
        return WQE_OK;
    }
    if (game_flows >= 1) {
        WqeStrCopy(out, out_sz, "gaming");
        return WQE_OK;
    }
    if (stream_flows >= 1) {
        WqeStrCopy(out, out_sz, "streaming");
        return WQE_OK;
    }
    if (update_flows >= 2) {
        WqeStrCopy(out, out_sz, "bulk");
        return WQE_OK;
    }
    WqeStrCopy(out, out_sz, "balanced");
    return WQE_OK;
}

WQE_STATUS WqeProfilesMigrate(WQE_PROFILE *profile,
                                uint32_t from_version,
                                uint32_t to_version)
{
    if (!profile) return WQE_ERR_PARAM;
    if (from_version == to_version) return WQE_OK;

    /* No migrations defined yet for v1→v2; just update version */
    WqeStrCopy(profile->meta.version, sizeof(profile->meta.version),
                WQE_VERSION_STRING);
    profile->meta.min_engine_version = WQE_VERSION_NUMBER;

    return WQE_OK;
}

WQE_STATUS WqeProfilesMergeWithDefault(WQE_PROFILE *user_profile,
                                         const WQE_PROFILE *new_default,
                                         WQE_PROFILE *out)
{
    if (!user_profile || !new_default || !out) return WQE_ERR_PARAM;

    /* Merge: user takes precedence */
    return WqeProfilesMerge(new_default, user_profile,
                              WQE_MERGE_OVERRIDE, out);
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 19 — Debug / JSON
 * ═══════════════════════════════════════════════════════════════════════ */

VOID WqeProfilesDumpState(WQE_PROFILES *pm, WQE_LOG_LEVEL level) {
    if (!pm) return;
    WqeLog(level, "Profiles manager:");
    WqeLog(level, "  count=%u active='%s'",
            pm->profile_count, WqeProfilesActiveName(pm));
    WqeLog(level, "  activations=%llu auto=%llu manual=%llu rollbacks=%llu",
            (unsigned long long)pm->activations,
            (unsigned long long)pm->auto_switches,
            (unsigned long long)pm->manual_switches,
            (unsigned long long)pm->rollbacks);
    WqeLog(level, "  apply_time avg=%llu us max=%llu us",
            pm->activations
                ? (unsigned long long)(pm->total_apply_time_us /
                                        pm->activations)
                : 0,
            (unsigned long long)pm->max_apply_time_us);

    for (uint32_t i = 0; i < pm->profile_count; i++) {
        const WQE_PROFILE *p = &pm->profiles[i];
        WqeLog(level, "  [%u] '%s' priority=%u rules=%u flags=0x%X",
                i, p->meta.name, p->meta.priority,
                p->rule_count, p->flags);
    }
}

VOID WqeProfilesDumpProfile(const WQE_PROFILE *p, WQE_LOG_LEVEL level) {
    if (!p) return;
    WqeLog(level, "Profile '%s':", p->meta.name);
    WqeLog(level, "  display='%s' desc='%s'",
            p->meta.display_name, p->meta.description);
    WqeLog(level, "  author='%s' version='%s' priority=%u",
            p->meta.author, p->meta.version, p->meta.priority);
    WqeLog(level, "  rules=%u flags=0x%X",
            p->rule_count, p->flags);
    WqeLog(level, "  parent='%s'", p->meta.parent);
    if (p->meta.tag_count > 0) {
        WqeLog(level, "  tags:");
        for (uint32_t i = 0; i < p->meta.tag_count; i++) {
            WqeLog(level, "    %s", p->meta.tags[i]);
        }
    }
}

VOID WqeProfilesDumpEvent(const WQE_PROFILE_EVENT *ev,
                            WQE_LOG_LEVEL level)
{
    if (!ev) return;
    WqeLog(level,
            "Event t=%llu kind=%u '%s' -> '%s' trigger=%u "
            "rules %u->%u apply=%u us result=%u %s",
            (unsigned long long)ev->timestamp_ms,
            ev->kind, ev->from_profile, ev->to_profile,
            ev->trigger, ev->rules_before, ev->rules_after,
            ev->apply_time_us, ev->result, ev->reason);
}

WQE_STATUS WqeProfilesStatsToJson(WQE_PROFILES *pm,
                                    char *buf, uint32_t buf_sz)
{
    if (!pm || !buf) return WQE_ERR_PARAM;

    WQE_PROFILES_STATS s;
    WqeProfilesGetStats(pm, &s);

    int n = _snprintf_s(buf, buf_sz, _TRUNCATE,
        "{\"profiles_loaded\":%u,\"profiles_active\":%u,"
        "\"profiles_builtin\":%u,\"profiles_user\":%u,"
        "\"activations\":%llu,\"activations_failed\":%llu,"
        "\"auto_switches\":%llu,\"manual_switches\":%llu,"
        "\"rollbacks\":%llu,\"cooldowns_hit\":%llu,"
        "\"total_apply_time_us\":%llu,\"max_apply_time_us\":%llu,"
        "\"active_profile\":\"%s\"}",
        s.profiles_loaded, s.profiles_active,
        s.profiles_builtin, s.profiles_user,
        (unsigned long long)s.activations,
        (unsigned long long)s.activations_failed,
        (unsigned long long)s.auto_switches,
        (unsigned long long)s.manual_switches,
        (unsigned long long)s.rollbacks,
        (unsigned long long)s.cooldowns_hit,
        (unsigned long long)s.total_apply_time_us,
        (unsigned long long)s.max_apply_time_us,
        s.active_profile);

    return (n > 0) ? WQE_OK : WQE_ERR_OVERFLOW;
}

WQE_STATUS WqeProfilesProfileToJson(const WQE_PROFILE *p,
                                      char *buf, uint32_t buf_sz)
{
    if (!p || !buf) return WQE_ERR_PARAM;

    int n = _snprintf_s(buf, buf_sz, _TRUNCATE,
        "{\"name\":\"%s\",\"display_name\":\"%s\","
        "\"description\":\"%s\",\"author\":\"%s\","
        "\"version\":\"%s\",\"priority\":%u,"
        "\"parent\":\"%s\",\"rule_count\":%u,\"flags\":%u,"
        "\"tag_count\":%u,"
        "\"auto_switch_triggers\":%u,\"auto_switch_score\":%u}",
        p->meta.name, p->meta.display_name,
        p->meta.description, p->meta.author,
        p->meta.version, p->meta.priority,
        p->meta.parent, p->rule_count, p->flags,
        p->meta.tag_count,
        p->auto_switch_triggers, p->auto_switch_score);

    return (n > 0) ? WQE_OK : WQE_ERR_OVERFLOW;
}

WQE_STATUS WqeProfilesEventToJson(const WQE_PROFILE_EVENT *ev,
                                    char *buf, uint32_t buf_sz)
{
    if (!ev || !buf) return WQE_ERR_PARAM;

    int n = _snprintf_s(buf, buf_sz, _TRUNCATE,
        "{\"t_ms\":%llu,\"kind\":%u,\"from\":\"%s\",\"to\":\"%s\","
        "\"trigger\":%u,\"rules_before\":%u,\"rules_after\":%u,"
        "\"apply_us\":%u,\"result\":%u,\"reason\":\"%s\"}",
        (unsigned long long)ev->timestamp_ms,
        ev->kind, ev->from_profile, ev->to_profile,
        ev->trigger, ev->rules_before, ev->rules_after,
        ev->apply_time_us, ev->result, ev->reason);

    return (n > 0) ? WQE_OK : WQE_ERR_OVERFLOW;
}

WQE_STATUS WqeProfilesExplain(WQE_PROFILES *pm, char *buf,
                                uint32_t buf_sz)
{
    if (!pm || !buf) return WQE_ERR_PARAM;

    uint32_t pos = 0;
    int n = _snprintf_s(buf + pos, buf_sz - pos, _TRUNCATE,
        "Active profile: %s\n", WqeProfilesActiveName(pm));
    if (n < 0) return WQE_ERR_OVERFLOW;
    pos += (uint32_t)n;

    n = _snprintf_s(buf + pos, buf_sz - pos, _TRUNCATE,
        "Last switch: %llums ago\n",
        pm->last_switch_ms
            ? (unsigned long long)(wqe_now_ms() - pm->last_switch_ms)
            : 0);
    if (n > 0) pos += (uint32_t)n;

    n = _snprintf_s(buf + pos, buf_sz - pos, _TRUNCATE,
        "Last classification: cls=%s conf=%.2f flows=%u\n",
        WqeClassName(pm->last_detected_cls),
        pm->last_detected_conf,
        pm->last_detected_flows);
    if (n > 0) pos += (uint32_t)n;

    /* Recent events */
    WQE_PROFILE_EVENT events[8];
    uint32_t en = WqeProfilesGetEvents(pm, events, 8);
    n = _snprintf_s(buf + pos, buf_sz - pos, _TRUNCATE,
        "\nRecent events (%u):\n", en);
    if (n > 0) pos += (uint32_t)n;

    for (uint32_t i = 0; i < en && pos + 128 < buf_sz; i++) {
        n = _snprintf_s(buf + pos, buf_sz - pos, _TRUNCATE,
            "  kind=%u '%s' -> '%s' trigger=%u result=%u\n",
            events[i].kind, events[i].from_profile,
            events[i].to_profile, events[i].trigger,
            events[i].result);
        if (n < 0) break;
        pos += (uint32_t)n;
    }
    return WQE_OK;
}

WQE_STATUS WqeProfilesSimulateActivate(WQE_PROFILES *pm,
                                         const char *name,
                                         WQE_PROFILE_DIAG *out)
{
    if (!pm || !name) return WQE_ERR_PARAM;
    if (out) memset(out, 0, sizeof(*out));

    int32_t idx = profile_find_index(pm, name);
    if (idx < 0) {
        if (out) {
            out->errors = 1;
            WqeStrCopy(out->messages[0], 160,
                        "profile not found");
            out->msg_count = 1;
        }
        return WQE_PROFILE_RC_NOT_FOUND;
    }

    /* WQE_PROFILE is ~4.3 MB; keep `resolved` on the heap to avoid
     * stack overflow (STATUS_STACK_OVERFLOW 0xC00000FD). */
    WQE_PROFILE *resolved = (WQE_PROFILE *)WqeAllocZero(sizeof(WQE_PROFILE));
    if (!resolved) return WQE_PROFILE_RC_ERR;
    if (WqeProfilesResolve(pm, name, resolved) != WQE_OK) {
        *resolved = pm->profiles[idx];
    }

    {
        WQE_STATUS v_rc = WqeProfilesValidate(resolved, out);
        WqeFree(resolved);
        return v_rc;
    }
}