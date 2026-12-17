/*
 * windivert_engine.h
 *
 * Engine Config — تخصیص موتور به لایه.
 *
 * معماری لایه‌ای:
 *   L1 (Raw Ethernet) → XDP       (سریع‌ترین)
 *   L2 (NDIS/VLAN)    → Npcap     (متوسط)
 *   L3 (IP)           → WinDivert (CORE اصلی)
 *   L4 (TCP/UDP)      → eBPF      (filter)
 *
 * ★ هر موتور خودکار fallback میشه به موتور پایین‌تر
 * ★ Gateway می‌تونه از طریق API بپرسه هر بسته از کجا اومد
 */

#ifndef WINDIVERT_ENGINE_H
#define WINDIVERT_ENGINE_H

#include <winsock2.h>
#include <windows.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================ */
/* Constants                                                    */
/* ============================================================ */

#define WE_MAX_PORTS          256
#define WE_MAX_ORDER_ITEMS    8
#define WE_MAX_GAMING_PORTS   64

/* ============================================================ */
/* Engine IDs                                                   */
/* ============================================================ */

typedef enum {
    WE_ENGINE_NONE      = 0,
    WE_ENGINE_XDP       = 1,
    WE_ENGINE_NPCAP     = 2,
    WE_ENGINE_WINDIVERT = 3,
    WE_ENGINE_EBPF      = 4,
} WE_ENGINE;

/* ============================================================ */
/* Layer IDs                                                    */
/* ============================================================ */

typedef enum {
    WE_LAYER_NONE = 0,
    WE_LAYER_L1   = 1,   /* Raw Ethernet */
    WE_LAYER_L2   = 2,   /* Ethernet + VLAN */
    WE_LAYER_L3   = 3,   /* IP */
    WE_LAYER_L4   = 4,   /* TCP/UDP */
} WE_LAYER;

/* ============================================================ */
/* Flags                                                        */
/* ============================================================ */

#define WE_FLAG_FALLBACK      0x0001
#define WE_FLAG_BYPASS_DEDUP  0x0002
#define WE_FLAG_BYPASS_RATE   0x0004
#define WE_FLAG_BYPASS_LOOP   0x0008
#define WE_FLAG_BYPASS_CAKE   0x0010
#define WE_FLAG_DROPPED       0x0020
#define WE_FLAG_CRITICAL      0x0040

/* ============================================================ */
/* Dispatch Modes                                               */
/* ============================================================ */

#define WE_DISPATCH_STRICT    0   /* به ترتیب Order */
#define WE_DISPATCH_FASTEST   1   /* سریع‌ترین که match کرد */
#define WE_DISPATCH_RR        2   /* چرخشی */

/* ============================================================ */
/* Packet Info Entry — برای Gateway Query                      */
/* ============================================================ */

typedef struct {
    /* ─── Identifiers ─── */
    UINT64  Id;              /* شناسه یکتای بسته */
    UINT64  TimestampMs;     /* زمان دریافت (ms) */

    /* ─── 5-tuple ─── */
    UINT32  SrcIP;
    UINT32  DstIP;
    UINT16  SrcPort;
    UINT16  DstPort;
    UINT8   Protocol;

    /* ─── Packet ─── */
    UINT32  Length;

    /* ─── Engine Info ─── */
    UINT8   Engine;          /* WE_ENGINE_* — کدوم backend */
    UINT8   Layer;           /* WE_LAYER_* — توی چه لایه */
    UINT8   FallbackFrom;    /* اگه fallback شد، از کجا */
    UINT8   Reserved;

    UINT32  Flags;           /* WE_FLAG_* */

    /* ─── Additional ─── */
    UINT32  IfIndex;
    UINT8   Direction;       /* 0 = in, 1 = out */
    UINT8   Pad[3];
} WE_PACKET_INFO;

/* ============================================================ */
/* Stats                                                        */
/* ============================================================ */

typedef struct {
    UINT64  XdpTotal;
    UINT64  XdpSuccess;
    UINT64  XdpFail;
    UINT64  NpcapTotal;
    UINT64  NpcapSuccess;
    UINT64  NpcapFail;
    UINT64  WinDivertTotal;
    UINT64  WinDivertSuccess;
    UINT64  WinDivertFail;
    UINT64  EbpfTotal;
    UINT64  EbpfSuccess;
    UINT64  EbpfFail;
    UINT64  FallbackCount;
    UINT64  CriticalCount;
    UINT64  TotalDropped;
} WE_STATS;

/* ============================================================ */
/* Config                                                       */
/* ============================================================ */

