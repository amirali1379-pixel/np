/* ═══════════════════════════════════════════════════════════════════════
 *  wqe_profiles.h
 *
 *  QoS Engine — Profile management.
 *
 *  این فایل مسئول مدیریت پروفایل‌های آماده (preset configurations) است.
 *  هر profile یک مجموعه‌ی کامل از ruleها + config بخش‌های مختلف است
 *  که می‌تواند به صورت atomic فعال/غیرفعال شود.
 *
 *  مفهوم Profile:
 *
 *      Profile = Rules + Config + Metadata
 *
 *      - Rules:        لیست کامل از WQE_RULE
 *      - Config:       تنظیمات global/detect/classifier/aqm/sched/...
 *      - Metadata:     نام، توضیح، tags، اولویت
 *
 *  کاربرد اصلی:
 *
 *      1. Switch سریع بین سناریوها
 *         - "gaming" → کمترین latency، fast lane
 *         - "streaming" → bandwidth stable، bigger buffer
 *         - "balanced" → پیش‌فرض
 *
 *      2. Auto-switch based on classification
 *         - اگر بازی تشخیص داده شد → profile gaming
 *         - اگر stream غالب شد → profile streaming
 *
 *      3. Backup/Restore
 *         - snapshot از rules + config
 *         - rollback به نسخه‌ی قبلی
 *
 *      4. Inheritance
 *         - profile base + delta
 *         - کاهش duplication
 *
 *      5. Import/Export
 *         - JSON/INI/TOML
 *         - اشتراک با دیگران
 *
 *      6. Versioning
 *         - هر profile با version
 *         - migration خودکار
 *
 *  جریان کار:
 *
 *      1. WqeProfilesInit
 *      2. WqeProfilesLoadDir("profiles/")   → همه profileها
 *      3. WqeProfilesActivate("gaming")     → atomic apply
 *      4. در طول اجرا:
 *         - auto-switch بر اساس classification
 *         - manual switch از API
 *      5. WqeProfilesShutdown
 *
 *  Project : Windivert Relay / QoS Engine v2
 *  ABI     : 2.0.0
 *
 *  Copyright (c) 2024-2025
 *  SPDX-License-Identifier: MIT
 * ═══════════════════════════════════════════════════════════════════════ */

#ifndef WQE_PROFILES_H
#define WQE_PROFILES_H

#include "wqe_types.h"
#include "wqe_config.h"
#include "wqe_stealth.h"   /* WQE_STEALTH_CFG (used in WQE_PROFILE_CFG_OVERRIDE) */
#include "wqe_stats.h"     /* WQE_STATS_CFG   (used in WQE_PROFILE_CFG_OVERRIDE) */

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 1 — Constants
 * ═══════════════════════════════════════════════════════════════════════ */

/* ─── Profile limits ─── */
#define WQE_PROFILE_MAX             64
#define WQE_PROFILE_NAME_LEN        32
#define WQE_PROFILE_DESC_LEN        256
#define WQE_PROFILE_TAG_LEN         32
#define WQE_PROFILE_MAX_TAGS        8
#define WQE_PROFILE_PATH_LEN        260
#define WQE_PROFILE_AUTHOR_LEN      64
#define WQE_PROFILE_VERSION_LEN     16

/* ─── Auto-switch ─── */
#define WQE_PROFILE_SWITCH_COOLDOWN_MS   30000   /* 30 s between switches */
#define WQE_PROFILE_SWITCH_MIN_HOLD_MS   60000   /* min hold current */
#define WQE_PROFILE_SWITCH_MIN_CONF      0.75    /* min classifier conf */
#define WQE_PROFILE_SWITCH_MIN_FLOWS     3       /* min flows of that class */
#define WQE_PROFILE_SWITCH_HYSTERESIS_MS 15000   /* anti-flap */

/* ─── Triggers ─── */
#define WQE_TRIGGER_NONE                 0
#define WQE_TRIGGER_CLASS_GAME           1
#define WQE_TRIGGER_CLASS_STREAM         2
#define WQE_TRIGGER_CLASS_UPDATE         3
#define WQE_TRIGGER_CLASS_VOIP           4
#define WQE_TRIGGER_CLASS_BULK           5
#define WQE_TRIGGER_CONGESTION           6
#define WQE_TRIGGER_TIME_OF_DAY          7
#define WQE_TRIGGER_MANUAL               8
#define WQE_TRIGGER_LINE_CHANGE          9
#define WQE_TRIGGER_APP_START           10
#define WQE_TRIGGER_APP_STOP            11
#define WQE_TRIGGER_TRAFFIC_PATTERN     12
#define WQE_TRIGGER_MAX                 13

