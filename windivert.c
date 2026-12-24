/*
 * windivert.c
 * (C) 2019, all rights reserved,
 *
 * This file is part of WinDivert.
 *
 * WinDivert is free software: you can redistribute it and/or modify it under
 * the terms of the GNU Lesser General Public License as published by the Free
 * Software Foundation, either version 3 of the License, or (at your option)
 * any later version.
 *
 * This program is distributed in the hope that it will be useful, but
 * WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY
 * or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU Lesser General Public
 * License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public License
 * along with this program.  If not, see <http://www.gnu.org/licenses/>.
 *
 * WinDivert is free software; you can redistribute it and/or modify it under
 * the terms of the GNU General Public License as published by the Free
 * Software Foundation; either version 2 of the License, or (at your option)
 * any later version.
 *
 * This program is distributed in the hope that it will be useful, but
 * WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY
 * or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU General Public License
 * for more details.
 *
 * You should have received a copy of the GNU General Public License along
 * with this program; if not, write to the Free Software Foundation, Inc., 51
 * Franklin Street, Fifth Floor, Boston, MA 02110-1301, USA.
 */

#ifndef UNICODE
#define UNICODE
#endif

#include <winsock2.h>
#include <windows.h>
#include <winioctl.h>

#include <stdio.h>
#include <stdlib.h>

#ifndef WINDIVERTEXPORT
#define WINDIVERTEXPORT extern
#endif
#include "windivert.h"
#include "windivert_device.h"
#undef WINDIVERT_KERNEL

/* Use the shared NP action enum before headers that consume its type. */
#include "np/windivert_np.h"

#define L2MB_DIR_DEFS
#define WINDIVERT_L2_PACKET_META_TYPEDEF

#include "windivert_xdp_glue.h"
#include "windivert_ebpf.h"
#include "windivert_l2.h"
#include "windivert_config.h"
#include "relay/windivert_relay_core.h"
#include "mirror_buffer.h"
#include "config/windivert_dispatch.h"
#include "config/windivert_control_center.h"

/* eBPF decision codes (normally from windivert_ebpf.h) */
#define WDE_DECISION_PASS      0u
#define WDE_DECISION_DROP      1u
#define WDE_DECISION_MODIFY    2u
#define WDE_DECISION_REDIRECT  3u
#define WDE_DECISION_INJECT    4u

#ifndef L2MB_DIR_DEFS
#define L2MB_DIR_LAN_TO_TUN   0
#define L2MB_DIR_TUN_TO_LAN   1
#define L2MB_DIR_DEFS
#endif

#ifndef WINDIVERT_L2_PACKET_META_TYPEDEF
typedef struct { UINT32 Direction; UINT64 Timestamp; UINT32 IfIndex; } WINDIVERT_L2_PACKET_META;
#define WINDIVERT_L2_PACKET_META_TYPEDEF
#endif

/* ★ XDP/eBPF disabled on Windows — no extern declarations.
 *   The functions still exist (compiled from windivert_ebpf.c)
 *   but are never called from the packet path.
 */

#define WINDIVERT_DRIVER_NAME           L"WinDivert"
#define WINDIVERT_DRIVER32_SYS          L"\\" WINDIVERT_DRIVER_NAME L"32.sys"
#define WINDIVERT_DRIVER64_SYS          L"\\" WINDIVERT_DRIVER_NAME L"64.sys"
#define WINDIVERT_VERSION_MAJOR_MIN     2

#ifndef ERROR_DRIVER_FAILED_PRIOR_UNLOAD
#define ERROR_DRIVER_FAILED_PRIOR_UNLOAD    ((DWORD)654)
#endif

static BOOLEAN WinDivertIsDigit(char c);
static BOOLEAN WinDivertIsXDigit(char c);
static BOOLEAN WinDivertIsSpace(char c);
static BOOLEAN WinDivertIsAlNum(char c);
static char WinDivertToLower(char c);
static BOOLEAN WinDivertStrLen(const wchar_t *s, size_t maxlen,
    size_t *lenptr);
static BOOLEAN WinDivertStrCpy(wchar_t *dst, size_t dstlen,
    const wchar_t *src);
static int WinDivertStrCmp(const char *s, const char *t);
static BOOLEAN WinDivertAToI(const char *str, char **endptr, UINT32 *intptr,
    UINT size);
static BOOLEAN WinDivertAToX(const char *str, char **endptr, UINT32 *intptr,
    UINT size, BOOL prefix);
static UINT32 WinDivertDivTen128(UINT32 *a);

/*
 * Misc.
 */
#ifndef UINT8_MAX
#define UINT8_MAX       0xFF
#endif
#ifndef UINT16_MAX
#define UINT16_MAX      0xFFFF
#endif
#ifndef UINT32_MAX
#define UINT32_MAX      0xFFFFFFFF
#endif

#define IPPROTO_MH      135

#ifdef _MSC_VER

#pragma intrinsic(memcpy)
#pragma function(memcpy)

void *memcpy(void *dst, const void *src, size_t n)
{
    size_t i;
    for (i = 0; i < n; i++)
        ((UINT8 *)dst)[i] = ((const UINT8 *)src)[i];
    return dst;
}

#pragma intrinsic(memset)
#pragma function(memset)
void *memset(void *dst, int c, size_t n)
{
    size_t i;
    for (i = 0; i < n; i++)
        ((UINT8 *)dst)[i] = (UINT8)c;
    return dst;
}

#define WINDIVERT_INLINE    __forceinline

#else       /* _MSC_VER */

#define WINDIVERT_INLINE    __attribute__((__always_inline__)) inline

#endif      /* _MSC_VER */

/*
 * Filter interpreter config.
 */
static BOOL WinDivertGetData(const VOID *packet, UINT packet_len, INT min,
    INT max, INT idx, PVOID data, UINT size);
#define WINDIVERT_GET_DATA(packet, packet_len, min, max, index, data, size) \
    WinDivertGetData((packet), (packet_len), (min), (max), (index), (data), \
        (size))

/*
 * Prototypes.
 */
static BOOLEAN WinDivertUse32Bit(void);
static BOOLEAN WinDivertGetDriverFileName(LPWSTR sys_str);
static BOOLEAN WinDivertDriverInstall(VOID);

/*
 * Include the helper API implementation.
 */
#include "windivert_shared.c"
#include "windivert_helper.c"

/*
 * Thread local.
 */
static DWORD windivert_tls_idx;

/*
 * Current DLL hmodule.
 */
static HMODULE module = NULL;

/* ★ NP stats */
static volatile LONG64 g_np_dropped = 0;

static volatile LONG g_policy_bypass = 0;

__declspec(dllexport) VOID WinDivertSetPolicyBypass(BOOL on)
{
    InterlockedExchange(&g_policy_bypass, on ? 1 : 0);
    OutputDebugStringA(on ? "[WD] policy bypass ON\n"
                          : "[WD] policy bypass OFF\n");
}


/* ============================================================ */
/* ★ Npcap Mirror Feeder — stub (mirror از kernel میاد)          */
/*                                                              */
/* این دو تابع رو relay core صدا می‌زنه ولی چون mirror در         */
/* WinDivertRecv خودش push میشه، Npcap باز نمی‌شه.             */
/* ============================================================ */

__declspec(dllexport) BOOL WinDivertStartNpcapMirror(UINT32 ifIndex)
{
    (void)ifIndex;
    OutputDebugStringA(
        "[Npcap-Mirror] disabled — mirror driven by WinDivert kernel recv\n");
    return FALSE;
}

__declspec(dllexport) VOID WinDivertStopNpcapMirror(VOID)
{
    OutputDebugStringA("[Npcap-Mirror] stop (no-op)\n");
}

typedef struct {
    HANDLE Handle;
    LONG NpAcquired;
    LONG InUse;
} WDX_HANDLE_STATE;