typedef struct {
    /* ─── [Engine] ─── */
    UINT32  Enabled;

    /* ─── [L1_XDP] ─── */
    UINT32  XdpEnabled;
    UINT16  XdpUdpPorts[WE_MAX_PORTS];
    UINT32  XdpUdpCount;
    UINT16  XdpTcpPorts[WE_MAX_PORTS];
    UINT32  XdpTcpCount;
    UINT32  XdpCpuAffinity;
    UINT32  XdpNumQueues;

    /* ─── [L2_Npcap] ─── */
    UINT32  NpcapEnabled;
    UINT16  NpcapUdpPorts[WE_MAX_PORTS];
    UINT32  NpcapUdpCount;
    UINT16  NpcapTcpPorts[WE_MAX_PORTS];
    UINT32  NpcapTcpCount;
    UINT32  NpcapPromiscuous;
    UINT32  NpcapBufferSizeMB;

    /* ─── [L3_WinDivert] ─── */
    UINT32  WinDivertEnabled;
    UINT16  WinDivertUdpPorts[WE_MAX_PORTS];
    UINT32  WinDivertUdpCount;
    UINT16  WinDivertTcpPorts[WE_MAX_PORTS];
    UINT32  WinDivertTcpCount;
    UINT32  WinDivertQueueLen;
    UINT32  WinDivertQueueTimeMs;

    /* ─── [L4_EBPF] ─── */
    UINT32  EbpfEnabled;
    UINT16  EbpfUdpPorts[WE_MAX_PORTS];
    UINT32  EbpfUdpCount;
    UINT16  EbpfTcpPorts[WE_MAX_PORTS];
    UINT32  EbpfTcpCount;
    char    EbpfProgramFile[MAX_PATH];
    char    EbpfSectionName[64];

    /* ─── [Bypass] ─── */
    UINT16  DedupUdpPorts[WE_MAX_PORTS];
    UINT32  DedupUdpCount;
    UINT16  DedupTcpPorts[WE_MAX_PORTS];
    UINT32  DedupTcpCount;
    UINT16  RateUdpPorts[WE_MAX_PORTS];
    UINT32  RateUdpCount;
    UINT16  RateTcpPorts[WE_MAX_PORTS];
    UINT32  RateTcpCount;
    UINT16  LoopUdpPorts[WE_MAX_PORTS];
    UINT32  LoopUdpCount;
    UINT16  LoopTcpPorts[WE_MAX_PORTS];
    UINT32  LoopTcpCount;
    UINT16  CakeUdpPorts[WE_MAX_PORTS];
    UINT32  CakeUdpCount;
    UINT16  CakeTcpPorts[WE_MAX_PORTS];
    UINT32  CakeTcpCount;

        /* ─── [GamingBypass] ─── */
    UINT32  GamingBypassEnabled;
    UINT16  GamingInPorts[WE_MAX_GAMING_PORTS];
    UINT32  GamingInPortCount;
    UINT16  GamingOutPorts[WE_MAX_GAMING_PORTS];
    UINT32  GamingOutPortCount;
    UINT8   GamingInBitmap[8192];
    UINT8   GamingOutBitmap[8192];


    /* ─── [Dispatch] ─── */
    UINT32  DispatchMode;
    WE_ENGINE DispatchOrder[WE_MAX_ORDER_ITEMS];
    UINT32  DispatchOrderCount;
    UINT32  ConflictResolution;

    /* ─── [PacketInfo] ─── */
    UINT32  PacketInfoEnabled;
    UINT32  PacketInfoRingSize;
    UINT32  PacketInfoStoreMode;
    UINT32  PacketInfoMaxAgeSec;
    UINT32  PacketInfoStoreSrcIP;
    UINT32  PacketInfoStoreDstIP;
    UINT32  PacketInfoStoreSrcPort;
    UINT32  PacketInfoStoreDstPort;
    UINT32  PacketInfoStoreProtocol;
    UINT32  PacketInfoStoreLength;
    UINT32  PacketInfoStoreTimestamp;
    UINT32  PacketInfoStoreEngine;
    UINT32  PacketInfoStoreLayer;
    UINT32  PacketInfoStoreBackend;
    UINT32  PacketInfoStoreFallback;
    UINT32  PacketInfoStoreFlags;

    /* ─── Bitmaps (built after load) ─── */
    UINT8   XdpBitmap[8192];
    UINT8   NpcapBitmap[8192];
    UINT8   WinDivertBitmap[8192];
    UINT8   EbpfBitmap[8192];
    UINT8   DedupBitmap[8192];
    UINT8   RateBitmap[8192];
    UINT8   LoopBitmap[8192];
    UINT8   CakeBitmap[8192];

    /* ─── "*" flags (اگه پورت * بود) ─── */
    BOOL    XdpUdpAll;
    BOOL    XdpTcpAll;
    BOOL    NpcapUdpAll;
    BOOL    NpcapTcpAll;
    BOOL    WinDivertUdpAll;
    BOOL    WinDivertTcpAll;
    BOOL    EbpfUdpAll;
    BOOL    EbpfTcpAll;
} WE_CONFIG;