/* ─── Merge modes (inheritance) ─── */
#define WQE_MERGE_REPLACE                0   /* child replaces parent */
#define WQE_MERGE_PREPEND                1   /* child rules first */
#define WQE_MERGE_APPEND                 2   /* child rules after parent */
#define WQE_MERGE_UNION                   3   /* dedup by name */
#define WQE_MERGE_OVERRIDE                4   /* child fields override */

/* ─── Import / Export formats ─── */
#define WQE_FMT_AUTO                     0
#define WQE_FMT_INI                      1
#define WQE_FMT_JSON                     2
#define WQE_FMT_TOML                     3
#define WQE_FMT_YAML                     4

/* ─── Flags ─── */
#define WQE_PROFILE_F_INITIALIZED        (1u << 0)
#define WQE_PROFILE_F_LOADED             (1u << 1)
#define WQE_PROFILE_F_ACTIVE             (1u << 2)
#define WQE_PROFILE_F_READONLY           (1u << 3)
#define WQE_PROFILE_F_BUILTIN            (1u << 4)
#define WQE_PROFILE_F_AUTO_SWITCHABLE    (1u << 5)
#define WQE_PROFILE_F_HAS_PARENT         (1u << 6)
#define WQE_PROFILE_F_MODIFIED           (1u << 7)
#define WQE_PROFILE_F_VALIDATED          (1u << 8)
#define WQE_PROFILE_F_SIGNED             (1u << 9)

/* ─── Result codes ─── */
#define WQE_PROFILE_RC_OK                0
#define WQE_PROFILE_RC_NOT_FOUND         1
#define WQE_PROFILE_RC_ALREADY_ACTIVE    2
#define WQE_PROFILE_RC_COOLDOWN          3
#define WQE_PROFILE_RC_IN_USE            4
#define WQE_PROFILE_RC_READONLY          5
#define WQE_PROFILE_RC_INVALID           6
#define WQE_PROFILE_RC_MERGE_ERROR       7
/* Extra RCs used by wqe_profiles.c — kept here so the .c doesn't have
 * to re-define them locally. */
#define WQE_PROFILE_RC_NOT_READY         8
#define WQE_PROFILE_RC_NO_CHANGE         9
#define WQE_PROFILE_RC_ERR              -1

/* ─── Builtin profile names ─── */
#define WQE_PROFILE_NAME_BALANCED        "balanced"
#define WQE_PROFILE_NAME_GAMING          "gaming"
#define WQE_PROFILE_NAME_STREAMING       "streaming"
#define WQE_PROFILE_NAME_LOW_LATENCY     "low-latency"
#define WQE_PROFILE_NAME_VOIP            "voip"
#define WQE_PROFILE_NAME_BULK            "bulk"
#define WQE_PROFILE_NAME_HOME            "home"
#define WQE_PROFILE_NAME_ENTERPRISE      "enterprise"
#define WQE_PROFILE_NAME_MOBILE          "mobile"
#define WQE_PROFILE_NAME_FAILOVER        "failover"
#define WQE_PROFILE_NAME_DEGRADED        "degraded"
#define WQE_PROFILE_NAME_NIGHT           "night"

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 2 — Profile metadata
 * ═══════════════════════════════════════════════════════════════════════ */

typedef struct WQE_PROFILE_META_S {
    char        name[WQE_PROFILE_NAME_LEN];
    char        display_name[WQE_PROFILE_NAME_LEN];
    char        description[WQE_PROFILE_DESC_LEN];
    char        author[WQE_PROFILE_AUTHOR_LEN];
    char        version[WQE_PROFILE_VERSION_LEN];

    uint32_t    flags;
    WQE_TIME_MS created_ms;
    WQE_TIME_MS modified_ms;

    /* ─── Tags ─── */
    char        tags[WQE_PROFILE_MAX_TAGS][WQE_PROFILE_TAG_LEN];
    uint32_t    tag_count;

    /* ─── Priority (for auto-switch) ─── */
    uint32_t    priority;               /* higher = prefer */

    /* ─── Compatibility ─── */
    uint32_t    min_engine_version;     /* WQE_VERSION_NUMBER */

    /* ─── Parent (for inheritance) ─── */
    char        parent[WQE_PROFILE_NAME_LEN];

    /* ─── Path (if loaded from file) ─── */
    char        source_path[WQE_PROFILE_PATH_LEN];
} WQE_PROFILE_META;

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 3 — Profile contents
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * A profile contains:
 *   - Rules:     full list of WQE_RULE (as overrides or complete)
 *   - Config:    partial config (only fields that differ from global)
 *
 * To keep memory reasonable, we store complete rules but only the
 * config sections that the profile modifies.
 */

