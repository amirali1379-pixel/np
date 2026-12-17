/*
 * windivert_dispatch.h
 *
 * Central Dispatcher — نقطه‌ی اجتماع همه‌ی موتورها.
 *
 * هر بسته‌ای که میخواد از DLL بره بیرون، از اینجا رد میشه.
 * اینجا تصمیم‌گیری می‌کنه:
 *   - کدوم موتور این بسته رو گرفته
 *   - آیا تکراریه؟
 *   - آیا rate limit داره؟
 *   - آیا loop داره؟
 */

#ifndef WINDIVERT_DISPATCH_H
#define WINDIVERT_DISPATCH_H

#include <winsock2.h>
#include <windows.h>

#include "windivert_engine.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================ */
/* Lifecycle                                                    */
/* ============================================================ */

VOID WdDispatchInit(VOID);
VOID WdDispatchShutdown(VOID);

/* ============================================================ */
/* Main API — نقطه‌ی اجتماع                                    */
/* ============================================================ */

/*
 * قبل از هر WinDivertSend صدا زده میشه.
 *
 * return: TRUE = اجازه بده، FALSE = drop کن
 */
BOOL WdShouldAllow(const UINT8 *pkt, UINT len, BOOL is_outbound);

/*
 * چک تکراری بودن (بدون record).
 * TRUE = تکراریه
 */
BOOL WdDispatchIsDuplicate(const UINT8 *pkt, UINT len, BOOL is_outbound);

/*
 * چک loop بودن.
 * TRUE = حلقه‌ست
 */
BOOL WdDispatchIsLoop(const UINT8 *pkt, UINT len, BOOL is_outbound);

/*
 * ثبت PacketInfo + NoteSent.
 */
VOID WdDispatchRecord(const UINT8 *pkt, UINT len,
                       BOOL is_outbound, WE_ENGINE owner);

/* ============================================================ */
/* Stats                                                        */
/* ============================================================ */

typedef struct {
    UINT64 Total;
    UINT64 Allowed;
    UINT64 DroppedDup;
    UINT64 DroppedRate;
    UINT64 DroppedLoop;
} WD_DISPATCH_STATS;

VOID WdGetDispatchStats(WD_DISPATCH_STATS *out);

#ifdef __cplusplus
}
#endif
#endif /* WINDIVERT_DISPATCH_H */