/* ============================================================ */
/* Lifecycle                                                    */
/* ============================================================ */

/*
 * Initialize engine module from config.
 *
 * config_path: مسیر کامل فایل engine_config.ini
 *              اگه NULL بده، از <dll_dir>\..\..\PacketConfig\engine_config.ini
 */
BOOL WeInit(const char *config_path);
VOID WeShutdown(VOID);

BOOL WeIsEnabled(VOID);

/* ============================================================ */
/* Query — سریع و lock-free                                    */
/* ============================================================ */

/*
 * توی چه engine‌ای این پورت پردازش میشه؟
 */
WE_ENGINE WeGetEngineForPort(UINT16 port, UINT8 protocol);

/*
 * توی چه لایه‌ای این پورت پردازش میشه؟
 */
WE_LAYER WeGetLayerForEngine(WE_ENGINE engine);

/*
 * Bypass checks
 */
BOOL WeShouldBypassDedup(UINT16 port, UINT8 protocol);
BOOL WeShouldBypassRate(UINT16 port, UINT8 protocol);
BOOL WeShouldBypassLoop(UINT16 port, UINT8 protocol);
BOOL WeShouldBypassCake(UINT16 port, UINT8 protocol);

/*
 * ★ Gaming Bypass — آیا این پورت از dedup/rate/loop آزاد باشه؟
 *
 * is_outbound = TRUE  → چک OutboundPorts (LAN→WAN)
 * is_outbound = FALSE → چک InboundPorts  (WAN→LAN)
 */
BOOL WeIsGamingBypass(UINT16 port, UINT8 protocol, BOOL is_outbound);

/*
 * Critical ports — هرگز فیلتر نمیشن.
 * TRUE = این پورت critical هست
 */
BOOL WeIsCriticalPort(UINT16 port, UINT8 protocol);


/* ============================================================ */
/* Packet Info — Query API (برای Gateway)                       */
/* ============================================================ */

/*
 * Initialize PacketInfo ring buffer.
 * Called automatically by WeInit if enabled.
 */
BOOL WePacketInfoInit(UINT32 ring_size);
VOID WePacketInfoShutdown(VOID);

/*
 * Record a packet (called by engine internally).
 */
VOID WePacketInfoRecord(const WE_PACKET_INFO *info);

/*
 * Get packet info by ID.
 */
BOOL WeGetPacketInfo(UINT64 id, WE_PACKET_INFO *out);

/*
 * Get the last N packet infos (newest first).
 * Returns تعداد واقعی.
 */
UINT32 WeGetLastPackets(WE_PACKET_INFO *out, UINT32 max);

/*
 * Get the newest packet info for a specific flow.
 */
BOOL WeGetPacketInfoByFlow(UINT32 src_ip, UINT32 dst_ip,
                            UINT16 src_port, UINT16 dst_port,
                            UINT8 protocol,
                            WE_PACKET_INFO *out);

/*
 * Get all packets for a flow (newest first).
 */
UINT32 WeGetPacketsByFlow(UINT32 src_ip, UINT32 dst_ip,
                           UINT16 src_port, UINT16 dst_port,
                           UINT8 protocol,
                           WE_PACKET_INFO *out, UINT32 max);

/*
 * Get stats.
 */
VOID WeGetStats(WE_STATS *out);

/*
 * Clear the packet info ring.
 */
VOID WeClearPacketInfo(VOID);

/* ============================================================ */
/* Names — برای نمایش                                        */
/* ============================================================ */

const char *WeEngineName(UINT8 engine);
const char *WeLayerName(UINT8 layer);
const char *WeFlagsString(UINT32 flags, char *buf, UINT buf_len);

/* ============================================================ */
/* Debug                                                        */
/* ============================================================ */

UINT WeDumpConfig(char *buf, UINT buf_len);

#ifdef __cplusplus
}
#endif

#endif /* WINDIVERT_ENGINE_H */