typedef struct WQE_PROFILE_CFG_OVERRIDE_S {
    /* ─── Which sections are overridden ─── */
    uint32_t    has_global      : 1;
    uint32_t    has_detect      : 1;
    uint32_t    has_classifier  : 1;
    uint32_t    has_sched       : 1;
    uint32_t    has_aqm         : 1;
    uint32_t    has_shaper      : 1;
    uint32_t    has_lines       : 1;
    uint32_t    has_stealth     : 1;
    uint32_t    has_adapt       : 1;
    uint32_t    has_stats       : 1;
    uint32_t    _reserved       : 22;

    /* ─── Actual overrides ─── */
    WQE_GLOBAL_CFG       global;
    WQE_DETECT_CFG       detect;
    WQE_CLASSIFIER_CFG   classifier;
    WQE_SCHED_CFG        sched;
    /* WQE_AQM_CFG aqm;      — removed (wqe_aqm.h deleted) */
    /* WQE_SHAPER_CFG shaper; — removed (wqe_shaper.h deleted) */
    WQE_LINES_CFG        lines;
    WQE_STEALTH_CFG      stealth;
    WQE_ADAPT_CFG        adapt;   /* still defined in wqe_config.h */
    WQE_STATS_CFG        stats;
} WQE_PROFILE_CFG_OVERRIDE;

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 4 — Full profile
 * ═══════════════════════════════════════════════════════════════════════ */

typedef struct WQE_PROFILE_S {
    /* ─── Identity ─── */
    WQE_PROFILE_META    meta;

    /* ─── Rules ─── */
    uint32_t            rule_count;
    WQE_RULE            rules[WQE_MAX_RULES];

    /* ─── Config overrides ─── */
    WQE_PROFILE_CFG_OVERRIDE cfg;

    /* ─── Auto-switch metadata ─── */
    uint32_t            auto_switch_triggers;   /* bitmask of WQE_TRIGGER_* */
    uint32_t            auto_switch_score;      /* for tie-breaking */
    WQE_TIME_MS         last_activated_ms;
    uint32_t            activation_count;

    /* ─── Runtime state ─── */
    uint32_t            flags;
    uint32_t            ref_count;
} WQE_PROFILE;

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 5 — Profile manager (opaque)
 * ═══════════════════════════════════════════════════════════════════════ */

typedef struct WQE_PROFILES_S WQE_PROFILES;

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 6 — Profile manager configuration
 * ═══════════════════════════════════════════════════════════════════════ */

typedef struct WQE_PROFILES_CFG_S {
    /* ─── Loading ─── */
    char        profile_dir[WQE_PROFILE_PATH_LEN];
    char        default_profile[WQE_PROFILE_NAME_LEN];
    uint32_t    load_flags;

    /* ─── Auto-switch ─── */
    int         auto_switch_enabled;
    uint32_t    auto_switch_cooldown_ms;
    uint32_t    auto_switch_min_hold_ms;
    double      auto_switch_min_confidence;
    uint32_t    auto_switch_min_flows;
    uint32_t    auto_switch_hysteresis_ms;

    /* ─── Persistence ─── */
    int         save_on_switch;
    char        state_file[WQE_PROFILE_PATH_LEN];

    /* ─── Validation ─── */
    int         validate_on_load;
    int         fail_on_invalid;

    /* ─── Activation ─── */
    int         hot_swap;               /* apply without dropping packets */
    uint32_t    activate_timeout_ms;
    int         rollback_on_error;

    /* ─── Import/Export ─── */
    int         default_format;
    int         pretty_print;
} WQE_PROFILES_CFG;

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 7 — Activation events
 * ═══════════════════════════════════════════════════════════════════════ */

typedef struct WQE_PROFILE_EVENT_S {
    WQE_TIME_MS  timestamp_ms;
    uint32_t     kind;                  /* event type */
    char         from_profile[WQE_PROFILE_NAME_LEN];
    char         to_profile[WQE_PROFILE_NAME_LEN];
    uint32_t     trigger;               /* WQE_TRIGGER_* */
    uint32_t     rules_before;
    uint32_t     rules_after;
    uint32_t     apply_time_us;
    uint32_t     result;                /* WQE_PROFILE_RC_* */
    char         reason[128];
} WQE_PROFILE_EVENT;

#define WQE_PROFILE_EV_LOADED            0
#define WQE_PROFILE_EV_UNLOADED          1
#define WQE_PROFILE_EV_ACTIVATED         2
#define WQE_PROFILE_EV_DEACTIVATED       3
#define WQE_PROFILE_EV_AUTO_SWITCH       4
#define WQE_PROFILE_EV_MANUAL_SWITCH     5
#define WQE_PROFILE_EV_ACTIVATION_FAILED 6
#define WQE_PROFILE_EV_ROLLBACK          7
#define WQE_PROFILE_EV_MODIFIED          8
#define WQE_PROFILE_EV_SAVED             9
#define WQE_PROFILE_EV_EXPORTED         10
#define WQE_PROFILE_EV_IMPORTED         11
#define WQE_PROFILE_EV_VALIDATED        12

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 8 — Profile statistics
 * ═══════════════════════════════════════════════════════════════════════ */

