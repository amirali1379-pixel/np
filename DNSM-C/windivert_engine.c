/*
 * windivert_engine.c
 *
 * Engine Config — تخصیص موتور به لایه.
 *
 * - خواندن config از PacketConfig/engine_config.ini
 * - ساخت bitmap برای lookup سریع
 * - PacketInfo ring buffer برای Gateway
 * - Query API
 *
 * ★ fallback خودکار — اگه یه موتور fail کنه، به بعدی میره
 */

#include "windivert_engine.h"

/* ============================================================ */
/* State                                                        */
/* ============================================================ */

typedef struct {
    BOOL            Initialized;
    BOOL            Enabled;

    /* Config */
    WE_CONFIG       Cfg;

    /* Stats */
    volatile LONG64 XdpTotal;
    volatile LONG64 XdpSuccess;
    volatile LONG64 XdpFailures;
    volatile LONG64 NpcapTotal;
    volatile LONG64 NpcapSuccess;
    volatile LONG64 NpcapFailures;
    volatile LONG64 WinDivertTotal;
    volatile LONG64 WinDivertSuccess;
    volatile LONG64 WinDivertFailures;
    volatile LONG64 EbpfTotal;
    volatile LONG64 EbpfSuccess;
    volatile LONG64 EbpfFailures;
    volatile LONG64 FallbackCount;
    volatile LONG64 CriticalCount;
    volatile LONG64 TotalDropped;
} WE_STATE;

static WE_STATE g_we;

/* ============================================================ */
/* PacketInfo Ring State                                        */
/* ============================================================ */

typedef struct {
    BOOL                Initialized;
    UINT32              RingSize;
    UINT32              RingMask;

    WE_PACKET_INFO     *Ring;
    volatile LONG64     NextId;
    volatile LONG64     WriteIdx;

    volatile LONG64     TotalRecorded;

    CRITICAL_SECTION    Lock;
    BOOL                LockInit;
} WE_PI_STATE;

static WE_PI_STATE g_pi;

/* ============================================================ */
/* Helpers                                                      */
/* ============================================================ */

static void WeZeroMem(void *p, SIZE_T n)
{
    UINT8 *b = (UINT8 *)p;
    while (n--) *b++ = 0;
}

static __forceinline void WeSetBit(UINT8 *bitmap, UINT16 port)
{
    bitmap[port >> 3] |= (1u << (port & 7));
}

static __forceinline BOOL WeGetBit(const UINT8 *bitmap, UINT16 port)
{
    return (bitmap[port >> 3] & (1u << (port & 7))) != 0;
}

/* ============================================================ */
/* Path helpers                                                 */
/* ============================================================ */

static BOOL WeBuildDefaultPath(char *out, UINT out_len)
{
    HMODULE mod = NULL;
    DWORD n;
    char path[MAX_PATH];
    char *p;

    if (!out || out_len == 0) return FALSE;

    GetModuleHandleExA(
        GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
        GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
        (LPCSTR)&WeInit,
        &mod);

    n = GetModuleFileNameA(mod, path, sizeof(path));
    if (n == 0 || n >= sizeof(path)) return FALSE;

    p = strrchr(path, '\\');
    if (!p) return FALSE;
    *p = '\0';

    /* ─── حالت ۱: dll توی ریشه (debug) ─── */
    _snprintf_s(out, out_len, _TRUNCATE,
                "%s\\PacketConfig\\engine_config.ini", path);
    if (GetFileAttributesA(out) != INVALID_FILE_ATTRIBUTES)
        return TRUE;

    /* ─── حالت ۲: dll توی x64\Release (release) ─── */
    _snprintf_s(out, out_len, _TRUNCATE,
                "%s\\..\\..\\PacketConfig\\engine_config.ini", path);
    if (GetFileAttributesA(out) != INVALID_FILE_ATTRIBUTES)
        return TRUE;

    /* ─── حالت ۳: کنار خود dll ─── */
    _snprintf_s(out, out_len, _TRUNCATE,
                "%s\\engine_config.ini", path);

    return TRUE;
}

/* ============================================================ */
/* Parse ports                                                  */
/* ============================================================ */

/*
 * "3074, 3478" → {3074, 3478}
 * "*" → All = TRUE, Count = 0
 */
static UINT32 WeParsePorts(const char *str, UINT16 *out, UINT32 max,
                            BOOL *out_all)
{
    UINT32 count = 0;
    const char *p = str;

    if (out_all) *out_all = FALSE;
    if (!str || !out || max == 0) return 0;

    /* Skip leading spaces */
    while (*p == ' ' || *p == '\t') p++;

    /* Check for "*" */
    if (*p == '*' && (p[1] == '\0' || p[1] == '\r' ||
                       p[1] == '\n' || p[1] == ' ')) {
        if (out_all) *out_all = TRUE;
        return 0;
    }

    while (p && *p && count < max) {
        char *end = NULL;
        long v;

        while (*p == ' ' || *p == '\t' || *p == ',' ||
               *p == '\n' || *p == '\r' || *p == '\\')
            p++;

        if (*p == '\0') break;

        v = strtol(p, &end, 10);
        if (end == p) break;

        if (v >= 0 && v <= 65535)
            out[count++] = (UINT16)v;

        p = end;
    }

    return count;
}

/* ============================================================ */
/* Parse engine name to enum                                    */
/* ============================================================ */