#define WDX_HANDLE_STATE_MAX 64
static WDX_HANDLE_STATE g_handle_state[WDX_HANDLE_STATE_MAX];
static SRWLOCK g_handle_state_lock = SRWLOCK_INIT;

static WDX_HANDLE_STATE *WdxHandleStateFind(HANDLE h)
{
    UINT i;
    for (i = 0; i < WDX_HANDLE_STATE_MAX; ++i)
        if (g_handle_state[i].InUse && g_handle_state[i].Handle == h)
            return &g_handle_state[i];
    return NULL;
}

static BOOL WdxHandleStateAlloc(HANDLE h)
{
    UINT i;
    BOOL ok = FALSE;
    AcquireSRWLockExclusive(&g_handle_state_lock);
    for (i = 0; i < WDX_HANDLE_STATE_MAX; ++i) {
        if (g_handle_state[i].InUse && g_handle_state[i].Handle == h) {
            ReleaseSRWLockExclusive(&g_handle_state_lock);
            return TRUE;
        }
    }
    for (i = 0; i < WDX_HANDLE_STATE_MAX; ++i) {
        if (!g_handle_state[i].InUse) {
            ZeroMemory(&g_handle_state[i], sizeof(g_handle_state[i]));
            g_handle_state[i].Handle = h;
            g_handle_state[i].InUse = 1;
            ok = TRUE;
            break;
        }
    }
    ReleaseSRWLockExclusive(&g_handle_state_lock);
    return ok;
}

static VOID WdxHandleStateMarkNp(HANDLE h)
{
    WDX_HANDLE_STATE *s;
    AcquireSRWLockExclusive(&g_handle_state_lock);
    s = WdxHandleStateFind(h);
    if (s) s->NpAcquired = 1;
    ReleaseSRWLockExclusive(&g_handle_state_lock);
}

static BOOL WdxHandleStateTakeNp(HANDLE h)
{
    WDX_HANDLE_STATE *s;
    BOOL release = FALSE;
    AcquireSRWLockExclusive(&g_handle_state_lock);
    s = WdxHandleStateFind(h);
    if (s && s->NpAcquired) {
        s->NpAcquired = 0;
        release = TRUE;
    }
    ReleaseSRWLockExclusive(&g_handle_state_lock);
    return release;
}

static VOID WdxHandleStateForget(HANDLE h)
{
    WDX_HANDLE_STATE *s;
    AcquireSRWLockExclusive(&g_handle_state_lock);
    s = WdxHandleStateFind(h);
    if (s) ZeroMemory(s, sizeof(*s));
    ReleaseSRWLockExclusive(&g_handle_state_lock);
}

/* Last receive diagnostics, per WinDivert handle.  This is diagnostic-only
 * and does not participate in packet ownership or forwarding decisions. */
typedef struct {
    UINT64 Handle;
    UINT64 Sequence;
    UINT32 PacketLen;
    UINT32 LastDecision;
    DWORD LastError;
    DWORD LastSource;
    UINT8 IpVersion;
    UINT8 Protocol;
    UINT16 SrcPort;
    UINT16 DstPort;
    UINT32 SrcIPv4;
    UINT32 DstIPv4;
    UINT8 Outbound;
    UINT8 Reserved[3];
} WDX_RECV_DIAG;

static WDX_RECV_DIAG g_recv_diag[8];
static UINT64 g_recv_diag_seq = 0;

static WDX_RECV_DIAG *WdxDiagSlot(HANDLE h)
{
    UINT i;
    UINT64 key = (UINT64)(ULONG_PTR)h;
    for (i = 0; i < 8; ++i)
        if (g_recv_diag[i].Handle == key)
            return &g_recv_diag[i];
    for (i = 0; i < 8; ++i)
        if (g_recv_diag[i].Handle == 0) {
            g_recv_diag[i].Handle = key;
            return &g_recv_diag[i];
        }
    return &g_recv_diag[0];
}

static void WdxDiagRecordPacket(HANDLE h, const VOID *pkt, UINT len,
                                const WINDIVERT_ADDRESS *addr, DWORD source)
{
    WDX_RECV_DIAG *d = WdxDiagSlot(h);
    d->Sequence = ++g_recv_diag_seq;
    d->PacketLen = len;
    d->LastDecision = 0;
    d->LastError = 0;
    d->LastSource = source;

    if (addr) d->Outbound = addr->Outbound ? 1 : 0;

    d->IpVersion = 0;
    d->Protocol = 0;
    d->SrcPort = d->DstPort = 0;
    d->SrcIPv4 = d->DstIPv4 = 0;

    if (pkt && len >= 20 && (((const UINT8*)pkt)[0] >> 4) == 4) {
        const UINT8 *p = (const UINT8*)pkt;
        UINT ihl = (UINT)(p[0] & 0x0F) * 4;
        d->IpVersion = 4;
        d->Protocol = p[9];
        d->SrcIPv4 = ((UINT32)p[12] << 24) | ((UINT32)p[13] << 16) |
                     ((UINT32)p[14] << 8) | p[15];
        d->DstIPv4 = ((UINT32)p[16] << 24) | ((UINT32)p[17] << 16) |
                     ((UINT32)p[18] << 8) | p[19];
        if ((d->Protocol == 6 || d->Protocol == 17) &&
            ihl >= 20 && len >= ihl + 4) {
            d->SrcPort = (UINT16)(((UINT16)p[ihl] << 8) | p[ihl + 1]);
            d->DstPort = (UINT16)(((UINT16)p[ihl + 2] << 8) | p[ihl + 3]);
        }
    }
}

static void WdxDiagRecordDecision(HANDLE h, UINT decision)
{
    WDX_RECV_DIAG *d = WdxDiagSlot(h);
    d->LastDecision = decision;
}

static void WdxDiagRecordError(HANDLE h, DWORD err)
{
    WDX_RECV_DIAG *d = WdxDiagSlot(h);
    d->LastError = err;
}


/* ============================================================ */
/* ★ Scratch buffer per-thread                                  */
/*                                                              */
/* این بافر برای اینه که هرگز روی حافظه‌ای که درایور کرنل        */
/* برگردونده in-place ننویسیم. همیشه روی این کپی کار می‌کنیم.   */
/* ============================================================ */

#define WDX_SCRATCH_SIZE  (65536 + 512)

static DWORD g_scratch_tls = TLS_OUT_OF_INDEXES;

typedef struct {
    UINT8  *buf;
    UINT    cap;
} WDX_SCRATCH;

static WDX_SCRATCH *WdxScratchGet(void)
{
    WDX_SCRATCH *s;
    if (g_scratch_tls == TLS_OUT_OF_INDEXES) return NULL;
    s = (WDX_SCRATCH *)TlsGetValue(g_scratch_tls);
    if (s == NULL) {
        s = (WDX_SCRATCH *)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY,
                                     sizeof(WDX_SCRATCH));
        if (!s) return NULL;
        s->buf = (UINT8 *)HeapAlloc(GetProcessHeap(), 0, WDX_SCRATCH_SIZE);
        if (!s->buf) { HeapFree(GetProcessHeap(), 0, s); return NULL; }
        s->cap = WDX_SCRATCH_SIZE;
        TlsSetValue(g_scratch_tls, s);
    }
    return s;
}

static void WdxScratchFree(void)
{
    if (g_scratch_tls == TLS_OUT_OF_INDEXES) return;
    WDX_SCRATCH *s = (WDX_SCRATCH *)TlsGetValue(g_scratch_tls);
    if (s) {
        if (s->buf) HeapFree(GetProcessHeap(), 0, s->buf);
        HeapFree(GetProcessHeap(), 0, s);
        TlsSetValue(g_scratch_tls, NULL);
    }
}

/* ============================================================ */
/* Npcap L2 fallback (IP-only view)                             */
/* ============================================================ */

#define WDX_NPCAP_MAX 32
typedef struct { HANDLE wd; HANDLE np; } WDX_NPCAP_ENTRY;

