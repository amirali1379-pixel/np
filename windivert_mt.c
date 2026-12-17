/*
 * windivert_mt.c — thin export layer.
 * Packet ownership: NONE.
 */

#ifndef UNICODE
#define UNICODE
#endif

#include <winsock2.h>
#include <windows.h>

#define WINDIVERTEXPORT extern
#include "windivert.h"
#include "windivert_mt.h"
#include "windivert_mt_internal.h"
#undef WINDIVERTEXPORT

extern HANDLE WinDivertMtOpenInternal(const char *filter,
                                       WINDIVERT_LAYER layer,
                                       INT16 priority,
                                       UINT64 flags);

BOOL WinDivertMtInit(VOID)   { return WinDivertMtInitInternal(); }
VOID WinDivertMtShutdown(VOID){ WinDivertMtShutdownInternal(); }
BOOL WinDivertMtReloadConfig(VOID) { return WinDivertMtReloadConfigInternal(); }
BOOL WinDivertMtIsEnabled(VOID)    { return WinDivertMtIsEnabledInternal(); }

HANDLE WinDivertMtOpen(const char *filter, WINDIVERT_LAYER layer,
                       INT16 priority, UINT64 flags)
{ return WinDivertMtOpenInternal(filter, layer, priority, flags); }

BOOL WinDivertMtRecv(HANDLE h, VOID *p, UINT pl, UINT *rl, WINDIVERT_ADDRESS *a)
{ return WinDivertMtRecvInternal(h, p, pl, rl, a); }

BOOL WinDivertMtSend(HANDLE h, const VOID *p, UINT pl, UINT *wl,
                     const WINDIVERT_ADDRESS *a)
{ return WinDivertMtSendInternal(h, p, pl, wl, a); }

BOOL WinDivertMtClose(HANDLE h) { return WinDivertMtCloseInternal(h); }

BOOL WinDivertMtGetStats(UINT32 i, WINDIVERT_MT_STATS *o)
{ return WinDivertMtGetStatsInternal(i, o); }

BOOL WinDivertMtGetAggregateStats(WINDIVERT_MT_AGGREGATE_STATS *o)
{ return WinDivertMtGetAggregateStatsInternal(o); }

BOOL WinDivertMtGetPoolInfo(UINT32 p, WINDIVERT_MT_POOL_INFO *o)
{ return WinDivertMtGetPoolInfoInternal(p, o); }

UINT32 WinDivertMtClassifyPacket(const VOID *p, UINT l)
{ return WinDivertMtClassifyPacketInternal(p, l); }

BOOL WinDivertMtSetProcessHook(WDMT_PROCESS_HOOK hook, void *user_data)
{
    return WinDivertMtSetProcessHookInternal(hook, user_data);
}