static WE_ENGINE WeParseEngineName(const char *s)
{
    if (!s) return WE_ENGINE_NONE;

    while (*s == ' ' || *s == '\t') s++;

    if (_strnicmp(s, "xdp", 3) == 0)       return WE_ENGINE_XDP;
    if (_strnicmp(s, "npcap", 5) == 0)     return WE_ENGINE_NPCAP;
    if (_strnicmp(s, "windivert", 9) == 0) return WE_ENGINE_WINDIVERT;
    if (_strnicmp(s, "ebpf", 4) == 0)      return WE_ENGINE_EBPF;

    return WE_ENGINE_NONE;
}

/*
 * "xdp, npcap, windivert, ebpf" → array of WE_ENGINE
 */
static UINT32 WeParseEngineOrder(const char *str,
                                   WE_ENGINE *out, UINT32 max)
{
    UINT32 count = 0;
    char buf[256];
    char *p;
    char *token;

    if (!str || !out || max == 0) return 0;

    strncpy_s(buf, sizeof(buf), str, _TRUNCATE);

    p = buf;
    while (p && *p && count < max) {
        token = p;
        while (*p && *p != ',') p++;
        if (*p == ',') { *p = '\0'; p++; }
        else p = NULL;

        /* Trim */
        while (*token == ' ' || *token == '\t') token++;

        if (*token) {
            WE_ENGINE e = WeParseEngineName(token);
            if (e != WE_ENGINE_NONE)
                out[count++] = e;
        }
    }

    return count;
}

/* ============================================================ */
/* Build bitmaps                                                */
/* ============================================================ */

static VOID WeBuildBitmaps(VOID)
{
    UINT32 i;

    if (!g_we.Cfg.XdpUdpAll) {
        for (i = 0; i < g_we.Cfg.XdpUdpCount; i++)
            WeSetBit(g_we.Cfg.XdpBitmap, g_we.Cfg.XdpUdpPorts[i]);
    }
    if (!g_we.Cfg.XdpTcpAll) {
        for (i = 0; i < g_we.Cfg.XdpTcpCount; i++)
            WeSetBit(g_we.Cfg.XdpBitmap, g_we.Cfg.XdpTcpPorts[i]);
    }

    if (!g_we.Cfg.NpcapUdpAll) {
        for (i = 0; i < g_we.Cfg.NpcapUdpCount; i++)
            WeSetBit(g_we.Cfg.NpcapBitmap, g_we.Cfg.NpcapUdpPorts[i]);
    }
    if (!g_we.Cfg.NpcapTcpAll) {
        for (i = 0; i < g_we.Cfg.NpcapTcpCount; i++)
            WeSetBit(g_we.Cfg.NpcapBitmap, g_we.Cfg.NpcapTcpPorts[i]);
    }

    if (!g_we.Cfg.WinDivertUdpAll) {
        for (i = 0; i < g_we.Cfg.WinDivertUdpCount; i++)
            WeSetBit(g_we.Cfg.WinDivertBitmap, g_we.Cfg.WinDivertUdpPorts[i]);
    }
    if (!g_we.Cfg.WinDivertTcpAll) {
        for (i = 0; i < g_we.Cfg.WinDivertTcpCount; i++)
            WeSetBit(g_we.Cfg.WinDivertBitmap, g_we.Cfg.WinDivertTcpPorts[i]);
    }

    if (!g_we.Cfg.EbpfUdpAll) {
        for (i = 0; i < g_we.Cfg.EbpfUdpCount; i++)
            WeSetBit(g_we.Cfg.EbpfBitmap, g_we.Cfg.EbpfUdpPorts[i]);
    }
    if (!g_we.Cfg.EbpfTcpAll) {
        for (i = 0; i < g_we.Cfg.EbpfTcpCount; i++)
            WeSetBit(g_we.Cfg.EbpfBitmap, g_we.Cfg.EbpfTcpPorts[i]);
    }

    for (i = 0; i < g_we.Cfg.DedupUdpCount; i++)
        WeSetBit(g_we.Cfg.DedupBitmap, g_we.Cfg.DedupUdpPorts[i]);
    for (i = 0; i < g_we.Cfg.DedupTcpCount; i++)
        WeSetBit(g_we.Cfg.DedupBitmap, g_we.Cfg.DedupTcpPorts[i]);

    for (i = 0; i < g_we.Cfg.RateUdpCount; i++)
        WeSetBit(g_we.Cfg.RateBitmap, g_we.Cfg.RateUdpPorts[i]);
    for (i = 0; i < g_we.Cfg.RateTcpCount; i++)
        WeSetBit(g_we.Cfg.RateBitmap, g_we.Cfg.RateTcpPorts[i]);

    for (i = 0; i < g_we.Cfg.LoopUdpCount; i++)
        WeSetBit(g_we.Cfg.LoopBitmap, g_we.Cfg.LoopUdpPorts[i]);
    for (i = 0; i < g_we.Cfg.LoopTcpCount; i++)
        WeSetBit(g_we.Cfg.LoopBitmap, g_we.Cfg.LoopTcpPorts[i]);

    for (i = 0; i < g_we.Cfg.CakeUdpCount; i++)
        WeSetBit(g_we.Cfg.CakeBitmap, g_we.Cfg.CakeUdpPorts[i]);
    for (i = 0; i < g_we.Cfg.CakeTcpCount; i++)
        WeSetBit(g_we.Cfg.CakeBitmap, g_we.Cfg.CakeTcpPorts[i]);
	
	    /* ★ Gaming bypass bitmaps */
    if (g_we.Cfg.GamingBypassEnabled) {
        for (i = 0; i < g_we.Cfg.GamingInPortCount; i++)
            WeSetBit(g_we.Cfg.GamingInBitmap, g_we.Cfg.GamingInPorts[i]);

        for (i = 0; i < g_we.Cfg.GamingOutPortCount; i++)
            WeSetBit(g_we.Cfg.GamingOutBitmap, g_we.Cfg.GamingOutPorts[i]);
    }
}

