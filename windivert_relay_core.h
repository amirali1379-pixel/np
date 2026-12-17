/*
 * windivert_relay_core.h
 *
 * Spoof NAT Relay — هسته اصلی.
 * Packet ownership: NONE.
 *
 * ★ CAKE fields removed — CAKE lives in the NP layer
 *   (windivert_np_cake.c, np_config.ini).
 */

#ifndef __WINDIVERT_RELAY_CORE_H
#define __WINDIVERT_RELAY_CORE_H

#ifndef WINDIVERT_KERNEL

#include <windows.h>
#include "windivert.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    /* ─── آداپتورها (از config) ─── */
    UINT32  InIfIndex;       /* NIC داخلی (LAN) */
    UINT32  OutIfIndex;      /* NIC خارجی (WAN) */

    /* ─── آدرس‌ها (network order) ─── */
    UINT32  FakeIP;
    UINT32  RealIP;

    /* ─── جدول ─── */
    UINT32  MaxEntries;
    UINT32  TimeoutMs;

    /* ─── اولویت و CPU ─── */
    INT16   Priority;
    UINT32  CpuOut;
    UINT32  CpuIn;

    /* ─── پروتکل‌ها ─── */
    UINT32  EnableTCP;
    UINT32  EnableUDP;
    UINT32  EnableICMP;
    UINT32  EnableIPv6;

    /* ─── Decorator ─── */
    UINT32  DecoratorEnabled;
    UINT8   DecoratorModemMac[6];
    UINT16  DecoratorPad;
    UINT32  DecoratorTtl;
    UINT32  DecoratorDscp;
    UINT32  DecoratorDf;
    UINT32  DecoratorIpIdRandom;

    /* ─── DNS Cache ─── */
    UINT32  DnsCacheEnabled;
    UINT32  DnsCacheMaxEntries;
    UINT32  DnsCacheDefaultTtlSecs;
    UINT32  DnsCacheDelayMs;

    UINT32  LogLevel;   /* 0=off, 1=error, 2=info, 3=verbose, 4=trace */

} WINDIVERT_RELAY_CONFIG;


typedef struct {
    UINT64  OutRewritten;
    UINT64  InRewritten;
    UINT64  OutDropped;
    UINT64  InDropped;
    UINT64  TableSize;
    UINT64  BytesOut;
    UINT64  BytesIn;
    UINT64  CsumErrors;
    UINT64  OutMinUs;
    UINT64  OutMaxUs;
    UINT64  InMinUs;
    UINT64  InMaxUs;
    UINT64  DecoratedOut;
    UINT64  DecoratedIn;
} WINDIVERT_RELAY_STATS;

BOOL WinDivertRelayStart(const WINDIVERT_RELAY_CONFIG *cfg);
VOID WinDivertRelayStop(VOID);
BOOL WinDivertRelayGetStats(WINDIVERT_RELAY_STATS *out);
BOOL WinDivertRelayGetQueueParamStats(UINT32 *set_ok_mask,
                                       UINT32 *readback_ok_mask,
                                       UINT64 *actual_values,
                                       UINT32 value_count);
BOOL WinDivertRelayIsRunning(VOID);
/* Observer-only capture hook used by MT before its lane queues.
 * TRUE means the packet was accepted as a known GameBubble flow. */
BOOL WinDivertRelayObserveGameBubbleCapturePreNat(
    const UINT8 *pkt, UINT len, const WINDIVERT_ADDRESS *addr);

#ifdef __cplusplus
}
#endif

#endif
#endif