typedef struct WQE_PROFILES_STATS_S {
    uint32_t     profiles_loaded;
    uint32_t     profiles_active;
    uint32_t     profiles_builtin;
    uint32_t     profiles_user;

    uint64_t     activations;
    uint64_t     activations_failed;
    uint64_t     auto_switches;
    uint64_t     manual_switches;
    uint64_t     rollbacks;
    uint64_t     cooldowns_hit;

    uint64_t     total_apply_time_us;
    uint64_t     max_apply_time_us;
    uint64_t     avg_apply_time_us;

    /* ─── Per-profile counters ─── */
    uint64_t     per_profile_activations[WQE_PROFILE_MAX];

    /* ─── Current ─── */
    char         active_profile[WQE_PROFILE_NAME_LEN];
    WQE_TIME_MS  active_since_ms;
    WQE_TIME_MS  last_switch_ms;
    uint32_t     switches_last_hour;
    uint32_t     switches_last_day;
} WQE_PROFILES_STATS;

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 9 — Lifecycle
 * ═══════════════════════════════════════════════════════════════════════ */

WQE_STATUS  WqeProfilesInit(void);
VOID        WqeProfilesShutdown(void);

/*
 * Create a profile manager.
 */
WQE_PROFILES *WqeProfilesCreate(const WQE_PROFILES_CFG *cfg);

VOID        WqeProfilesDestroy(WQE_PROFILES *pm);

/*
 * Get global manager.
 */
WQE_PROFILES *WqeProfilesGlobal(void);

/*
 * Configure manager.
 */
WQE_STATUS  WqeProfilesConfigure(WQE_PROFILES *pm,
                                   const WQE_PROFILES_CFG *cfg);
WQE_STATUS  WqeProfilesGetCfg(const WQE_PROFILES *pm,
                                WQE_PROFILES_CFG *out);

/*
 * Reset manager (unload all user profiles, keep builtin).
 */
WQE_STATUS  WqeProfilesReset(WQE_PROFILES *pm);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 10 — Loading profiles
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * Load a profile from a file.
 *   format : WQE_FMT_* (0 = auto-detect from extension)
 *
 * If a profile with the same name exists:
 *   - overwrite=1 : replace it
 *   - overwrite=0 : return WQE_PROFILE_RC_ALREADY_ACTIVE
 */
WQE_STATUS  WqeProfilesLoad(WQE_PROFILES *pm, const char *path,
                              int format, int overwrite);

/*
 * Load all profiles from a directory.
 * Recognized extensions: .ini .json .toml .yaml
 * Returns number of profiles loaded.
 */
uint32_t    WqeProfilesLoadDir(WQE_PROFILES *pm, const char *dir);

/*
 * Register a profile from memory.
 */
WQE_STATUS  WqeProfilesRegister(WQE_PROFILES *pm,
                                  const WQE_PROFILE *profile,
                                  int overwrite);

/*
 * Unload a profile (must not be active).
 */
WQE_STATUS  WqeProfilesUnload(WQE_PROFILES *pm, const char *name);

/*
 * Register builtin profiles (called automatically by Init).
 */
WQE_STATUS  WqeProfilesRegisterBuiltins(WQE_PROFILES *pm);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 11 — Activation
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * Activate a profile (atomic swap).
 *
 *   pm         : manager
 *   name       : profile name
 *   trigger    : WQE_TRIGGER_* (for event log)
 *   force      : 1 = bypass cooldown
 *
 * Behavior:
 *   - Resolve inheritance (merge parent → child)
 *   - Validate
 *   - Snapshot current state (for rollback)
 *   - Apply rules + config to policy engine
 *   - Update active profile
 *   - Emit event
 *
 * Returns WQE_PROFILE_RC_*.
 */
int         WqeProfilesActivate(WQE_PROFILES *pm, const char *name,
                                  uint32_t trigger, int force);

/*
 * Deactivate current profile (revert to default).
 */
int         WqeProfilesDeactivate(WQE_PROFILES *pm);

/*
 * Reload the active profile (re-apply).
 */
int         WqeProfilesReloadActive(WQE_PROFILES *pm);

/*
 * Get the currently active profile.
 */
const WQE_PROFILE *WqeProfilesActive(WQE_PROFILES *pm);

/*
 * Get name of active profile.
 */
const char *WqeProfilesActiveName(WQE_PROFILES *pm);

