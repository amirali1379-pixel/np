#ifndef WINDIVERT_QOS_ENGINE_H
#define WINDIVERT_QOS_ENGINE_H

#ifndef UNICODE
#define UNICODE
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <winsock2.h>
#include <windows.h>
#include <stdint.h>
#include "windivert.h"

#include "qos_engine/wqe_core.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ★ این typedef رو نگه دار — چون bridge ازش استفاده می‌کنه */
typedef BOOL (*QOS_BRIDGE_SEND_CB)(HANDLE wd, const void *pkt,
                                     UINT len, UINT *wlen,
                                     WINDIVERT_ADDRESS *addr,
                                     void *user);

BOOL        WqeInit(const char *config_path);
VOID        WqeShutdown(VOID);

/* NOTE: WqeProcess and WqeGetRuleStats are declared (and defined) in
 * wqe_core.h / wqe_core.c with the canonical signatures. This bridge
 * header used to REDECLARE them with a different (legacy) signature,
 * which caused MSVC C4030 / C4028 / C4142 warnings because two
 * conflicting declarations of the same function existed in the same
 * translation unit (windivert_qos_engine.h includes wqe_core.h).
 *
 * The legacy 6-argument bridge wrapper for WqeProcess is now exposed
 * as WqeProcessBridge() so it doesn't clash with the canonical
 * 9-argument WqeProcess() from wqe_core.h.
 *
 * Same for the legacy LPVOID rule-stats getter — renamed to
 * WqeGetRuleStatsBridge() to avoid clashing with the canonical
 * WqeGetRuleStats() from wqe_core.h. */

WQE_RESULT  WqeProcessBridge(UINT8 *pkt, UINT *len,
                               WINDIVERT_ADDRESS *addr,
                               HANDLE wd_handle,
                               BOOL is_outbound,
                               UINT *out_copies);

BOOL        WqeSetSendCallback(QOS_BRIDGE_SEND_CB fn, void *user);

VOID        WqeGetStats(UINT64 *total, UINT64 *dropped,
                         UINT64 *duplicated, UINT64 *queued);
BOOL        WqeGetRuleStatsBridge(LPVOID out, UINT32 max);

typedef struct QOS_BRIDGE_STATS_S {
    UINT64   uptime_ms;
    UINT64   pkts_seen;
    UINT64   pkts_forwarded;
    UINT64   pkts_dropped;
    UINT64   pkts_queued;
    UINT64   pkts_redirected;
    UINT64   pkts_modified;
    UINT64   send_errors;
    BOOL     running;
    UINT32   rule_count;
} QOS_BRIDGE_STATS;

BOOL        WqeGetBridgeStats(QOS_BRIDGE_STATS *out);
VOID        WqeDumpBridgeState(VOID);
const char *WqeGetBridgeVersion(VOID);

#ifdef __cplusplus
}
#endif

#endif /* WINDIVERT_QOS_ENGINE_H */