/* ============================================================ */
/* Load config                                                  */
/* ============================================================ */

static BOOL WeLoadConfig(const char *path)
{
    char buf[8192];

    /* ─── [Engine] ─── */
    g_we.Cfg.Enabled = GetPrivateProfileIntA("Engine", "Enabled", 1, path) ? 1 : 0;

    /* ─── [L1_XDP] ─── */
    g_we.Cfg.XdpEnabled     = GetPrivateProfileIntA("L1_XDP", "Enabled", 1, path) ? 1 : 0;
    g_we.Cfg.XdpNumQueues   = GetPrivateProfileIntA("L1_XDP", "NumQueues", 2, path);

    {
        buf[0] = '\0';
        GetPrivateProfileStringA("L1_XDP", "CpuAffinity", "",
                                  buf, sizeof(buf), path);
        if (buf[0] == '\0' || _stricmp(buf, "all") == 0)
            g_we.Cfg.XdpCpuAffinity = 0xFFFFFFFFu;
        else
            g_we.Cfg.XdpCpuAffinity = (UINT32)strtoul(buf, NULL, 0);
    }

    buf[0] = '\0';
    GetPrivateProfileStringA("L1_XDP", "UdpPorts", "",
                              buf, sizeof(buf), path);
    g_we.Cfg.XdpUdpCount = WeParsePorts(buf, g_we.Cfg.XdpUdpPorts,
                                         WE_MAX_PORTS, &g_we.Cfg.XdpUdpAll);

    buf[0] = '\0';
    GetPrivateProfileStringA("L1_XDP", "TcpPorts", "",
                              buf, sizeof(buf), path);
    g_we.Cfg.XdpTcpCount = WeParsePorts(buf, g_we.Cfg.XdpTcpPorts,
                                         WE_MAX_PORTS, &g_we.Cfg.XdpTcpAll);

    /* ─── [L2_Npcap] ─── */
    g_we.Cfg.NpcapEnabled      = GetPrivateProfileIntA("L2_Npcap", "Enabled", 1, path) ? 1 : 0;
    g_we.Cfg.NpcapPromiscuous  = GetPrivateProfileIntA("L2_Npcap", "Promiscuous", 0, path) ? 1 : 0;
    g_we.Cfg.NpcapBufferSizeMB = GetPrivateProfileIntA("L2_Npcap", "BufferSizeMB", 16, path);

    buf[0] = '\0';
    GetPrivateProfileStringA("L2_Npcap", "UdpPorts", "",
                              buf, sizeof(buf), path);
    g_we.Cfg.NpcapUdpCount = WeParsePorts(buf, g_we.Cfg.NpcapUdpPorts,
                                           WE_MAX_PORTS, &g_we.Cfg.NpcapUdpAll);

    buf[0] = '\0';
    GetPrivateProfileStringA("L2_Npcap", "TcpPorts", "",
                              buf, sizeof(buf), path);
    g_we.Cfg.NpcapTcpCount = WeParsePorts(buf, g_we.Cfg.NpcapTcpPorts,
                                           WE_MAX_PORTS, &g_we.Cfg.NpcapTcpAll);

    /* ─── [L3_WinDivert] ─── */
    g_we.Cfg.WinDivertEnabled     = GetPrivateProfileIntA("L3_WinDivert", "Enabled", 1, path) ? 1 : 0;
    g_we.Cfg.WinDivertQueueLen    = GetPrivateProfileIntA("L3_WinDivert", "QueueLen", 16384, path);
    g_we.Cfg.WinDivertQueueTimeMs = GetPrivateProfileIntA("L3_WinDivert", "QueueTimeMs", 8, path);

    buf[0] = '\0';
    GetPrivateProfileStringA("L3_WinDivert", "UdpPorts", "*",
                              buf, sizeof(buf), path);
    g_we.Cfg.WinDivertUdpCount = WeParsePorts(buf, g_we.Cfg.WinDivertUdpPorts,
                                               WE_MAX_PORTS,
                                               &g_we.Cfg.WinDivertUdpAll);

    buf[0] = '\0';
    GetPrivateProfileStringA("L3_WinDivert", "TcpPorts", "*",
                              buf, sizeof(buf), path);
    g_we.Cfg.WinDivertTcpCount = WeParsePorts(buf, g_we.Cfg.WinDivertTcpPorts,
                                               WE_MAX_PORTS,
                                               &g_we.Cfg.WinDivertTcpAll);

    /* ─── [L4_EBPF] ─── */
    g_we.Cfg.EbpfEnabled = GetPrivateProfileIntA("L4_EBPF", "Enabled", 0, path) ? 1 : 0;

    buf[0] = '\0';
    GetPrivateProfileStringA("L4_EBPF", "UdpPorts", "",
                              buf, sizeof(buf), path);
    g_we.Cfg.EbpfUdpCount = WeParsePorts(buf, g_we.Cfg.EbpfUdpPorts,
                                          WE_MAX_PORTS, &g_we.Cfg.EbpfUdpAll);

    buf[0] = '\0';
    GetPrivateProfileStringA("L4_EBPF", "TcpPorts", "",
                              buf, sizeof(buf), path);
    g_we.Cfg.EbpfTcpCount = WeParsePorts(buf, g_we.Cfg.EbpfTcpPorts,
                                          WE_MAX_PORTS, &g_we.Cfg.EbpfTcpAll);

    buf[0] = '\0';
    GetPrivateProfileStringA("L4_EBPF", "ProgramFile", "relay.ebpf",
                              buf, sizeof(buf), path);
    strncpy_s(g_we.Cfg.EbpfProgramFile, MAX_PATH, buf, _TRUNCATE);

    buf[0] = '\0';
    GetPrivateProfileStringA("L4_EBPF", "SectionName", "xdp",
                              buf, sizeof(buf), path);
    strncpy_s(g_we.Cfg.EbpfSectionName, sizeof(g_we.Cfg.EbpfSectionName),
              buf, _TRUNCATE);

    /* ─── [Bypass] ─── */
    buf[0] = '\0';
    GetPrivateProfileStringA("Bypass", "DedupUdpPorts", "",
                              buf, sizeof(buf), path);
    g_we.Cfg.DedupUdpCount = WeParsePorts(buf, g_we.Cfg.DedupUdpPorts,
                                           WE_MAX_PORTS, NULL);

    buf[0] = '\0';
    GetPrivateProfileStringA("Bypass", "DedupTcpPorts", "",
                              buf, sizeof(buf), path);
    g_we.Cfg.DedupTcpCount = WeParsePorts(buf, g_we.Cfg.DedupTcpPorts,
                                           WE_MAX_PORTS, NULL);

    buf[0] = '\0';
    GetPrivateProfileStringA("Bypass", "RateUdpPorts", "",
                              buf, sizeof(buf), path);
    g_we.Cfg.RateUdpCount = WeParsePorts(buf, g_we.Cfg.RateUdpPorts,
                                          WE_MAX_PORTS, NULL);

    buf[0] = '\0';
    GetPrivateProfileStringA("Bypass", "RateTcpPorts", "",
                              buf, sizeof(buf), path);
    g_we.Cfg.RateTcpCount = WeParsePorts(buf, g_we.Cfg.RateTcpPorts,
                                          WE_MAX_PORTS, NULL);

    buf[0] = '\0';
    GetPrivateProfileStringA("Bypass", "LoopUdpPorts", "",
                              buf, sizeof(buf), path);
    g_we.Cfg.LoopUdpCount = WeParsePorts(buf, g_we.Cfg.LoopUdpPorts,
                                          WE_MAX_PORTS, NULL);

    buf[0] = '\0';
    GetPrivateProfileStringA("Bypass", "LoopTcpPorts", "",
                              buf, sizeof(buf), path);
    g_we.Cfg.LoopTcpCount = WeParsePorts(buf, g_we.Cfg.LoopTcpPorts,
                                          WE_MAX_PORTS, NULL);

    buf[0] = '\0';
    GetPrivateProfileStringA("Bypass", "CakeUdpPorts", "",
                              buf, sizeof(buf), path);
    g_we.Cfg.CakeUdpCount = WeParsePorts(buf, g_we.Cfg.CakeUdpPorts,
                                          WE_MAX_PORTS, NULL);

    buf[0] = '\0';
    GetPrivateProfileStringA("Bypass", "CakeTcpPorts", "",
                              buf, sizeof(buf), path);
    g_we.Cfg.CakeTcpCount = WeParsePorts(buf, g_we.Cfg.CakeTcpPorts,
                                          WE_MAX_PORTS, NULL);
    /* ─── [GamingBypass] ─── */
    g_we.Cfg.GamingBypassEnabled = GetPrivateProfileIntA(
        "GamingBypass", "Enabled", 1, path) ? 1 : 0;

    buf[0] = '\0';
    GetPrivateProfileStringA("GamingBypass", "InboundPorts", "",
                              buf, sizeof(buf), path);
    g_we.Cfg.GamingInPortCount = WeParsePorts(
        buf, g_we.Cfg.GamingInPorts, WE_MAX_GAMING_PORTS, NULL);

    buf[0] = '\0';
    GetPrivateProfileStringA("GamingBypass", "OutboundPorts", "",
                              buf, sizeof(buf), path);
    g_we.Cfg.GamingOutPortCount = WeParsePorts(
        buf, g_we.Cfg.GamingOutPorts, WE_MAX_GAMING_PORTS, NULL);


    /* ─── [Dispatch] ─── */
    g_we.Cfg.DispatchMode       = GetPrivateProfileIntA("Dispatch", "Mode", 1, path);
    g_we.Cfg.ConflictResolution = GetPrivateProfileIntA("Dispatch", "ConflictResolution", 1, path);

    buf[0] = '\0';
    GetPrivateProfileStringA("Dispatch", "Order", "xdp, npcap, windivert, ebpf",
                              buf, sizeof(buf), path);
    g_we.Cfg.DispatchOrderCount = WeParseEngineOrder(
        buf, g_we.Cfg.DispatchOrder, WE_MAX_ORDER_ITEMS);

    /* ─── [PacketInfo] ─── */
    g_we.Cfg.PacketInfoEnabled       = GetPrivateProfileIntA("PacketInfo", "Enabled", 1, path) ? 1 : 0;
    g_we.Cfg.PacketInfoRingSize      = GetPrivateProfileIntA("PacketInfo", "RingSize", 4096, path);
    g_we.Cfg.PacketInfoStoreMode     = GetPrivateProfileIntA("PacketInfo", "StoreMode", 1, path);
    g_we.Cfg.PacketInfoMaxAgeSec     = GetPrivateProfileIntA("PacketInfo", "MaxAgeSec", 300, path);

    g_we.Cfg.PacketInfoStoreSrcIP    = GetPrivateProfileIntA("PacketInfo", "StoreSrcIP", 1, path) ? 1 : 0;
    g_we.Cfg.PacketInfoStoreDstIP    = GetPrivateProfileIntA("PacketInfo", "StoreDstIP", 1, path) ? 1 : 0;
    g_we.Cfg.PacketInfoStoreSrcPort  = GetPrivateProfileIntA("PacketInfo", "StoreSrcPort", 1, path) ? 1 : 0;
    g_we.Cfg.PacketInfoStoreDstPort  = GetPrivateProfileIntA("PacketInfo", "StoreDstPort", 1, path) ? 1 : 0;
    g_we.Cfg.PacketInfoStoreProtocol = GetPrivateProfileIntA("PacketInfo", "StoreProtocol", 1, path) ? 1 : 0;
    g_we.Cfg.PacketInfoStoreLength   = GetPrivateProfileIntA("PacketInfo", "StoreLength", 1, path) ? 1 : 0;
    g_we.Cfg.PacketInfoStoreTimestamp= GetPrivateProfileIntA("PacketInfo", "StoreTimestamp", 1, path) ? 1 : 0;
    g_we.Cfg.PacketInfoStoreEngine   = GetPrivateProfileIntA("PacketInfo", "StoreEngine", 1, path) ? 1 : 0;
    g_we.Cfg.PacketInfoStoreLayer    = GetPrivateProfileIntA("PacketInfo", "StoreLayer", 1, path) ? 1 : 0;
    g_we.Cfg.PacketInfoStoreBackend  = GetPrivateProfileIntA("PacketInfo", "StoreBackend", 1, path) ? 1 : 0;
    g_we.Cfg.PacketInfoStoreFallback = GetPrivateProfileIntA("PacketInfo", "StoreFallback", 1, path) ? 1 : 0;
    g_we.Cfg.PacketInfoStoreFlags    = GetPrivateProfileIntA("PacketInfo", "StoreFlags", 1, path) ? 1 : 0;

    return TRUE;
}