/*
 * Get previous profile (for undo).
 */
const WQE_PROFILE *WqeProfilesPrevious(WQE_PROFILES *pm);

/*
 * Revert to previous profile.
 */
int         WqeProfilesRevert(WQE_PROFILES *pm);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 12 — Auto-switch
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * Enable/disable auto-switch.
 */
WQE_STATUS  WqeProfilesSetAutoSwitch(WQE_PROFILES *pm, int enable);

/*
 * Tick for auto-switch decisions.
 * Called periodically; evaluates triggers and switches if needed.
 */
int         WqeProfilesAutoTick(WQE_PROFILES *pm, WQE_TIME_MS now_ms);

/*
 * Notify manager of classification results (for auto-switch).
 *   cls           : detected class
 *   confidence    : 0..1
 *   flow_count    : number of flows of that class
 */
VOID        WqeProfilesOnClassified(WQE_PROFILES *pm, WQE_CLASS cls,
                                      double confidence,
                                      uint32_t flow_count,
                                      WQE_TIME_MS now_ms);

/*
 * Notify manager of congestion event.
 */
VOID        WqeProfilesOnCongestion(WQE_PROFILES *pm, uint32_t line_id,
                                      uint32_t severity,
                                      WQE_TIME_MS now_ms);

/*
 * Notify manager of line change.
 */
VOID        WqeProfilesOnLineChange(WQE_PROFILES *pm, uint32_t line_id,
                                      uint8_t new_status,
                                      WQE_TIME_MS now_ms);

/*
 * Suggest the best profile for current conditions.
 * Returns profile name in out (may be same as current).
 */
WQE_STATUS  WqeProfilesSuggest(WQE_PROFILES *pm, char *out,
                                 uint32_t out_sz);

/*
 * Register a custom auto-switch trigger.
 */
WQE_STATUS  WqeProfilesAddTrigger(WQE_PROFILES *pm,
                                    const char *profile_name,
                                    uint32_t trigger_mask,
                                    uint32_t score);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 13 — Query API
 * ═══════════════════════════════════════════════════════════════════════ */

uint32_t    WqeProfilesCount(WQE_PROFILES *pm);

/*
 * List all profile names.
 */
uint32_t    WqeProfilesList(WQE_PROFILES *pm,
                              const char **names, uint32_t max);

/*
 * Get profile by name.
 */
const WQE_PROFILE *WqeProfilesGet(WQE_PROFILES *pm, const char *name);

/*
 * Get profile by index.
 */
const WQE_PROFILE *WqeProfilesGetByIndex(WQE_PROFILES *pm,
                                           uint32_t index);

/*
 * Search profiles by tag.
 */
uint32_t    WqeProfilesByTag(WQE_PROFILES *pm, const char *tag,
                               const char **names, uint32_t max);

/*
 * Check if profile exists.
 */
int         WqeProfilesExists(WQE_PROFILES *pm, const char *name);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 14 — Editing
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * Create a new empty profile.
 */
WQE_STATUS  WqeProfilesCreateEmpty(WQE_PROFILES *pm, const char *name,
                                     WQE_PROFILE **out);

/*
 * Clone an existing profile.
 */
WQE_STATUS  WqeProfilesClone(WQE_PROFILES *pm, const char *src,
                               const char *dst, int overwrite);

/*
 * Delete a profile.
 */
WQE_STATUS  WqeProfilesDelete(WQE_PROFILES *pm, const char *name);

/*
 * Rename a profile.
 */
WQE_STATUS  WqeProfilesRename(WQE_PROFILES *pm, const char *old_name,
                                const char *new_name);

/*
 * Update metadata.
 */
WQE_STATUS  WqeProfilesSetMeta(WQE_PROFILES *pm, const char *name,
                                 const WQE_PROFILE_META *meta);

/*
 * Add/remove rules in a profile.
 */
WQE_STATUS  WqeProfilesAddRule(WQE_PROFILES *pm, const char *name,
                                 const WQE_RULE *rule);
WQE_STATUS  WqeProfilesRemoveRule(WQE_PROFILES *pm, const char *name,
                                    uint32_t rule_id);

/*
 * Set parent (for inheritance).
 */
WQE_STATUS  WqeProfilesSetParent(WQE_PROFILES *pm, const char *name,
                                   const char *parent, uint32_t merge_mode);

/*
 * Begin edit (returns writable copy).
 * Caller must call WqeProfilesCommitEdit.
 */
WQE_PROFILE *WqeProfilesBeginEdit(WQE_PROFILES *pm, const char *name);
WQE_STATUS   WqeProfilesCommitEdit(WQE_PROFILES *pm, WQE_PROFILE *edited);
VOID         WqeProfilesCancelEdit(WQE_PROFILES *pm, WQE_PROFILE *edited);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 15 — Inheritance / merge
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * Resolve inheritance: walk up the parent chain and merge.
 * The result is written into `out`.
 */
