/*
 * windivert_mt_engine.c
 *
 * WinDivert+ MT engine helpers.
 *
 * Packet ownership: NONE.
 *
 * Note: the actual dispatch loop lives in wdmt_reader_thread() inside
 * windivert_mt_runtime.c. This file only exposes a read-only decision
 * helper and a manual dispatch helper.
 */

#ifndef UNICODE
#define UNICODE
#endif

#include <winsock2.h>
#include <windows.h>

#include "windivert_mt.h"
#include "windivert_mt_internal.h"
#include "windivert_parser.h"

/*
 * Engine decide: returns the priority for a packet without sending it.
 */
UINT32 WinDivertMtEngineDecide(
    const VOID *packet,
    UINT packet_len)
{
    return WinDivertMtClassifyPacket(packet, packet_len);
}

/*
 * Engine dispatch: manual feed hook.
 *
 * Real packet scheduling happens in the reader thread that pulls from
 * the WinDivert handle. This function is only a boolean probe so that
 * external callers can verify that MT is running. It does NOT push
 * packets into tables.
 */
BOOL WinDivertMtEngineDispatch(
    const VOID *packet,
    UINT packet_len,
    const WINDIVERT_ADDRESS *addr)
{
    (void)packet;
    (void)packet_len;
    (void)addr;
    return WinDivertMtIsEnabled();
}