/* ============================================================ */
/* Init / Shutdown                                              */
/* ============================================================ */

BOOL WeInit(const char *config_path)
{
    char path[MAX_PATH];
    BOOL have_file = FALSE;

    if (g_we.Initialized) return TRUE;

    WeZeroMem(&g_we, sizeof(g_we));

    /* Build path */
    if (config_path && config_path[0] != '\0') {
        strncpy_s(path, sizeof(path), config_path, _TRUNCATE);
    } else {
        if (!WeBuildDefaultPath(path, sizeof(path))) {
            OutputDebugStringA("[WE] failed to build default path\n");
            g_we.Initialized = TRUE;
            g_we.Enabled = FALSE;
            return FALSE;
        }
    }

    /* Check file */
    have_file = (GetFileAttributesA(path) != INVALID_FILE_ATTRIBUTES);

    if (!have_file) {
        OutputDebugStringA("[WE] engine_config.ini not found — disabled\n");
        g_we.Initialized = TRUE;
        g_we.Enabled = FALSE;
        return FALSE;
    }

    /* Load config */
    if (!WeLoadConfig(path)) {
        OutputDebugStringA("[WE] failed to load config\n");
        g_we.Initialized = TRUE;
        g_we.Enabled = FALSE;
        return FALSE;
    }

    /* Build bitmaps */
    WeBuildBitmaps();

    g_we.Enabled = g_we.Cfg.Enabled;
    g_we.Initialized = TRUE;

    /* Initialize packet info ring */
    if (g_we.Cfg.PacketInfoEnabled) {
        WePacketInfoInit(g_we.Cfg.PacketInfoRingSize);
    }

    /* Log summary */
    {
        char log_buf[512];
        int n = _snprintf_s(log_buf, sizeof(log_buf), _TRUNCATE,
                            "[WE] initialized: enabled=%u "
                            "xdp(udp=%u tcp=%u) npcap(udp=%u tcp=%u) "
                            "wd(udp=%u tcp=%u) ebpf(udp=%u tcp=%u)\n",
                            g_we.Enabled,
                            g_we.Cfg.XdpUdpCount, g_we.Cfg.XdpTcpCount,
                            g_we.Cfg.NpcapUdpCount, g_we.Cfg.NpcapTcpCount,
                            g_we.Cfg.WinDivertUdpCount, g_we.Cfg.WinDivertTcpCount,
                            g_we.Cfg.EbpfUdpCount, g_we.Cfg.EbpfTcpCount);
        if (n > 0) OutputDebugStringA(log_buf);
    }

    return TRUE;
}