static WDX_NPCAP_ENTRY    g_npcap[WDX_NPCAP_MAX];
static CRITICAL_SECTION   g_npcap_lock;
static BOOL               g_npcap_init = FALSE;
static volatile LONG      g_npcap_enabled = 0;

VOID WdxNpcapEnable(BOOL on)
{
    InterlockedExchange(&g_npcap_enabled, on ? 1 : 0);
}

static void WdxNpcapEnsureInit(void)
{
    if (!g_npcap_init) {
        InitializeCriticalSection(&g_npcap_lock);
        g_npcap_init = TRUE;
    }
}

static HANDLE WdxNpcapFind(HANDLE wd)
{
    HANDLE np = NULL;
    int i;
    if (!g_npcap_init) return NULL;
    EnterCriticalSection(&g_npcap_lock);
    for (i = 0; i < WDX_NPCAP_MAX; i++) {
        if (g_npcap[i].wd == wd) { np = g_npcap[i].np; break; }
    }
    LeaveCriticalSection(&g_npcap_lock);
    return np;
}

static BOOL WdxNpcapAttach(HANDLE wd, UINT32 ifIdx)
{
    HANDLE np;
    int i;
    WdxNpcapEnsureInit();
    np = WinDivertL2CaptureOpen(ifIdx, 0);
    if (np == NULL || np == INVALID_HANDLE_VALUE) return FALSE;
    EnterCriticalSection(&g_npcap_lock);
    for (i = 0; i < WDX_NPCAP_MAX; i++) {
        if (g_npcap[i].wd == NULL) {
            g_npcap[i].wd = wd;
            g_npcap[i].np = np;
            LeaveCriticalSection(&g_npcap_lock);
            return TRUE;
        }
    }
    LeaveCriticalSection(&g_npcap_lock);
    WinDivertL2CaptureClose(np);
    return FALSE;
}

static VOID WdxNpcapDetach(HANDLE wd)
{
    int i;
    if (!g_npcap_init) return;
    EnterCriticalSection(&g_npcap_lock);
    for (i = 0; i < WDX_NPCAP_MAX; i++) {
        if (g_npcap[i].wd == wd) {
            if (g_npcap[i].np) WinDivertL2CaptureClose(g_npcap[i].np);
            g_npcap[i].wd = NULL;
            g_npcap[i].np = NULL;
            break;
        }
    }
    LeaveCriticalSection(&g_npcap_lock);
}

/* Strip Ethernet + VLAN; return offset to IP header, 0 if not IP. */
static UINT WdxEthernetPayloadOffset(const UINT8 *f, UINT len)
{
    UINT16 et;
    UINT off;
    if (len < 14) return 0;
    et = (UINT16)(((UINT16)f[12] << 8) | f[13]);
    off = 14;
    while ((et == 0x8100 || et == 0x88A8) && off + 4 <= len) {
        et = (UINT16)(((UINT16)f[off + 2] << 8) | f[off + 3]);
        off += 4;
    }
    if (et == 0x0800 || et == 0x86DD || et == 0x0806) return off;
    return 0;
}

/* Npcap fallback: non-blocking (timeout=0 در لایه پایین). */
static BOOL WdxNpcapTryRecv(HANDLE wd, PVOID p, UINT plen,
                             UINT *rlen, PWINDIVERT_ADDRESS addr)
{
    HANDLE np;
    UINT8  frame[65536];
    UINT   flen = 0;
    WINDIVERT_L2_PACKET_META meta;
    UINT   off, n;

    if (InterlockedCompareExchange(&g_npcap_enabled, 1, 1) == 0) return FALSE;

    np = WdxNpcapFind(wd);
    if (!np) return FALSE;

    ZeroMemory(&meta, sizeof(meta));
    if (!WinDivertL2CaptureRecv(np, frame, sizeof(frame), &flen, &meta))
        return FALSE;

    off = WdxEthernetPayloadOffset(frame, flen);
    if (off == 0 || off >= flen) return FALSE;

    n = flen - off;
    if (n > plen) n = plen;
    CopyMemory(p, frame + off, n);
    if (rlen) *rlen = n;

    if (addr) {
        /* ★ توجه: فقط fallback ها اجازه دارن addr رو پر کنن.
         * مسیر درایور کرنل addr رو خودش پر می‌کنه و ما دست نمی‌زنیم. */
        ZeroMemory(addr, sizeof(*addr));
        addr->Layer     = WINDIVERT_LAYER_NETWORK;
        addr->Event     = WINDIVERT_EVENT_NETWORK_PACKET;
        addr->Inbound   = (meta.Direction == 0) ? 1 : 0;
        addr->Outbound  = (meta.Direction == 1) ? 1 : 0;
        addr->Timestamp = (INT64)meta.Timestamp;
        if (meta.IfIndex) addr->Network.IfIdx = meta.IfIndex;
        if (n >= 1 && ((frame[off] >> 4) & 0x0F) == 6) addr->IPv6 = 1;
    }
    return TRUE;
}

/*
 * Dll Entry
 */
BOOL APIENTRY WinDivertDllEntry(HANDLE module0, DWORD reason, LPVOID reserved)
{
    HANDLE event;
    switch (reason)
    {
        case DLL_PROCESS_ATTACH:
            module = module0;
            if ((windivert_tls_idx = TlsAlloc()) == TLS_OUT_OF_INDEXES)
            {
                return FALSE;
            }
            /* ★ scratch TLS */
            g_scratch_tls = TlsAlloc();
            if (g_scratch_tls == TLS_OUT_OF_INDEXES)
            {
                TlsFree(windivert_tls_idx);
                return FALSE;
            }

            WdxControlInit();
            /* Register <dll_folder>\Npcap\ as a DLL search directory. */
            {
                WCHAR dll_path[MAX_PATH];
                WCHAR npcap_path[MAX_PATH];
                DWORD n = GetModuleFileNameW((HMODULE)module0, dll_path, MAX_PATH);
                if (n > 0 && n < MAX_PATH)
                {
                    WCHAR *p = wcsrchr(dll_path, L'\\');
                    if (p)
                    {
                        *p = L'\0';
                        _snwprintf_s(npcap_path, MAX_PATH, _TRUNCATE,
                                     L"%s\\Npcap", dll_path);
                        SetDllDirectoryW(npcap_path);
                    }
                }
            }
            // Fallthrough
        case DLL_THREAD_ATTACH:
            event = CreateEvent(NULL, FALSE, FALSE, NULL);
            if (event == NULL)
            {
                return FALSE;
            }
            TlsSetValue(windivert_tls_idx, (LPVOID)event);
            break;

        case DLL_PROCESS_DETACH:
            event = (HANDLE)TlsGetValue(windivert_tls_idx);
            if (event != (HANDLE)NULL)
            {
                CloseHandle(event);
            }
            WdxControlShutdown();
            TlsFree(windivert_tls_idx);
            windivert_tls_idx = TLS_OUT_OF_INDEXES;
            /* ★ scratch free */
            WdxScratchFree();
            if (g_scratch_tls != TLS_OUT_OF_INDEXES)
            {
                TlsFree(g_scratch_tls);
                g_scratch_tls = TLS_OUT_OF_INDEXES;
            }
            break;

        case DLL_THREAD_DETACH:
            event = (HANDLE)TlsGetValue(windivert_tls_idx);
            if (event != (HANDLE)NULL)
            {
                CloseHandle(event);
            }
            /* ★ scratch per-thread را هم آزاد کن */
            WdxScratchFree();
            break;
    }
    return TRUE;
}

/*
 * Test if we should use the 32-bit or 64-bit driver.
 */
static BOOLEAN WinDivertUse32Bit(void)
{
    BOOL is_wow64;

    if (sizeof(void *) == sizeof(UINT64))
    {
        return FALSE;
    }
    if (!IsWow64Process(GetCurrentProcess(), &is_wow64))
    {
        // Just guess:
        return FALSE;
    }
    return (is_wow64? FALSE: TRUE);
}