WQE_STATUS  WqeProfilesResolve(WQE_PROFILES *pm, const char *name,
                                 WQE_PROFILE *out);

/*
 * Merge two profiles into one.
 *   mode : WQE_MERGE_*
 */
WQE_STATUS  WqeProfilesMerge(const WQE_PROFILE *parent,
                               const WQE_PROFILE *child,
                               uint32_t mode,
                               WQE_PROFILE *out);

/*
 * Compute diff between two profiles (for display).
 */
typedef struct WQE_PROFILE_DIFF_S {
    uint32_t  rules_added;
    uint32_t  rules_removed;
    uint32_t  rules_modified;
    uint32_t  cfg_fields_changed;
    char      summary[256];
} WQE_PROFILE_DIFF;

WQE_STATUS  WqeProfilesDiff(const WQE_PROFILE *a,
                              const WQE_PROFILE *b,
                              WQE_PROFILE_DIFF *out);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 16 — Save / Export
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * Save a profile to a file.
 *   format : WQE_FMT_* (0 = auto from extension)
 */
WQE_STATUS  WqeProfilesSave(WQE_PROFILES *pm, const char *name,
                              const char *path, int format);

/*
 * Export to a buffer (in-memory).
 */
WQE_STATUS  WqeProfilesExport(WQE_PROFILES *pm, const char *name,
                                char *buf, uint32_t buf_sz, int format);

/*
 * Import from a buffer.
 */
WQE_STATUS  WqeProfilesImport(WQE_PROFILES *pm, const char *buf,
                                uint32_t buf_len, int format,
                                int overwrite);

/*
 * Save the active profile's state.
 */
WQE_STATUS  WqeProfilesSaveActive(WQE_PROFILES *pm, const char *path,
                                    int format);

/*
 * Save manager state (active profile name + timestamps).
 */
WQE_STATUS  WqeProfilesSaveState(WQE_PROFILES *pm);
WQE_STATUS  WqeProfilesLoadState(WQE_PROFILES *pm);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 17 — Validation
 * ═══════════════════════════════════════════════════════════════════════ */

typedef struct WQE_PROFILE_DIAG_S {
    uint32_t  errors;
    uint32_t  warnings;
    uint32_t  rules_checked;
    uint32_t  rules_invalid;
    uint32_t  parent_cycle;               /* 1 if inheritance cycle */
    uint32_t  missing_parent;
    char      messages[32][160];
    uint32_t  msg_count;
} WQE_PROFILE_DIAG;

/*
 * Validate a profile.
 */
WQE_STATUS  WqeProfilesValidate(const WQE_PROFILE *profile,
                                  WQE_PROFILE_DIAG *out);

VOID        WqeProfilesDiagPrint(const WQE_PROFILE_DIAG *diag);

/*
 * Validate all loaded profiles.
 */
WQE_STATUS  WqeProfilesValidateAll(WQE_PROFILES *pm,
                                     WQE_PROFILE_DIAG *out);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 18 — Snapshot / rollback
 * ═══════════════════════════════════════════════════════════════════════ */

typedef struct WQE_PROFILES_SNAPSHOT_S WQE_PROFILES_SNAPSHOT;

/*
 * Take a snapshot of the currently active configuration.
 */
WQE_STATUS  WqeProfilesSnapshotTake(WQE_PROFILES *pm,
                                      WQE_PROFILES_SNAPSHOT **out);

/*
 * Restore a snapshot.
 */
WQE_STATUS  WqeProfilesSnapshotRestore(WQE_PROFILES *pm,
                                         const WQE_PROFILES_SNAPSHOT *snap);

VOID        WqeProfilesSnapshotFree(WQE_PROFILES_SNAPSHOT *snap);

/*
 * Enable auto-rollback on activation failure.
 */
WQE_STATUS  WqeProfilesSetRollback(WQE_PROFILES *pm, int enable);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 19 — Events / callbacks
 * ═══════════════════════════════════════════════════════════════════════ */

typedef void (*WQE_PROFILE_EVENT_FN)(const WQE_PROFILE_EVENT *ev,
                                        void *user);

VOID        WqeProfilesSetEventFn(WQE_PROFILES *pm,
                                    WQE_PROFILE_EVENT_FN fn, void *user);

/*
 * Get recent events.
 */
uint32_t    WqeProfilesGetEvents(WQE_PROFILES *pm,
                                   WQE_PROFILE_EVENT *out, uint32_t max);

VOID        WqeProfilesClearEvents(WQE_PROFILES *pm);