VOID WeShutdown(VOID)
{
    if (!g_we.Initialized) return;

    /* Shutdown packet info first */
    WePacketInfoShutdown();

    WeZeroMem(&g_we, sizeof(g_we));
    OutputDebugStringA("[WE] shutdown\n");
}

BOOL WeIsEnabled(VOID)
{
    return g_we.Initialized && g_we.Enabled;
}

/* ============================================================ */
/* Query: Engine for port                                       */
/* ============================================================ */

WE_ENGINE WeGetEngineForPort(UINT16 port, UINT8 protocol)
{
    if (!g_we.Initialized || !g_we.Enabled) return WE_ENGINE_NONE;

    /* Check DispatchOrder */
    for (UINT32 i = 0; i < g_we.Cfg.DispatchOrderCount; i++) {
        WE_ENGINE e = g_we.Cfg.DispatchOrder[i];

        switch (e) {
        case WE_ENGINE_XDP:
            if (!g_we.Cfg.XdpEnabled) break;
            if ((protocol == 17 && g_we.Cfg.XdpUdpAll) ||
                (protocol == 6  && g_we.Cfg.XdpTcpAll)) {
                return WE_ENGINE_XDP;
            }
            if (WeGetBit(g_we.Cfg.XdpBitmap, port))
                return WE_ENGINE_XDP;
            break;

        case WE_ENGINE_NPCAP:
            if (!g_we.Cfg.NpcapEnabled) break;
            if ((protocol == 17 && g_we.Cfg.NpcapUdpAll) ||
                (protocol == 6  && g_we.Cfg.NpcapTcpAll)) {
                return WE_ENGINE_NPCAP;
            }
            if (WeGetBit(g_we.Cfg.NpcapBitmap, port))
                return WE_ENGINE_NPCAP;
            break;

        case WE_ENGINE_WINDIVERT:
            if (!g_we.Cfg.WinDivertEnabled) break;
            if ((protocol == 17 && g_we.Cfg.WinDivertUdpAll) ||
                (protocol == 6  && g_we.Cfg.WinDivertTcpAll)) {
                return WE_ENGINE_WINDIVERT;
            }
            if (WeGetBit(g_we.Cfg.WinDivertBitmap, port))
                return WE_ENGINE_WINDIVERT;
            break;

        case WE_ENGINE_EBPF:
            if (!g_we.Cfg.EbpfEnabled) break;
            if ((protocol == 17 && g_we.Cfg.EbpfUdpAll) ||
                (protocol == 6  && g_we.Cfg.EbpfTcpAll)) {
                return WE_ENGINE_EBPF;
            }
            if (WeGetBit(g_we.Cfg.EbpfBitmap, port))
                return WE_ENGINE_EBPF;
            break;

        default:
            break;
        }
    }

    return WE_ENGINE_NONE;
}