/*
 * Locate the WinDivert driver files.
 */
static BOOLEAN WinDivertGetDriverFileName(LPWSTR sys_str)
{
    size_t dir_len, sys_len;
    BOOLEAN is_32bit;

    is_32bit = WinDivertUse32Bit();

    if (is_32bit)
    {
        if (!WinDivertStrLen(WINDIVERT_DRIVER32_SYS, MAX_PATH, &sys_len))
        {
            SetLastError(ERROR_BAD_PATHNAME);
            return FALSE;
        }
    }
    else
    {
        if (!WinDivertStrLen(WINDIVERT_DRIVER64_SYS, MAX_PATH, &sys_len))
        {
            SetLastError(ERROR_BAD_PATHNAME);
            return FALSE;
        }
    }

    dir_len = (size_t)GetModuleFileName(module, sys_str, MAX_PATH);
    if (dir_len == 0)
    {
        return FALSE;
    }
    for (; dir_len > 0 && sys_str[dir_len] != L'\\'; dir_len--)
        ;
    if (sys_str[dir_len] != L'\\' || dir_len + sys_len + 1 >= MAX_PATH)
    {
        SetLastError(ERROR_BAD_PATHNAME);
        return FALSE;
    }
    if (!WinDivertStrCpy(sys_str + dir_len, MAX_PATH-dir_len-1,
            (is_32bit? WINDIVERT_DRIVER32_SYS: WINDIVERT_DRIVER64_SYS)))
    {
        SetLastError(ERROR_BAD_PATHNAME);
        return FALSE;
    }

    return TRUE;
}

/*
 * Register event log.  It is not an error if this function fails.
 */
static void WinDivertRegisterEventSource(const wchar_t *windivert_sys)
{
    HKEY key;
    size_t len;
    DWORD types = 7;

    if (!WinDivertStrLen(windivert_sys, MAX_PATH, &len))
    {
        return;
    }
    if (RegCreateKeyExA(HKEY_LOCAL_MACHINE,
            "System\\CurrentControlSet\\Services\\EventLog\\System\\WinDivert",
            0, NULL, REG_OPTION_VOLATILE, KEY_SET_VALUE, NULL, &key, NULL)
                != ERROR_SUCCESS)
    {
        return;
    }
    RegSetValueExW(key, L"EventMessageFile", 0, REG_SZ, (LPBYTE)windivert_sys,
            (len + 1) * sizeof(wchar_t));
    RegSetValueExA(key, "TypesSupported", 0, REG_DWORD, (LPBYTE)&types,
            sizeof(types));
    RegCloseKey(key);
}

/*
 * Install the WinDivert driver.
 */
static BOOLEAN WinDivertDriverInstall(VOID)
{
    DWORD err;
    SC_HANDLE manager = NULL, service = NULL;
    wchar_t windivert_sys[MAX_PATH+1];
    HANDLE mutex = NULL;
    BOOL success = TRUE;

    // Create & lock a named mutex.  This is to stop two processes trying
    // to start the driver at the same time.
    mutex = CreateMutex(NULL, FALSE, L"WinDivertDriverInstallMutex");
    if (mutex == NULL)
    {
        return FALSE;
    }
    switch (WaitForSingleObject(mutex, INFINITE))
    {
        case WAIT_OBJECT_0: case WAIT_ABANDONED:
            break;
        default:
            return FALSE;
    }

    // Open the service manager:
    manager = OpenSCManager(NULL, NULL, SC_MANAGER_ALL_ACCESS);
    if (manager == NULL)
    {
        goto WinDivertDriverInstallExit;
    }

    // Check if the WinDivert service already exists; if so, start it.
    service = OpenService(manager, WINDIVERT_DEVICE_NAME, SERVICE_ALL_ACCESS);
    if (service != NULL)
    {
        goto WinDivertDriverInstallExit;
    }

    // Get driver file:
    if (!WinDivertGetDriverFileName(windivert_sys))
    {
        goto WinDivertDriverInstallExit;
    }

    // Create the service:
    service = CreateService(manager, WINDIVERT_DEVICE_NAME,
        WINDIVERT_DEVICE_NAME, SERVICE_ALL_ACCESS, SERVICE_KERNEL_DRIVER,
        SERVICE_DEMAND_START, SERVICE_ERROR_NORMAL, windivert_sys, NULL, NULL,
        NULL, NULL, NULL);
    if (service == NULL)
    {
        if (GetLastError() == ERROR_SERVICE_EXISTS) 
        {
            service = OpenService(manager, WINDIVERT_DEVICE_NAME,
                SERVICE_ALL_ACCESS);
        }
        goto WinDivertDriverInstallExit;
    }

    // Register event logging:
    WinDivertRegisterEventSource(windivert_sys);

WinDivertDriverInstallExit:

    success = (service != NULL);
    if (service != NULL)
    {
        // Start the service:
        success = StartService(service, 0, NULL);
        if (!success)
        {
            success = (GetLastError() == ERROR_SERVICE_ALREADY_RUNNING);
        }
        else
        {
            // Mark the service for deletion.  This will cause the driver to
            // unload if (1) there are no more open handles, and (2) the
            // service is STOPPED or on system reboot.
            (VOID)DeleteService(service);
        }
    }

    err = GetLastError();
    if (manager != NULL)
    {
        CloseServiceHandle(manager);
    }
    if (service != NULL)
    {
        CloseServiceHandle(service);
    }
    ReleaseMutex(mutex);
    CloseHandle(mutex);
    SetLastError(err);

    return success;
}

/*
 * Perform an (overlapped) DeviceIoControl.
 */
static BOOL WinDivertIoControlEx(HANDLE handle, DWORD code,
    PWINDIVERT_IOCTL ioctl, PVOID buf, UINT len, UINT *iolen,
    LPOVERLAPPED overlapped)
{
    BOOL result;
    DWORD iolen0;

    result = DeviceIoControl(handle, code, ioctl, sizeof(WINDIVERT_IOCTL), buf,
        (DWORD)len, &iolen0, overlapped);
    if (result && iolen != NULL)
    {
        *iolen = (UINT)iolen0;
    }
    return result;
}

/*
 * Perform a DeviceIoControl.
 */
static BOOL WinDivertIoControl(HANDLE handle, DWORD code,
    PWINDIVERT_IOCTL ioctl, PVOID buf, UINT len, UINT *iolen)
{
    OVERLAPPED overlapped;
    DWORD iolen0;
    HANDLE event;

    event = (HANDLE)TlsGetValue(windivert_tls_idx);
    if (event == (HANDLE)NULL)
    {
        event = CreateEvent(NULL, FALSE, FALSE, NULL);
        if (event == NULL)
        {
            return FALSE;
        }
        TlsSetValue(windivert_tls_idx, (LPVOID)event);
    }

    memset(&overlapped, 0, sizeof(overlapped));
    overlapped.hEvent = event;
    if (!WinDivertIoControlEx(handle, code, ioctl, buf, len, iolen,
            &overlapped))
    {
        if (GetLastError() != ERROR_IO_PENDING ||
            !GetOverlappedResult(handle, &overlapped, &iolen0, TRUE))
        {
            return FALSE;
        }
        if (iolen != NULL)
        {
            *iolen = (UINT)iolen0;
        }
    }
    return TRUE;
}

/*
 * Open a WinDivert handle.
 */