/*
 * Get events since a timestamp.
 */
uint32_t    WqeProfilesGetEventsSince(WQE_PROFILES *pm,
                                        WQE_TIME_MS since_ms,
                                        WQE_PROFILE_EVENT *out,
                                        uint32_t max);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 20 — Statistics
 * ═══════════════════════════════════════════════════════════════════════ */

VOID        WqeProfilesGetStats(WQE_PROFILES *pm,
                                  WQE_PROFILES_STATS *out);
VOID        WqeProfilesResetStats(WQE_PROFILES *pm);

/*
 * Global stats (all managers).
 */
typedef struct WQE_PROFILES_GLOBAL_STATS_S {
    uint32_t  managers_live;
    uint64_t  total_activations;
    uint64_t  total_auto_switches;
    uint64_t  total_manual_switches;
    uint32_t  total_profiles;
} WQE_PROFILES_GLOBAL_STATS;

VOID        WqeProfilesGetGlobalStats(WQE_PROFILES_GLOBAL_STATS *out);
VOID        WqeProfilesResetGlobalStats(VOID);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 21 — Builtin profile factories
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * Each builtin factory constructs a complete WQE_PROFILE.
 */

/* Balanced — default, moderate settings */
WQE_STATUS  WqeProfileBuiltinBalanced(WQE_PROFILE *out);

/* Gaming — lowest latency, fast lane, minimal delay */
WQE_STATUS  WqeProfileBuiltinGaming(WQE_PROFILE *out);

/* Streaming — bandwidth-friendly, bigger buffers, no aggressive drops */
WQE_STATUS  WqeProfileBuiltinStreaming(WQE_PROFILE *out);

/* Low-latency — aggressive latency optimization */
WQE_STATUS  WqeProfileBuiltinLowLatency(WQE_PROFILE *out);

/* VoIP — strict priority for voice */
WQE_STATUS  WqeProfileBuiltinVoip(WQE_PROFILE *out);

/* Bulk — downloads and updates on secondary line */
WQE_STATUS  WqeProfileBuiltinBulk(WQE_PROFILE *out);

/* Home — home network with one or two WANs */
WQE_STATUS  WqeProfileBuiltinHome(WQE_PROFILE *out);

/* Enterprise — many hosts, fairness-focused */
WQE_STATUS  WqeProfileBuiltinEnterprise(WQE_PROFILE *out);

/* Mobile — high loss, variable RTT */
WQE_STATUS  WqeProfileBuiltinMobile(WQE_PROFILE *out);

/* Failover — auto-switch on line down */
WQE_STATUS  WqeProfileBuiltinFailover(WQE_PROFILE *out);

/* Degraded — degraded network, minimize impact */
WQE_STATUS  WqeProfileBuiltinDegraded(WQE_PROFILE *out);

/* Night — off-hours, allow bulk traffic */
WQE_STATUS  WqeProfileBuiltinNight(WQE_PROFILE *out);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 22 — Preset suggestions
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * Based on detected traffic composition, suggest the best builtin profile.
 *   game_flows    : number of game flows
 *   stream_flows  : number of stream flows
 *   update_flows  : number of update flows
 *   voip_flows    : number of VOIP flows
 *   total_bps     : total bandwidth
 *   congested     : 1 if network is congested
 *
 * Returns suggested profile name (in out).
 */
WQE_STATUS  WqeProfilesSuggestBuiltin(uint32_t game_flows,
                                        uint32_t stream_flows,
                                        uint32_t update_flows,
                                        uint32_t voip_flows,
                                        uint64_t total_bps,
                                        int congested,
                                        char *out, uint32_t out_sz);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 23 — Debug
 * ═══════════════════════════════════════════════════════════════════════ */

VOID        WqeProfilesDumpState(WQE_PROFILES *pm, WQE_LOG_LEVEL level);
VOID        WqeProfilesDumpProfile(const WQE_PROFILE *p,
                                     WQE_LOG_LEVEL level);
VOID        WqeProfilesDumpEvent(const WQE_PROFILE_EVENT *ev,
                                   WQE_LOG_LEVEL level);

WQE_STATUS  WqeProfilesStatsToJson(WQE_PROFILES *pm,
                                     char *buf, uint32_t buf_sz);
WQE_STATUS  WqeProfilesProfileToJson(const WQE_PROFILE *p,
                                       char *buf, uint32_t buf_sz);
WQE_STATUS  WqeProfilesEventToJson(const WQE_PROFILE_EVENT *ev,
                                     char *buf, uint32_t buf_sz);

/*
 * Explain why the current profile was selected.
 */
WQE_STATUS  WqeProfilesExplain(WQE_PROFILES *pm, char *buf,
                                 uint32_t buf_sz);