WE_LAYER WeGetLayerForEngine(WE_ENGINE engine)
{
    switch (engine) {
    case WE_ENGINE_XDP:       return WE_LAYER_L1;
    case WE_ENGINE_NPCAP:     return WE_LAYER_L2;
    case WE_ENGINE_WINDIVERT: return WE_LAYER_L3;
    case WE_ENGINE_EBPF:      return WE_LAYER_L4;
    default:                  return WE_LAYER_NONE;
    }
}

/* ============================================================ */
/* Query: Bypass                                                */
/* ============================================================ */

BOOL WeShouldBypassDedup(UINT16 port, UINT8 protocol)
{
    if (!g_we.Initialized || !g_we.Enabled) return FALSE;
    return WeGetBit(g_we.Cfg.DedupBitmap, port);
}

BOOL WeShouldBypassRate(UINT16 port, UINT8 protocol)
{
    if (!g_we.Initialized || !g_we.Enabled) return FALSE;
    return WeGetBit(g_we.Cfg.RateBitmap, port);
}

BOOL WeShouldBypassLoop(UINT16 port, UINT8 protocol)
{
    if (!g_we.Initialized || !g_we.Enabled) return FALSE;
    return WeGetBit(g_we.Cfg.LoopBitmap, port);
}

BOOL WeShouldBypassCake(UINT16 port, UINT8 protocol)
{
    if (!g_we.Initialized || !g_we.Enabled) return FALSE;
    return WeGetBit(g_we.Cfg.CakeBitmap, port);
}

/* ============================================================ */
/* Gaming Bypass                                                */
/* ============================================================ */

BOOL WeIsGamingBypass(UINT16 port, UINT8 protocol, BOOL is_outbound)
{
    (void)protocol;  /* TCP/UDP فرقی نمی‌کنه */

    if (!g_we.Initialized || !g_we.Enabled) return FALSE;
    if (!g_we.Cfg.GamingBypassEnabled) return FALSE;

    if (is_outbound)
        return WeGetBit(g_we.Cfg.GamingOutBitmap, port);

    return WeGetBit(g_we.Cfg.GamingInBitmap, port);
}

/* ============================================================ */
/* Critical Ports                                               */
/* ============================================================ */

BOOL WeIsCriticalPort(UINT16 port, UINT8 protocol)
{
    static const UINT16 critical_udp[] = {
        53, 5353, 1900, 3702, 67, 68, 123
    };
    static const UINT16 critical_tcp[] = {
        53, 853
    };
    UINT32 i;

    if (!g_we.Initialized || !g_we.Enabled) return FALSE;

    if (protocol == 17) {
        for (i = 0; i < sizeof(critical_udp) / sizeof(critical_udp[0]); i++) {
            if (critical_udp[i] == port) return TRUE;
        }
    } else if (protocol == 6) {
        for (i = 0; i < sizeof(critical_tcp) / sizeof(critical_tcp[0]); i++) {
            if (critical_tcp[i] == port) return TRUE;
        }
    }

    return FALSE;
}

/* ============================================================ */
/* PacketInfo Ring                                              */
/* ============================================================ */

BOOL WePacketInfoInit(UINT32 ring_size)
{
    UINT32 p2;

    if (g_pi.Initialized) return TRUE;

    /* Round up to power of 2 */
    if (ring_size == 0) ring_size = 4096;
    p2 = 1;
    while (p2 < ring_size) p2 <<= 1;

    WeZeroMem(&g_pi, sizeof(g_pi));

    g_pi.RingSize = p2;
    g_pi.RingMask = p2 - 1;

    g_pi.Ring = (WE_PACKET_INFO *)HeapAlloc(
        GetProcessHeap(), HEAP_ZERO_MEMORY,
        p2 * sizeof(WE_PACKET_INFO));

    if (!g_pi.Ring) {
        OutputDebugStringA("[WE] PacketInfo alloc failed\n");
        return FALSE;
    }

    InitializeCriticalSection(&g_pi.Lock);
    g_pi.LockInit = TRUE;

    g_pi.Initialized = TRUE;

    {
        char buf[128];
        _snprintf_s(buf, sizeof(buf), _TRUNCATE,
                    "[WE] PacketInfo ring: size=%u\n", p2);
        OutputDebugStringA(buf);
    }

    return TRUE;
}