HANDLE WinDivertOpen(const char *filter, WINDIVERT_LAYER layer, INT16 priority,
    UINT64 flags)
{
    WINDIVERT_FILTER *object;
    UINT obj_len;
    ERROR comp_err;
    DWORD err;
    HANDLE handle, pool;
    UINT64 filter_flags;
    WINDIVERT_IOCTL ioctl;
    WINDIVERT_VERSION version;

    // Static checks (should be compiled away if TRUE):
    if (sizeof(WINDIVERT_ADDRESS) != 80 ||
        sizeof(WINDIVERT_DATA_NETWORK) != 8 ||
        offsetof(WINDIVERT_DATA_FLOW, Protocol) != 56 ||
        offsetof(WINDIVERT_DATA_SOCKET, Protocol) != 56 ||
        offsetof(WINDIVERT_DATA_REFLECT, Priority) != 24 ||
        sizeof(WINDIVERT_FILTER) != 24 ||
        offsetof(WINDIVERT_ADDRESS, Reserved3) != 16)
    {
        SetLastError(ERROR_INVALID_PARAMETER);
        return INVALID_HANDLE_VALUE;
    }

    // Parameter checking:
    switch (layer)
    {
        case WINDIVERT_LAYER_NETWORK:
        case WINDIVERT_LAYER_NETWORK_FORWARD:
        case WINDIVERT_LAYER_FLOW:
        case WINDIVERT_LAYER_SOCKET:
        case WINDIVERT_LAYER_REFLECT:
            break;
        default:
            SetLastError(ERROR_INVALID_PARAMETER);
            return INVALID_HANDLE_VALUE;
    }
    if (!WINDIVERT_FLAGS_VALID(flags))
    {
        SetLastError(ERROR_INVALID_PARAMETER);
        return INVALID_HANDLE_VALUE;
    }

    if (priority < WINDIVERT_PRIORITY_MIN ||
        priority > WINDIVERT_PRIORITY_MAX)
    {
        SetLastError(ERROR_INVALID_PARAMETER);
        return INVALID_HANDLE_VALUE;
    }

    // Compile & analyze the filter:
    pool = HeapCreate(HEAP_NO_SERIALIZE, WINDIVERT_MIN_POOL_SIZE,
        WINDIVERT_MAX_POOL_SIZE);
    if (pool == NULL)
    {
        return FALSE;
    }
    object = HeapAlloc(pool, 0,
        WINDIVERT_FILTER_MAXLEN * sizeof(WINDIVERT_FILTER));
    if (object == NULL)
    {
        err = GetLastError();
        HeapDestroy(pool);
        SetLastError(err);
        return FALSE;
    }
    comp_err = WinDivertCompileFilter(filter, pool, layer, object, &obj_len);
    if (IS_ERROR(comp_err))
    {
        HeapDestroy(pool);
        SetLastError(ERROR_INVALID_PARAMETER);
        return INVALID_HANDLE_VALUE;
    }
    filter_flags = WinDivertAnalyzeFilter(layer, object, obj_len);

    // Attempt to open the WinDivert device:
    handle = CreateFile(L"\\\\.\\" WINDIVERT_DEVICE_NAME,
        GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OVERLAPPED, INVALID_HANDLE_VALUE);
    if (handle == INVALID_HANDLE_VALUE)
    {
        err = GetLastError();
        if (err != ERROR_FILE_NOT_FOUND && err != ERROR_PATH_NOT_FOUND)
        {
            HeapDestroy(pool);
            SetLastError(err);
            return INVALID_HANDLE_VALUE;
        }

        // Open failed because the device isn't installed; install it now.
        if ((flags & WINDIVERT_FLAG_NO_INSTALL) != 0)
        {
            HeapDestroy(pool);
            SetLastError(ERROR_SERVICE_DOES_NOT_EXIST);
            return INVALID_HANDLE_VALUE;
        }
        SetLastError(0);
        if (!WinDivertDriverInstall())
        {
            err = GetLastError();
            err = (err == 0? ERROR_OPEN_FAILED: err);
            HeapDestroy(pool);
            SetLastError(err);
            return INVALID_HANDLE_VALUE;
        }
        handle = CreateFile(L"\\\\.\\" WINDIVERT_DEVICE_NAME,
            GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING,
            FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OVERLAPPED,
            INVALID_HANDLE_VALUE);
        if (handle == INVALID_HANDLE_VALUE)
        {
            err = GetLastError();
            HeapDestroy(pool);
            SetLastError(err);
            return INVALID_HANDLE_VALUE;
        }
    }

    // Initialize the handle:
    memset(&ioctl, 0, sizeof(ioctl));
    ioctl.initialize.layer    = layer;
    ioctl.initialize.priority = (INT32)priority + WINDIVERT_PRIORITY_MAX;
    ioctl.initialize.flags    = flags;
    memset(&version, 0, sizeof(version));
    version.magic             = WINDIVERT_MAGIC_DLL;
    version.major             = WINDIVERT_VERSION_MAJOR;
    version.minor             = WINDIVERT_VERSION_MINOR;
    version.bits              = 8 * sizeof(void *);
    if (!WinDivertIoControl(handle, IOCTL_WINDIVERT_INITIALIZE, &ioctl,
            &version, sizeof(version), NULL))
    {
        err = GetLastError();
        CloseHandle(handle);
        HeapDestroy(pool);
        SetLastError(err);
        return INVALID_HANDLE_VALUE;
    }
    if (version.magic != WINDIVERT_MAGIC_SYS ||
        version.major < WINDIVERT_VERSION_MAJOR_MIN)
    {
        CloseHandle(handle);
        HeapDestroy(pool);
        SetLastError(ERROR_DRIVER_FAILED_PRIOR_UNLOAD);
        return INVALID_HANDLE_VALUE;
    }

    /* Read env var WDX_NPCAP (0/1) */
    {
        char buf[8];
        DWORD n = GetEnvironmentVariableA("WDX_NPCAP", buf, sizeof(buf));
        if (n > 0 && buf[0] == '1') WdxNpcapEnable(TRUE);
    }

    // Start the filter:
    memset(&ioctl, 0, sizeof(ioctl));
    ioctl.startup.flags = filter_flags;
    if (!WinDivertIoControl(handle, IOCTL_WINDIVERT_STARTUP, &ioctl,
            object, obj_len * sizeof(WINDIVERT_FILTER), NULL))
    {
        err = GetLastError();
        CloseHandle(handle);
        HeapDestroy(pool);
        SetLastError(err);
        return INVALID_HANDLE_VALUE;
    }
    HeapDestroy(pool);

    /* XDP / Npcap / NP — only for network layers.
     * ★ Npcap از مسیر relay خارج شد — فقط mirror feeder ازش استفاده می‌کنه. */
    if (layer == WINDIVERT_LAYER_NETWORK ||
        layer == WINDIVERT_LAYER_NETWORK_FORWARD) {

        /* ★ XDP/eBPF disabled on Windows — WdxGlueAttach not called.
         *   The XDP glue layer is not attached to this handle.
         *   WinDivert kernel driver remains the sole packet path owner.
         */

        if (WinDivertNpInit(NULL)) {
            if (WdxHandleStateAlloc(handle))
                WdxHandleStateMarkNp(handle);
            else
                WinDivertNpOnHandleClosed(handle);
        } else {
            DWORD np_error = GetLastError();
            WdxControlLogAt(CC_LOG_ERROR,
                "[NP INIT] WinDivertNpInit failed for network handle; "
                "Relay handle remains open but NP/GameBubble is unavailable (err=%lu).\\n",
                (unsigned long)np_error);
            SetLastError(np_error);
        }
    }

    // Success!
    return handle;
}

/* ============================================================ */
/* ★ Helper: اعمال NP/eBPF روی یک کپی امن                       */
/*                                                              */
/* ورودی: pPacket (بافر user-mode)، pkt_len                    */
/* خروجی: WDNP_ACTION_* نهایی                                   */
/*                                                              */
/* قانون: هرگز روی بافر اصلی in-place نمی‌نویسیم مگه اینکه       */
/* خودمون کپی رو ساختیم و تصمیم گرفتیم برگردونیم.               */
/* ============================================================ */

typedef struct {
    BOOL      drop;
    BOOL      inject;
    BOOL      modified;
    const VOID *pkt;      /* بافر نهایی برای ارسال/استفاده */
    UINT       len;
} WDX_DECISION;