/*
 * Simulate activation of a profile (no actual change).
 * Returns diagnostics.
 */
WQE_STATUS  WqeProfilesSimulateActivate(WQE_PROFILES *pm,
                                          const char *name,
                                          WQE_PROFILE_DIAG *out);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 24 — Diff / migration
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * Migrate an old profile to a new schema version.
 */
WQE_STATUS  WqeProfilesMigrate(WQE_PROFILE *profile,
                                 uint32_t from_version,
                                 uint32_t to_version);

/*
 * Merge user changes into the default profile.
 * (used during software upgrade)
 */
WQE_STATUS  WqeProfilesMergeWithDefault(WQE_PROFILE *user_profile,
                                          const WQE_PROFILE *new_default,
                                          WQE_PROFILE *out);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 25 — Inline helpers
 * ═══════════════════════════════════════════════════════════════════════ */

WQE_INLINE int wqe_profile_rc_ok(int rc) {
    return rc == WQE_PROFILE_RC_OK
        || rc == WQE_PROFILE_RC_ALREADY_ACTIVE;
}

WQE_INLINE int wqe_profile_rc_error(int rc) {
    return rc < 0;
}

WQE_INLINE int wqe_profile_is_active(const WQE_PROFILE *p) {
    return p && (p->flags & WQE_PROFILE_F_ACTIVE);
}

WQE_INLINE int wqe_profile_is_builtin(const WQE_PROFILE *p) {
    return p && (p->flags & WQE_PROFILE_F_BUILTIN);
}

WQE_INLINE int wqe_profile_is_readonly(const WQE_PROFILE *p) {
    return p && (p->flags & WQE_PROFILE_F_READONLY);
}

WQE_INLINE int wqe_profile_has_parent(const WQE_PROFILE *p) {
    return p && p->meta.parent[0] != 0;
}

WQE_INLINE int wqe_profile_auto_switchable(const WQE_PROFILE *p) {
    return p && (p->flags & WQE_PROFILE_F_AUTO_SWITCHABLE);
}

WQE_INLINE const char *wqe_profile_name(const WQE_PROFILE *p) {
    return p ? p->meta.name : "";
}

WQE_INLINE uint32_t wqe_profile_rule_count(const WQE_PROFILE *p) {
    return p ? p->rule_count : 0;
}

WQE_INLINE int wqe_profile_has_tag(const WQE_PROFILE *p, const char *tag) {
    if (!p || !tag) return 0;
    for (uint32_t i = 0; i < p->meta.tag_count; i++) {
        if (wqe_strieq(p->meta.tags[i], tag)) return 1;
    }
    return 0;
}

WQE_INLINE WQE_TIME_MS wqe_profile_age_ms(const WQE_PROFILE *p,
                                             WQE_TIME_MS now_ms) {
    if (!p || p->last_activated_ms == 0) return 0;
    if (now_ms < p->last_activated_ms) return 0;
    return now_ms - p->last_activated_ms;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 26 — Registry
 * ═══════════════════════════════════════════════════════════════════════ */

WQE_STATUS  WqeProfilesRegistryAdd(WQE_PROFILES *pm);
VOID        WqeProfilesRegistryRemove(WQE_PROFILES *pm);

typedef int (*WQE_PROFILES_ITER_FN)(WQE_PROFILES *pm, void *user);
uint32_t    WqeProfilesRegistryIterate(WQE_PROFILES_ITER_FN fn,
                                          void *user);
uint32_t    WqeProfilesRegistryCount(VOID);

/*
 * Tick all registered managers (for auto-switch).
 */
VOID        WqeProfilesTickAll(WQE_TIME_MS now_ms);

/* ═══════════════════════════════════════════════════════════════════════
 *  SECTION 27 — Integration with core
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * Apply a profile to the policy engine and other subsystems.
 * Called internally by WqeProfilesActivate.
 *
 * Exposed for testing and advanced use cases (e.g., programmatic
 * profile application without the manager).
 */
WQE_STATUS  WqeProfilesApplyToEngine(const WQE_PROFILE *profile);

/*
 * Capture current engine state into a profile.
 * Inverse of WqeProfilesApplyToEngine.
 */
WQE_STATUS  WqeProfilesCaptureFromEngine(WQE_PROFILE *out);

/*
 * Check if profile is compatible with current engine version.
 */
int         WqeProfilesCompatible(const WQE_PROFILE *p);

/*
 * Get the minimum engine version that a profile requires.
 */
uint32_t    WqeProfilesRequiredVersion(const WQE_PROFILE *p);

/* ═══════════════════════════════════════════════════════════════════════
 *  End of wqe_profiles.h
 * ═══════════════════════════════════════════════════════════════════════ */

#endif /* WQE_PROFILES_H */