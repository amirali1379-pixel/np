/* ── Log levels ── */
#define CC_LOG_OFF     0   /* هیچ لاگ زندهای، فقط SUMMARY */
#define CC_LOG_ERROR   1   /* فقط CONFLICT و SEND FAIL */
#define CC_LOG_DROP    2   /* + همه DROP ها */
#define CC_LOG_INFO    3   /* + رویدادهای مهم (پیشفرض) */
#define CC_LOG_TRACE   4   /* همهچیز (floody) */

VOID WdxControlSetLevel(LONG level);
LONG WdxControlGetLevel(VOID);

#ifndef __WINDIVERT_CONTROL_CENTER_H
#define __WINDIVERT_CONTROL_CENTER_H

#include <windows.h>
#include "windivert.h"

#ifdef __cplusplus
extern "C" {
#endif

VOID WdxControlInit(VOID);
VOID WdxControlShutdown(VOID);
VOID WdxControlLog(const char *fmt, ...);
VOID WdxControlSetLevel(LONG level);
LONG WdxControlGetLevel(VOID);

VOID WdxControlRecv(HANDLE handle, UINT len, DWORD source,
                    const WINDIVERT_ADDRESS *addr, const UINT8 *pkt);
VOID WdxControlDecision(HANDLE handle, UINT decision, const char *reason);
VOID WdxControlSend(HANDLE handle, UINT len, BOOL ok,
                    const WINDIVERT_ADDRESS *addr, const char *why);
VOID WdxControlHook(UINT result, const UINT8 *pkt, UINT len);
VOID WdxControlWg(UINT32 dst, UINT16 dport, BOOL should, const char *why);
VOID WdxControlRelay(const char *side, const char *action, UINT len);
VOID WdxControlRelayWg(const char *side, UINT32 dst, UINT16 dport);
VOID WdxControlMt(const char *what, UINT len, UINT32 extra);
VOID WdxControlConflict(const char *what, const char *detail);

VOID WdxControlCakeStats(UINT64 enq, UINT64 deq, UINT64 drop,
                          UINT64 paced, UINT32 qdepth, UINT64 bw_bps);
VOID WdxControlCakeDrop(const char *reason, UINT32 qdepth);

#ifdef __cplusplus
}
#endif
#endif