static void WdxApplyDecision(const VOID *pPacket, UINT packetLen,
                              const WINDIVERT_ADDRESS *addr,
                              WDX_DECISION *out)
{
    out->drop     = FALSE;
    out->inject   = FALSE;
    out->modified = FALSE;
    out->pkt      = pPacket;
    out->len      = packetLen;

    if (packetLen == 0) return;
	
    /* ★★★ policy bypass — MT/relay خودشون اجرا می‌کنن */
    if (InterlockedCompareExchange(&g_policy_bypass, 0, 0) != 0) return;

    /* ★★★ FIX: اگه NP خاموشه، کپی نکن. */
    if (!WinDivertNpIsEnabled())
        return;

    WDX_SCRATCH *sc = WdxScratchGet();
    if (!sc || packetLen > sc->cap) return;

    CopyMemory(sc->buf, pPacket, packetLen);

    /* ── NP ── */
    if (WinDivertNpIsEnabled()) {
        WDNP_PACKET_ACTION np_action =
            WinDivertNpProcessL3(sc->buf, packetLen);
        if (np_action == WDNP_ACTION_DROP) {
            InterlockedIncrement64(&g_np_dropped);
            out->drop = TRUE;
            return;
        }
        if (np_action == WDNP_ACTION_MODIFY) {
            out->modified = TRUE;
        }
    }

    /* ★ XDP/eBPF disabled on Windows — EngineDecide not called.
     *   The eBPF decision path (WinDivertPlus_EngineDecide) is skipped
     *   entirely. If/when XDP/eBPF is re-enabled, restore this block.
     */

    if (out->modified) {
        out->pkt = sc->buf;
        out->len = packetLen;
    }
}


BOOL WinDivertGetRecvDiagnostic(HANDLE handle,
    PWINDIVERT_RECV_DIAGNOSTIC diagnostic)
{
    WDX_RECV_DIAG *d;
    if (!handle || !diagnostic) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    d = WdxDiagSlot(handle);
    CopyMemory(diagnostic, d, sizeof(*diagnostic));
    return TRUE;
}

/*
 * Receive a WinDivert packet.
 *
 * ★ ترتیب صحیح:
 *   1) درایور کرنل اول (primary path) — صف درایور همیشه drain میشه.
 *   2) اگه درایور بسته نداد: XDP fallback.
 *   3) اگه XDP هم نداد: Npcap fallback.
 *
 * ★ addr رو وقتی درایور پر کرده، دست نمی‌زنیم.
 * ★ NP/eBPF روی کپی امن اجرا میشن.
 */
BOOL WinDivertRecv(HANDLE handle, PVOID pPacket, UINT packetLen, UINT *readLen,
    PWINDIVERT_ADDRESS addr)
{
    WINDIVERT_IOCTL ioctl;

    /*
     * IMPORTANT:
     * Policy DROP/INJECT is an internal packet-consumption result.
     * It must never be reported as ERROR_NO_DATA because callers use
     * ERROR_NO_DATA to detect an actual receive/shutdown failure.
     *
     * Keep consuming internally until a packet is actually returned
     * to the caller, or the underlying WinDivert receive really fails.
     */
    for (;;) {
        BOOL ok = FALSE;
        DWORD recv_source = 1;

        memset(&ioctl, 0, sizeof(ioctl));
        ioctl.recv.addr = (UINT64)(ULONG_PTR)addr;
        ioctl.recv.addr_len_ptr = (UINT64)(ULONG_PTR)NULL;

        /* Primary owner: WinDivert kernel. */
        ok = WinDivertIoControl(handle, IOCTL_WINDIVERT_RECV, &ioctl,
            pPacket, packetLen, readLen);

        /* ★ XDP/eBPF disabled on Windows — no glue fallback.
         *   The XDP recv path (WdxGlueTryRecv) is skipped.
         */
        if (!ok) {
            SetLastError(GetLastError());
        }

        /*
         * This is the only place where receive failure is propagated.
         * Policy DROP/INJECT never reaches this return path.
         */
        if (!ok) {
            WdxDiagRecordError(handle, GetLastError());
            return FALSE;
        }

        {
            UINT pkt_len = readLen ? *readLen : 0;

            /* ★ mirror از WinDivert kernel میاد — این تنها منبع mirror هست */
            if (pkt_len > 0) {
                DWORD _dir = (addr && addr->Outbound) ?
                    L2MB_DIR_LAN_TO_TUN : L2MB_DIR_TUN_TO_LAN;
                L2CapMirrorPush(_dir, (const BYTE*)pPacket, pkt_len);
            }

            WdxDiagRecordPacket(handle, pPacket, pkt_len, addr, recv_source);
            WdxControlRecv(handle, pkt_len, recv_source, addr, (const UINT8*)pPacket);
            WdxControlDecision(handle, 0, "recv");

            WDX_DECISION dec;
            WdxApplyDecision(pPacket, pkt_len, addr, &dec);
            WdxDiagRecordDecision(handle, dec.drop ? 1 : (dec.inject ? 3 : (dec.modified ? 2 : 0)));

            /*
             * Policy DROP: consume this packet and receive the next one.
             * Do NOT manufacture ERROR_NO_DATA.
             */
            if (dec.drop)
                continue;

            /*
             * Policy MODIFY: return the modified packet normally.
             */
            if (dec.modified && dec.pkt != pPacket) {
                CopyMemory(pPacket, dec.pkt, dec.len);
                if (readLen) *readLen = dec.len;
            }

            /*
             * Policy INJECT: inject the replacement/generated packet,
             * then continue receiving. The injected packet is not a
             * receive failure.
             */
            if (dec.inject) {
                WINDIVERT_IOCTL sioctl;
                UINT wlen = 0;

                memset(&sioctl, 0, sizeof(sioctl));
                sioctl.send.addr = (UINT64)(ULONG_PTR)addr;
                sioctl.send.addr_len = sizeof(WINDIVERT_ADDRESS);

                (void)WinDivertIoControl(handle, IOCTL_WINDIVERT_SEND,
                    &sioctl, (PVOID)dec.pkt, dec.len, &wlen);

                continue;
            }

            return TRUE;
        }
    }
}

/*
 * Receive a WinDivert packet (Ex).
 *
 * ★ مسیر async فقط درایور کرنل (legacy خالص) — رفتار درایور حفظ میشه.
 * ★ مسیر sync مثل WinDivertRecv.
 */
BOOL WinDivertRecvEx(HANDLE handle, PVOID pPacket, UINT packetLen,
    UINT *readLen, UINT64 flags, PWINDIVERT_ADDRESS addr, UINT *pAddrLen,
    LPOVERLAPPED overlapped)
{
    WINDIVERT_IOCTL ioctl;
    memset(&ioctl, 0, sizeof(ioctl));
    ioctl.recv.addr = (UINT64)(ULONG_PTR)addr;
    ioctl.recv.addr_len_ptr = (UINT64)(ULONG_PTR)pAddrLen;

    if (flags != 0)
    {
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }

    /* ── مسیر async: legacy خالص ── */
    if (overlapped != NULL)
    {
        return WinDivertIoControlEx(handle, IOCTL_WINDIVERT_RECV, &ioctl,
            pPacket, packetLen, readLen, overlapped);
    }

    /* ── مسیر sync: مثل WinDivertRecv ── */
    for (;;) {
        BOOL ok = WinDivertIoControl(handle, IOCTL_WINDIVERT_RECV, &ioctl,
            pPacket, packetLen, readLen);
        DWORD recv_source = 1;

        /* ★ XDP/eBPF disabled on Windows — no glue fallback. */
        if (!ok) {
            SetLastError(GetLastError());
        }

        if (!ok) {
            WdxDiagRecordError(handle, GetLastError());
            return FALSE;
        }

        {
            UINT pkt_len = readLen ? *readLen : 0;

            /* ★ mirror از WinDivert kernel میاد — این تنها منبع mirror هست */
            if (pkt_len > 0) {
                DWORD _dir = (addr && addr->Outbound) ?
                    L2MB_DIR_LAN_TO_TUN : L2MB_DIR_TUN_TO_LAN;
                L2CapMirrorPush(_dir, (const BYTE*)pPacket, pkt_len);
            }

            WdxDiagRecordPacket(handle, pPacket, pkt_len, addr, recv_source);

            WDX_DECISION dec;
            WdxApplyDecision(pPacket, pkt_len, addr, &dec);
            WdxDiagRecordDecision(handle, dec.drop ? 1 : (dec.inject ? 3 : (dec.modified ? 2 : 0)));

            if (dec.drop)
                continue;

            if (dec.modified && dec.pkt != pPacket) {
                CopyMemory(pPacket, dec.pkt, dec.len);
                if (readLen) *readLen = dec.len;
            }

            if (dec.inject) {
                WINDIVERT_IOCTL sioctl;
                UINT wlen = 0;
                memset(&sioctl, 0, sizeof(sioctl));
                sioctl.send.addr = (UINT64)(ULONG_PTR)addr;
                sioctl.send.addr_len = sizeof(WINDIVERT_ADDRESS);
                (void)WinDivertIoControl(handle, IOCTL_WINDIVERT_SEND, &sioctl,
                    (PVOID)dec.pkt, dec.len, &wlen);
                continue;
            }

            return TRUE;
        }
    }
}