VOID WePacketInfoShutdown(VOID)
{
    if (!g_pi.Initialized) return;

    if (g_pi.LockInit) {
        DeleteCriticalSection(&g_pi.Lock);
        g_pi.LockInit = FALSE;
    }

    if (g_pi.Ring) {
        HeapFree(GetProcessHeap(), 0, g_pi.Ring);
        g_pi.Ring = NULL;
    }

    g_pi.Initialized = FALSE;
    OutputDebugStringA("[WE] PacketInfo shutdown\n");
}

VOID WePacketInfoRecord(const WE_PACKET_INFO *info)
{
    UINT32 idx;
    WE_PACKET_INFO *slot;

    if (!g_pi.Initialized || !info) return;

    /* StoreMode filter:
     *   0 = همه
     *   1 = فقط مهم (fallback, drop, critical)
     *   2 = هیچی (فقط آمار)
     */
    switch (g_we.Cfg.PacketInfoStoreMode) {
    case 0:
        break;   /* همه */
    case 1:
        if (!(info->Flags & (WE_FLAG_FALLBACK | WE_FLAG_DROPPED |
                              WE_FLAG_CRITICAL))) {
            return;
        }
        break;
    case 2:
    default:
        return;
    }

    EnterCriticalSection(&g_pi.Lock);

    idx = (UINT32)InterlockedIncrement64(&g_pi.WriteIdx) & g_pi.RingMask;
    slot = &g_pi.Ring[idx];

    *slot = *info;
    slot->Id = (UINT64)InterlockedIncrement64(&g_pi.NextId);
    slot->TimestampMs = GetTickCount64();

    InterlockedIncrement64(&g_pi.TotalRecorded);

    LeaveCriticalSection(&g_pi.Lock);
}

BOOL WeGetPacketInfo(UINT64 id, WE_PACKET_INFO *out)
{
    UINT32 i;

    if (!g_pi.Initialized || !out || id == 0) return FALSE;

    EnterCriticalSection(&g_pi.Lock);
    for (i = 0; i < g_pi.RingSize; i++) {
        if (g_pi.Ring[i].Id == id) {
            *out = g_pi.Ring[i];
            LeaveCriticalSection(&g_pi.Lock);
            return TRUE;
        }
    }
    LeaveCriticalSection(&g_pi.Lock);
    return FALSE;
}

UINT32 WeGetLastPackets(WE_PACKET_INFO *out, UINT32 max)
{
    UINT32 count = 0;
    UINT32 i;
    LONG64 write_idx;

    if (!g_pi.Initialized || !out || max == 0) return 0;

    EnterCriticalSection(&g_pi.Lock);

    write_idx = g_pi.WriteIdx;

    for (i = 0; i < g_pi.RingSize && count < max; i++) {
        UINT32 idx = (UINT32)(write_idx - 1 - i) & g_pi.RingMask;
        if (g_pi.Ring[idx].Id == 0) break;
        out[count++] = g_pi.Ring[idx];
    }

    LeaveCriticalSection(&g_pi.Lock);
    return count;
}

BOOL WeGetPacketInfoByFlow(UINT32 src_ip, UINT32 dst_ip,
                            UINT16 src_port, UINT16 dst_port,
                            UINT8 protocol,
                            WE_PACKET_INFO *out)
{
    UINT32 count;
    WE_PACKET_INFO tmp[1];

    count = WeGetPacketsByFlow(src_ip, dst_ip, src_port, dst_port,
                                protocol, tmp, 1);
    if (count == 0) return FALSE;
    *out = tmp[0];
    return TRUE;
}

UINT32 WeGetPacketsByFlow(UINT32 src_ip, UINT32 dst_ip,
                           UINT16 src_port, UINT16 dst_port,
                           UINT8 protocol,
                           WE_PACKET_INFO *out, UINT32 max)
{
    UINT32 count = 0;
    UINT32 i;
    LONG64 write_idx;

    if (!g_pi.Initialized || !out || max == 0) return 0;

    EnterCriticalSection(&g_pi.Lock);

    write_idx = g_pi.WriteIdx;

    for (i = 0; i < g_pi.RingSize && count < max; i++) {
        UINT32 idx = (UINT32)(write_idx - 1 - i) & g_pi.RingMask;
        WE_PACKET_INFO *p = &g_pi.Ring[idx];

        if (p->Id == 0) break;

        if (p->SrcIP == src_ip && p->DstIP == dst_ip &&
            p->SrcPort == src_port && p->DstPort == dst_port &&
            p->Protocol == protocol) {
            out[count++] = *p;
        }
    }

    LeaveCriticalSection(&g_pi.Lock);
    return count;
}

