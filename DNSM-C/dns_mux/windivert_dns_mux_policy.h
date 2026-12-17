/*
 * windivert_dns_mux_policy.h
 *
 * DnsMux Policy — Rules, precedence, whitelist/blacklist, split-horizon.
 *
 * ترتیب اولویت (CAP 66):
 *   1. Domain DNS (specific)
 *   2. Port DNS (specific)
 *   3. Game Port Range → auto best
 *   4. Default → calibration best
 */

#ifndef __WINDIVERT_DNS_MUX_POLICY_H
#define __WINDIVERT_DNS_MUX_POLICY_H

#include <windows.h>
#include "config/dns_mux/windivert_dns_mux_core.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ═══════════════════════════════════════════════════════════
 *  POLICY RESULT
 * ═══════════════════════════════════════════════════════════ */
typedef enum _DNSMUX_POLICY_SOURCE {
    POLICY_SRC_NONE          = 0,
    POLICY_SRC_DOMAIN_DNS    = 1,
    POLICY_SRC_PORT_DNS      = 2,
    POLICY_SRC_GAME_RANGE    = 3,
    POLICY_SRC_WHITELIST     = 4,
    POLICY_SRC_DEFAULT       = 5,
    POLICY_SRC_AUTO_BEST     = 6
} DNSMUX_POLICY_SOURCE;

typedef struct _DNSMUX_POLICY_RESULT {
    UINT32               DnsIdx;         /* 0xFFFFFFFF = نامعتبر */
    DNSMUX_POLICY_SOURCE Source;
    DNSMUX_ROUTE_ACTION  Action;         /* DIRECT / TUNNEL / BLOCK */
    BOOL                 IsGame;
    const char          *GameName;
    const char          *Reason;         /* توضیح */
} DNSMUX_POLICY_RESULT;

/* ═══════════════════════════════════════════════════════════
 *  LIFECYCLE
 * ═══════════════════════════════════════════════════════════ */
BOOL DnsMuxPolicyInit(const DNSMUX_CONFIG *cfg);
VOID DnsMuxPolicyShutdown(VOID);

/* ═══════════════════════════════════════════════════════════
 *  MAIN EVALUATION
 * ═══════════════════════════════════════════════════════════ */

/* ─── تصمیم‌گیری برای یه درخواست ───
 * domain: نام دامنه (اگه null باشه، فقط port بررسی میشه)
 * port: پورت مقصد
 * return: DNS انتخابی + action + reason
 */
BOOL DnsMuxPolicyEvaluate(const char *domain, UINT16 port,
                           DNSMUX_POLICY_RESULT *out);

/* ═══════════════════════════════════════════════════════════
 *  QUICK CHECKS
 * ═══════════════════════════════════════════════════════════ */

/* ─── چک whitelist ─── */
BOOL DnsMuxPolicyIsWhitelisted(const char *domain);

/* ─── چک blacklist ─── */
BOOL DnsMuxPolicyIsBlacklisted(const char *domain);

/* ─── چک گیم دامنه ─── */
BOOL DnsMuxPolicyIsGameDomain(const char *domain);

/* ─── چک گیم پورت ─── */
BOOL DnsMuxPolicyIsGamePort(UINT16 port, const char **name_out);

/* ─── چک port whitelist ─── */
BOOL DnsMuxPolicyIsPortWhitelisted(UINT16 port);

/* ─── چک IP whitelist ─── */
BOOL DnsMuxPolicyIsIpWhitelisted(UINT32 ip_be);

/* ═══════════════════════════════════════════════════════════
 *  DNS SELECTION (اولویت‌بندی)
 * ═══════════════════════════════════════════════════════════ */

/* ─── DNS خاص برای دامنه ─── */
UINT32 DnsMuxPolicyPickDnsForDomain(const char *domain);

/* ─── DNS خاص برای پورت ─── */
UINT32 DnsMuxPolicyPickDnsForPort(UINT16 port);

/* ─── بهترین DNS از calibration ─── */
UINT32 DnsMuxPolicyPickBestDns(VOID);

/* ═══════════════════════════════════════════════════════════
 *  SPLIT-HORIZON (CAP 67)
 * ═══════════════════════════════════════════════════════════ */

/* ─── فعال/غیرفعال split-horizon ─── */
VOID DnsMuxPolicySetSplitView(UINT32 view_id);
UINT32 DnsMuxPolicyGetSplitView(VOID);

/* ═══════════════════════════════════════════════════════════
 *  HOT RELOAD (CAP 65)
 * ═══════════════════════════════════════════════════════════ */

/* ─── بارگذاری مجدد config ─── */
BOOL DnsMuxPolicyReload(const DNSMUX_CONFIG *cfg);

/* ═══════════════════════════════════════════════════════════
 *  STATS / DEBUG
 * ═══════════════════════════════════════════════════════════ */
VOID DnsMuxPolicyGetStats(UINT64 *decisions, UINT64 *tunnels,
                           UINT64 *directs, UINT64 *blocks);
VOID DnsMuxPolicyLogStats(VOID);

/* ═══════════════════════════════════════════════════════════
 *  PORT LOCK (learning)
 * ═══════════════════════════════════════════════════════════ */
VOID DnsMuxPolicyPortLockStore(UINT16 port, UINT32 dns_idx);
BOOL DnsMuxPolicyPortLockLookup(UINT16 port, UINT32 *dns_idx_out);

#ifdef __cplusplus
}
#endif
#endif /* __WINDIVERT_DNS_MUX_POLICY_H */