/*
 * Send a WinDivert packet.
 *
 * ★ ★ ★ ENGINE-AWARE ★ ★ ★
 *
 * این تابع نقطه‌ی اجتماع همه‌ی موتورهاست.
 *
 * قانون:
 *   1. NP/eBPF روی کپی اجرا میشن (بدون دست زدن به بافر اصلی)
 *   2. Engine check: آیا این بسته مال این موتوره؟
 *      - اگه بله → بفرست
 *      - اگه نه → drop (بدون duplicate)
 *   3. Dedup/Rate/Loop اینجا انجام میشه
 *   4. PacketInfo اینجا ثبت میشه
 */
BOOL WinDivertSend(HANDLE handle, const VOID *pPacket, UINT packetLen,
    UINT *writeLen, const WINDIVERT_ADDRESS *addr)
{
    WINDIVERT_IOCTL ioctl;
    const VOID *pkt_to_send = pPacket;
    UINT       pkt_len      = packetLen;
    BOOL       is_outbound  = (addr && addr->Outbound) ? TRUE : FALSE;

    WdxControlSend(handle, packetLen, TRUE, addr, "send_enter");

    /* ★★★ policy bypass */
    if (InterlockedCompareExchange(&g_policy_bypass, 0, 0) != 0) {
        BOOL bp_ok;
        memset(&ioctl, 0, sizeof(ioctl));
        ioctl.send.addr = (UINT64)(ULONG_PTR)addr;
        ioctl.send.addr_len = sizeof(WINDIVERT_ADDRESS);
        bp_ok = WinDivertIoControl(handle, IOCTL_WINDIVERT_SEND, &ioctl,
            (PVOID)pPacket, packetLen, writeLen);
        WdxControlSend(handle, packetLen, bp_ok, addr, "bypass");
        return bp_ok;
    }
	
    /* ─── 1. NP روی کپی ─── */
    /* ★ XDP/eBPF disabled on Windows — only NP is applied here. */
    if (packetLen > 0 && WinDivertNpIsEnabled())
    {
        WDX_SCRATCH *sc = WdxScratchGet();
        if (sc && packetLen <= sc->cap) {
            CopyMemory(sc->buf, pPacket, packetLen);
            BOOL modified = FALSE;

            {
                WDNP_PACKET_ACTION np_action =
                    WinDivertNpProcessL3(sc->buf, packetLen);
                if (np_action == WDNP_ACTION_DROP) {
                    if (writeLen) *writeLen = packetLen;
                    SetLastError(ERROR_SUCCESS);
                    return TRUE;
                }
                if (np_action == WDNP_ACTION_MODIFY) modified = TRUE;
            }

            if (modified) {
                pkt_to_send = sc->buf;
                pkt_len      = packetLen;
            }
        }
    }

    /* ═══════════════════════════════════════════════════════════ */
    /* ★ ★ ★ ENGINE CHECK — نقطه‌ی حیاتی ★ ★ ★                    */
    /* ═══════════════════════════════════════════════════════════ */
    if (pkt_len > 0 && WeIsEnabled())
    {
        extern BOOL WdShouldAllow(const UINT8 *, UINT, BOOL);

        if (!WdShouldAllow((const UINT8 *)pkt_to_send, pkt_len, is_outbound)) {
            /* drop — به درایور نده، ولی caller فکر کنه موفق بود */
            if (writeLen) *writeLen = packetLen;
            SetLastError(ERROR_SUCCESS);
            return TRUE;
        }
    }
    /* ═══════════════════════════════════════════════════════════ */

    /* ─── 2. ارسال نهایی به kernel ─── */
    memset(&ioctl, 0, sizeof(ioctl));
    ioctl.send.addr = (UINT64)(ULONG_PTR)addr;
    ioctl.send.addr_len = sizeof(WINDIVERT_ADDRESS);
    {
        BOOL cc_ok = WinDivertIoControl(handle, IOCTL_WINDIVERT_SEND, &ioctl,
            (PVOID)pkt_to_send, pkt_len, writeLen);
        WdxControlSend(handle, pkt_len, cc_ok, addr, "final");
        return cc_ok;
    }
}

/*
 * Send a WinDivert packet (Ex).
 *
 * ★ مسیر async: legacy خالص.
 * ★ مسیر sync: مثل WinDivertSend.
 */
BOOL WinDivertSendEx(HANDLE handle, const VOID *pPacket, UINT packetLen,
    UINT *writeLen, UINT64 flags, const WINDIVERT_ADDRESS *addr, UINT addrLen,
    LPOVERLAPPED overlapped)
{
    WINDIVERT_IOCTL ioctl;

    if (flags != 0)
    {
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }

    /* ── مسیر async: legacy خالص ── */
    if (overlapped != NULL)
    {
        memset(&ioctl, 0, sizeof(ioctl));
        ioctl.send.addr = (UINT64)(ULONG_PTR)addr;
        ioctl.send.addr_len = addrLen;
        return WinDivertIoControlEx(handle, IOCTL_WINDIVERT_SEND, &ioctl,
            (PVOID)pPacket, packetLen, writeLen, overlapped);
    }

    /* ── مسیر sync: مثل WinDivertSend ── */
    return WinDivertSend(handle, pPacket, packetLen, writeLen, addr);
}

/*
 * Shutdown a WinDivert handle.
 */
BOOL WinDivertShutdown(HANDLE handle, WINDIVERT_SHUTDOWN how)
{
    WINDIVERT_IOCTL ioctl;
    memset(&ioctl, 0, sizeof(ioctl));
    ioctl.shutdown.how = (UINT32)how;
    return WinDivertIoControl(handle, IOCTL_WINDIVERT_SHUTDOWN, &ioctl, NULL,
        0, NULL);
}

/*
 * Close a WinDivert handle.
 *
 * ★ ترتیب صحیح:
 *   1) درایور رو shutdown کن تا صفش drain بشه.
 *   2) منابع user-mode رو آزاد کن.
 *   3) handle درایور رو ببند.
 *
 * این ترتیب از use-after-free در کرنل جلوگیری می‌کنه.
 */
BOOL WinDivertClose(HANDLE handle)
{
    /* 1) drain درایور */
    {
        WINDIVERT_IOCTL ioctl;
        memset(&ioctl, 0, sizeof(ioctl));
        ioctl.shutdown.how = WINDIVERT_SHUTDOWN_BOTH;
        WinDivertIoControl(handle, IOCTL_WINDIVERT_SHUTDOWN, &ioctl,
            NULL, 0, NULL);
    }

    /* 2) منابع user-mode */
    /* ★ XDP/eBPF disabled on Windows — WdxGlueDetach not called. */
    WdxNpcapDetach(handle);

    /* Release NP only if this exact handle acquired the reference. */
    if (WdxHandleStateTakeNp(handle))
        WinDivertNpOnHandleClosed(handle);
    WdxHandleStateForget(handle);

    /* 3) handle درایور */
    return CloseHandle(handle);
}