VOID WeGetStats(WE_STATS *out)
{
    if (!out) return;
    WeZeroMem(out, sizeof(*out));

    out->XdpTotal        = (UINT64)InterlockedCompareExchange64(&g_we.XdpTotal, 0, 0);
    out->XdpSuccess      = (UINT64)InterlockedCompareExchange64(&g_we.XdpSuccess, 0, 0);
    out->XdpFail         = (UINT64)InterlockedCompareExchange64(&g_we.XdpFailures, 0, 0);
    out->NpcapTotal      = (UINT64)InterlockedCompareExchange64(&g_we.NpcapTotal, 0, 0);
    out->NpcapSuccess    = (UINT64)InterlockedCompareExchange64(&g_we.NpcapSuccess, 0, 0);
    out->NpcapFail       = (UINT64)InterlockedCompareExchange64(&g_we.NpcapFailures, 0, 0);
    out->WinDivertTotal  = (UINT64)InterlockedCompareExchange64(&g_we.WinDivertTotal, 0, 0);
    out->WinDivertSuccess= (UINT64)InterlockedCompareExchange64(&g_we.WinDivertSuccess, 0, 0);
    out->WinDivertFail   = (UINT64)InterlockedCompareExchange64(&g_we.WinDivertFailures, 0, 0);
    out->EbpfTotal       = (UINT64)InterlockedCompareExchange64(&g_we.EbpfTotal, 0, 0);
    out->EbpfSuccess     = (UINT64)InterlockedCompareExchange64(&g_we.EbpfSuccess, 0, 0);
    out->EbpfFail        = (UINT64)InterlockedCompareExchange64(&g_we.EbpfFailures, 0, 0);
    out->FallbackCount   = (UINT64)InterlockedCompareExchange64(&g_we.FallbackCount, 0, 0);
    out->CriticalCount   = (UINT64)InterlockedCompareExchange64(&g_we.CriticalCount, 0, 0);
    out->TotalDropped    = (UINT64)InterlockedCompareExchange64(&g_we.TotalDropped, 0, 0);
}

VOID WeClearPacketInfo(VOID)
{
    if (!g_pi.Initialized) return;

    EnterCriticalSection(&g_pi.Lock);
    WeZeroMem(g_pi.Ring, g_pi.RingSize * sizeof(WE_PACKET_INFO));
    InterlockedExchange64(&g_pi.WriteIdx, 0);
    InterlockedExchange64(&g_pi.NextId, 0);
    InterlockedExchange64(&g_pi.TotalRecorded, 0);
    LeaveCriticalSection(&g_pi.Lock);
}

/* ============================================================ */
/* Names                                                        */
/* ============================================================ */

const char *WeEngineName(UINT8 engine)
{
    switch (engine) {
    case WE_ENGINE_XDP:       return "XDP";
    case WE_ENGINE_NPCAP:     return "Npcap";
    case WE_ENGINE_WINDIVERT: return "WinDivert";
    case WE_ENGINE_EBPF:      return "eBPF";
    default:                  return "None";
    }
}

const char *WeLayerName(UINT8 layer)
{
    switch (layer) {
    case WE_LAYER_L1: return "L1";
    case WE_LAYER_L2: return "L2";
    case WE_LAYER_L3: return "L3";
    case WE_LAYER_L4: return "L4";
    default:          return "None";
    }
}

const char *WeFlagsString(UINT32 flags, char *buf, UINT buf_len)
{
    int n = 0;

    if (!buf || buf_len == 0) return "";

    buf[0] = '\0';

    #define APPEND(s) do { \
        int w = _snprintf_s(buf + n, buf_len - n, _TRUNCATE, "%s ", s); \
        if (w > 0) n += w; \
    } while(0)

    if (flags & WE_FLAG_FALLBACK)      APPEND("FALLBACK");
    if (flags & WE_FLAG_BYPASS_DEDUP)  APPEND("BYPASS_DEDUP");
    if (flags & WE_FLAG_BYPASS_RATE)   APPEND("BYPASS_RATE");
    if (flags & WE_FLAG_BYPASS_LOOP)   APPEND("BYPASS_LOOP");
    if (flags & WE_FLAG_BYPASS_CAKE)   APPEND("BYPASS_CAKE");
    if (flags & WE_FLAG_DROPPED)       APPEND("DROPPED");
    if (flags & WE_FLAG_CRITICAL)      APPEND("CRITICAL");

    #undef APPEND

    if (n == 0 && buf_len > 1) buf[0] = '\0';
    return buf;
}

/* ============================================================ */
/* Debug                                                        */
/* ============================================================ */

UINT WeDumpConfig(char *buf, UINT buf_len)
{
    int n;

    if (!buf || buf_len == 0) return 0;

    n = _snprintf_s(buf, buf_len, _TRUNCATE,
                    "WE: enabled=%u\n"
                    "  XDP:       %s  udp=%u tcp=%u\n"
                    "  Npcap:     %s  udp=%u tcp=%u\n"
                    "  WinDivert: %s  udp=%u tcp=%u\n"
                    "  eBPF:      %s  udp=%u tcp=%u\n"
                    "  Dispatch:  mode=%u order=%u\n"
                    "  PacketInfo: enabled=%u ring=%u mode=%u\n",
                    g_we.Enabled,
                    g_we.Cfg.XdpEnabled ? "on " : "off",
                    g_we.Cfg.XdpUdpCount, g_we.Cfg.XdpTcpCount,
                    g_we.Cfg.NpcapEnabled ? "on " : "off",
                    g_we.Cfg.NpcapUdpCount, g_we.Cfg.NpcapTcpCount,
                    g_we.Cfg.WinDivertEnabled ? "on " : "off",
                    g_we.Cfg.WinDivertUdpCount, g_we.Cfg.WinDivertTcpCount,
                    g_we.Cfg.EbpfEnabled ? "on " : "off",
                    g_we.Cfg.EbpfUdpCount, g_we.Cfg.EbpfTcpCount,
                    g_we.Cfg.DispatchMode, g_we.Cfg.DispatchOrderCount,
                    g_we.Cfg.PacketInfoEnabled,
                    g_we.Cfg.PacketInfoRingSize,
                    g_we.Cfg.PacketInfoStoreMode);

    if (n < 0) return 0;
    return (UINT)n;
}