/*
 * Set a WinDivert parameter.
 */
BOOL WinDivertSetParam(HANDLE handle, WINDIVERT_PARAM param, UINT64 value)
{
    WINDIVERT_IOCTL ioctl;
    memset(&ioctl, 0, sizeof(ioctl));
    ioctl.set_param.param = (UINT32)param;
    ioctl.set_param.val   = value;
    return WinDivertIoControl(handle, IOCTL_WINDIVERT_SET_PARAM, &ioctl, NULL,
        0, NULL);
}

/*
 * Get a WinDivert parameter.
 */
BOOL WinDivertGetParam(HANDLE handle, WINDIVERT_PARAM param, UINT64 *pValue)
{
    WINDIVERT_IOCTL ioctl;
    memset(&ioctl, 0, sizeof(ioctl));
    ioctl.get_param.param = (UINT32)param;
    return WinDivertIoControl(handle, IOCTL_WINDIVERT_GET_PARAM, &ioctl,
        pValue, sizeof(UINT64), NULL);
}

/*****************************************************************************/
/* REPLACEMENTS                                                              */
/*****************************************************************************/

static BOOLEAN WinDivertIsDigit(char c)
{
    return (c >= '0' && c <= '9');
}

static BOOLEAN WinDivertIsXDigit(char c)
{
    return (c >= '0' && c <= '9') ||
           (c >= 'a' && c <= 'f') ||
           (c >= 'A' && c <= 'F');
}

static BOOLEAN WinDivertIsSpace(char c)
{
    return (c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' ||
            c == '\v');
}

static BOOLEAN WinDivertIsAlNum(char c)
{
    return (c >= 'a' && c <= 'z') ||
           (c >= 'A' && c <= 'Z') ||
           (c >= '0' && c <= '9');
}

static char WinDivertToLower(char c)
{
    if (c >= 'A' && c <= 'Z')
        return 'a' + (c - 'A');
    return c;
}

static BOOLEAN WinDivertStrLen(const wchar_t *s, size_t maxlen,
    size_t *lenptr)
{
    size_t i;
    for (i = 0; s[i]; i++)
    {
        if (i > maxlen)
        {
            return FALSE;
        }
    }
    *lenptr = i;
    return TRUE;
}

static BOOLEAN WinDivertStrCpy(wchar_t *dst, size_t dstlen, const wchar_t *src)
{
    size_t i;
    for (i = 0; src[i]; i++)
    {
        if (i > dstlen)
        {
            return FALSE;
        }
        dst[i] = src[i];
    }
    if (i > dstlen)
    {
        return FALSE;
    }
    dst[i] = src[i];
    return TRUE;
}

static int WinDivertStrCmp(const char *s, const char *t)
{
    int cmp;
    size_t i;
    for (i = 0; ; i++)
    {
        cmp = s[i] - t[i];
        if (cmp != 0)
        {
            return cmp;
        }
        if (s[i] == '\0')
        {
            return 0;
        }
    }
}

static BOOLEAN WinDivertMul128(UINT32 *n, UINT32 m)
{
    UINT64 n64 = (UINT64)n[0] * (UINT64)m;
    n[0] = (UINT32)n64;
    n64 = (UINT64)n[1] * (UINT64)m + (n64 >> 32);
    n[1] = (UINT32)n64;
    n64 = (UINT64)n[2] * (UINT64)m + (n64 >> 32);
    n[2] = (UINT32)n64;
    n64 = (UINT64)n[3] * (UINT64)m + (n64 >> 32);
    n[3] = (UINT32)n64;
    return ((n64 >> 32) == 0);
}

static BOOLEAN WinDivertAdd128(UINT32 *n, UINT32 a)
{
    UINT64 n64 = (UINT64)n[0] + (UINT64)a;
    n[0] = (UINT32)n64;
    n64 = (UINT64)n[1] + (n64 >> 32);
    n[1] = (UINT32)n64;
    n64 = (UINT64)n[2] + (n64 >> 32);
    n[2] = (UINT32)n64;
    n64 = (UINT64)n[3] + (n64 >> 32);
    n[3] = (UINT32)n64;
    return ((n64 >> 32) == 0);
}

static BOOLEAN WinDivertAToI(const char *str, char **endptr, UINT32 *intptr,
    UINT size)
{
    size_t i = 0;
    UINT32 n[4] = {0};
    BOOLEAN result = TRUE;
    for (; str[i] && WinDivertIsDigit(str[i]); i++)
    {
        if (!WinDivertMul128(n, 10) || !WinDivertAdd128(n, str[i] - '0'))
        {
            return FALSE;
        }
    }
    if (i == 0)
    {
        return FALSE;
    }
    if (endptr != NULL)
    {
        *endptr = (char *)str + i;
    }
    for (i = 0; i < size; i++)
    {
        intptr[i] = n[i];
    }
    for (; result && i < size && i < 4; i++)
    {
        result = result && (n[i] == 0);
    }
    return result;
}

static BOOLEAN WinDivertAToX(const char *str, char **endptr, UINT32 *intptr,
    UINT size, BOOL prefix)
{
    size_t i = 0;
    UINT32 n[4] = {0}, dig;
    BOOLEAN result = TRUE;
    if (prefix)
    {
        if (str[i] == '0' && str[i+1] == 'x')
        {
            i += 2;
        }
        else
        {
            return FALSE;
        }
    }
    for (; str[i] && WinDivertIsXDigit(str[i]); i++)
    {
        if (WinDivertIsDigit(str[i]))
        {
            dig = (UINT32)(str[i] - '0');
        }
        else
        {
            dig = (UINT32)(WinDivertToLower(str[i]) - 'a') + 0x0A;
        }
        if (!WinDivertMul128(n, 16) || !WinDivertAdd128(n, dig))
        {
            return FALSE;
        }
    }
    if (i == 0)
    {
        return FALSE;
    }
    if (endptr != NULL)
    {
        *endptr = (char *)str + i;
    }
    for (i = 0; i < size; i++)
    {
        intptr[i] = n[i];
    }
    for (; result && i < size && i < 4; i++)
    {
        result = result && (n[i] == 0);
    }
    return result;
}

/*
 * Divide by 10 and return the remainder.
 */
#define WINDIVERT_BIG_MUL_ROUND(a, c, r, i)                                 \
    do {                                                                    \
        UINT64 t = WINDIVERT_MUL64((UINT64)(a), (UINT64)(c));               \
        UINT k;                                                             \
        for (k = (i); k < 9 && t != 0; k++)                                 \
        {                                                                   \
            UINT64 s = (UINT64)(r)[k] + (t & 0xFFFFFFFF);                   \
            (r)[k] = (UINT32)s;                                             \
            t = (t >> 32) + (s >> 32);                                      \
        }                                                                   \
    } while (FALSE)
static UINT32 WinDivertDivTen128(UINT32 *a)
{
    const UINT32 c[5] =
    {
        0x9999999A, 0x99999999, 0x99999999, 0x99999999, 0x19999999
    };
    UINT32 r[9] = {0}, m[6] = {0};
    UINT i, j;

    for (i = 0; i < 4; i++)
    {
        for (j = 0; j < 5; j++)
        {
            WINDIVERT_BIG_MUL_ROUND(a[i], c[j], r, i+j);
        }
    }

    a[0] = r[5];
    a[1] = r[6];
    a[2] = r[7];
    a[3] = r[8];
    
    for (i = 0; i < 5; i++)
    {
        WINDIVERT_BIG_MUL_ROUND(r[i], 10, m, i);
    }
    
    return m[5];
}