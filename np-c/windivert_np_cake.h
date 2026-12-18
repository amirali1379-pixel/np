/*
 * windivert_np_cake.h
 *
 * NP-side CAKE — Common Applications Kept Enhanced
 * Based on Linux sch_cake (by Jonathan Morton, Toke Høiland-Jørgensen)
 *
 * ★ این ماژول کاملاً مستقل از QoS Engine (WqeProcessBridge) کار می‌کنه.
 *   هیچ اطلاعاتی به QoS نمی‌فرسته و از QoS چیزی دریافت نمی‌کنه.
 *   فقط از BBR (BtlBw) و Bufferbloat (severity) استفاده می‌کنه.
 *
 * تکنیک‌های پیاده‌سازی‌شده (next-level، مطابق Linux sch_cake):
 *
 *   1. COBALT AQM — ترکیب CoDel + BLUE (RFC 8289 + BLUE)
 *      - CoDel: sojourn-time-based drop
 *      - BLUE:  occupancy-based drop when queue stays full
 *      - نتیجه: سریع‌تر converge می‌شه نسبت به CoDel خالص
 *
 *   2. Deficit-mode shaper — NOT token bucket
 *      - بر اساس time deficit (نه token accumulation)
 *      - burst فقط به hardware latency بستگی داره (نه bucket size)
 *      - sub-millisecond burst ممکنه
 *
 *   3. Time-per-byte measurement
 *      - convert bytes-per-second → time-per-byte
 *      - scheduling = multiply-accumulate (نه division)
 *      - سریع‌تر روی CPUهای ضعیف
 *
 *   4. DRR++ (Deficit Round Robin++)
 *      - sparse flow boosting: flow با few packets quantum bonus می‌گیره
 *      - bulk flow penalization: flow با 많ا packets quantum کمتر می‌گیره
 *      - نتیجه: latency بازی همیشه پایین حتی وسط دانلود
 *
 *   5. 8-way set-associative hashing
 *      - هر flow در 8 slot احتمالی قرار می‌گیره
 *      - استفاده از sentinel (نه LRU) برای slot selection
 *      - hash collision تقریباً حذف می‌شه
 *
 *   6. Soft admission control (per-tin bandwidth threshold)
 *      - هر tin یه bandwidth threshold داره (مثلاً Voice = 1/4 link)
 *      - اگه tin بیشتر از threshold مصرف کنه، priority demote می‌شه
 *      - جلوگیری از starvation attack
 *
 *   7. Autorate-ingress
 *      - تخمین خودکار ظرفیت لینک از روی ترافیک دریافتی
 *      - مناسب cellular links با کیفیت متغیر
 *
 *   8. Split GSO
 *      - split کردن GSO packets بزرگ به قطعات کوچک‌تر
 *      - fairness بهتر بین flows
 *
 *   9. Memlimit
 *      - محدودیت memory per queue
 *      - جلوگیری از OOM
 *
 *  10. Fwmark
 *      - استفاده از firewall mark برای classification
 *      - skip DSCP-based classification
 *
 *  11. Sparse flow boosting (در DRR++)
 *      - flow با <8 packets در صف، quantum × 2 می‌گیره
 *      - gaming/voice همیشه first-class
 *
 *  12. Per-flow CoDel (per-flow COBALT دقیق‌تر)
 *      - هر flow state COBALT خودش رو داره
 *      - independence بین flows
 *
 *  13. Per-host fairness (NAT-aware)
 *      - host buckets با DRR
 *      - NAT ingress/egress hash
 *
 *  14. Triple isolation (flow + src host + dst host)
 *      - جلوگیری از یک host که همه‌ی flows رو اشغال کنه
 *
 *  15. Diffserv tins (8 levels)
 *      - DSCP → tin mapping
 *      - 8 tins با priority 0 (highest) تا 7 (lowest)
 *      - presets: besteffort / diffserv3 / diffserv4 / diffserv8
 *
 *  16. ACK filtering (per-flow dedup با budget)
 *      - aggressive mode: drop small ACKs
 *      - budget-based: max N ACKs per second
 *
 *  17. Overhead compensation
 *      - Ethernet / DOCSIS / PPPoE / VLAN / LTE / VDSL
 *      - PTM (64b/65b) / ATM (53-byte cells)
 *
 *  18. MPU (Minimum Packet Unit, default 64)
 *
 *  19. Adaptive quantum (BDP-based)
 *      - quantum = (bw × rtt) / hosts
 *      - خودکار با تغییر bandwidth
 *
 *  20. Perturbation (setkey هر 10 ثانیه)
 *      - reseed hash برای rebalance
 *
 *  21. ECN marking (به جای drop، وقتی ECN-capable)
 *
 *  22. NAT wash (scrub DSCP از outside-NAT packets)
 *
 *  23. Weighted DRR per tin
 *      - weight هر tin بسته به threshold exceeded یا نه
 *
 *  24. Time-based calculations (نه packet-based)
 *      - دقیق‌تر با توجه به متغیر بودن packet size
 *
 * Pipeline:
 *   WdnpCakeProcess()  → enqueue + ack filter + COBALT + tin assignment
 *   WdnpCakeDequeue()  → DRR++ + tin priority + deficit-mode pacing
 *   WdnpCakeTick()     → perturbation + flow expire + autorate + BB sync
 *
 * Packet ownership: NONE (فقط metadata و timing)
 *
 * Copyright (c) 2024-2025
 * SPDX-License-Identifier: MIT
 */

#ifndef __WINDIVERT_NP_CAKE_H
#define __WINDIVERT_NP_CAKE_H

#include "windivert_np.h"
#include "windivert_np_config.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================ */
/* Constants                                                     */
/* ============================================================ */

#define WDNP_CAKE_DEFAULT_FLOWS          1024u
#define WDNP_CAKE_DEFAULT_HOSTS          256u
#define WDNP_CAKE_MIN_FLOWS              32u
#define WDNP_CAKE_MAX_FLOWS              65536u
#define WDNP_CAKE_MAX_HOSTS              8192u

#define WDNP_CAKE_DEFAULT_FLOW_QUANTUM   1514u   /* MTU */
#define WDNP_CAKE_DEFAULT_HOST_QUANTUM   1514u
#define WDNP_CAKE_MIN_QUANTUM            256u
#define WDNP_CAKE_MAX_QUANTUM            65536u
#define WDNP_CAKE_MAX_DEFICIT            (4 * WDNP_CAKE_MAX_QUANTUM)
#define WDNP_CAKE_BULK_THRESHOLD         64u      /* flows > this many pkts = bulk */

#define WDNP_CAKE_DEFAULT_FLOW_LIMIT     8u       /* packets per flow */
#define WDNP_CAKE_DEFAULT_HOST_LIMIT     256u     /* flows per host */
#define WDNP_CAKE_DEFAULT_MEMLIMIT_KB    16384u   /* 16 MB default */

#define WDNP_CAKE_COBALT_TARGET_MS       5u
#define WDNP_CAKE_COBALT_INTERVAL_MS     100u

/* BLUE parameters (CAKE's COBALT) */
#define WDNP_CAKE_BLUE_TIMER_MS          100u     /* BLUE update interval */
#define WDNP_CAKE_BLUE_INCREMENT         2u       /* BLUE p_inc */
#define WDNP_CAKE_BLUE_DECREMENT         1u       /* BLUE p_dec */
#define WDNP_CAKE_BLUE_MAX_PROB          65535u   /* max drop probability */

/* DRR++ sparse flow boosting */
#define WDNP_CAKE_SPARSE_THRESHOLD       8u       /* flows < this many pkts = sparse */
#define WDNP_CAKE_SPARSE_BONUS           2u       /* sparse flow gets quantum × 2 */
#define WDNP_CAKE_BULK_PENALTY           1u       /* bulk flow gets quantum / 2 (via shift) */

/* Deficit-mode shaper */
#define WDNP_CAKE_TIME_PER_BYTE_SHIFT    16u      /* fixed-point shift for time-per-byte */

/* Soft admission control — per-tin bandwidth thresholds */
#define WDNP_CAKE_TIN_BW_THRESHOLD_VOICE     25u   /* 1/4 of link */
#define WDNP_CAKE_TIN_BW_THRESHOLD_VIDEO     75u   /* 3/4 of link */
#define WDNP_CAKE_TIN_BW_THRESHOLD_BE        93u   /* 15/16 of link */
#define WDNP_CAKE_TIN_BW_THRESHOLD_BULK     100u  /* unlimited */

/* 8-way set-associative hashing */
#define WDNP_CAKE_WAYS                     8u
#define WDNP_CAKE_PROBE_LIMIT              8u     /* == WAYS */

/* Autorate-ingress */
#define WDNP_CAKE_AUTORATE_INTERVAL_MS     500u
#define WDNP_CAKE_AUTORATE_WINDOW_MS       2000u
#define WDNP_CAKE_AUTORATE_HEADROOM_PCT    90u   /* 90% of measured → set shaping */

#define WDNP_CAKE_TINS                    8u
#define WDNP_CAKE_ACK_BUDGET_DEFAULT      64u
#define WDNP_CAKE_ACK_BURST_MAX           3u
#define WDNP_CAKE_ACK_BURST_WIN_US        200u
#define WDNP_CAKE_PERTURB_INTERVAL_MS     10000u

/* ============================================================ */
/* Diffserv modes                                                */
/* ============================================================ */

#define WDNP_CAKE_DIFFSERV_NONE          0u
#define WDNP_CAKE_DIFFSERV_3TIN          1u
#define WDNP_CAKE_DIFFSERV_4TIN          2u
#define WDNP_CAKE_DIFFSERV_8TIN          3u
#define WDNP_CAKE_DIFFSERV_BESTEFFORT    4u

/* ============================================================ */
/* Isolation modes (triple isolation)                            */
/* ============================================================ */

#define WDNP_CAKE_ISO_NONE               0u
#define WDNP_CAKE_ISO_FLOW               1u
#define WDNP_CAKE_ISO_SRCHOST            2u
#define WDNP_CAKE_ISO_DSTHOST            3u
#define WDNP_CAKE_ISO_HOSTS              4u
#define WDNP_CAKE_ISO_FLOWS              5u
#define WDNP_CAKE_ISO_DUAL_SRC           6u
#define WDNP_CAKE_ISO_DUAL_DST           7u
#define WDNP_CAKE_ISO_TRIPLE             8u
#define WDNP_CAKE_ISO_TRIPLE_PLUS        9u
#define WDNP_CAKE_ISO_HOST_FLOW          10u

/* ============================================================ */
/* NAT modes                                                     */
/* ============================================================ */

#define WDNP_CAKE_NAT_OFF                0u
#define WDNP_CAKE_NAT_WASH               1u
#define WDNP_CAKE_NAT_INGRESS            2u
#define WDNP_CAKE_NAT_EGRESS             3u

/* ============================================================ */
/* ACK filter modes                                              */
/* ============================================================ */

#define WDNP_CAKE_ACKFILTER_OFF          0u
#define WDNP_CAKE_ACKFILTER_ACKS         1u
#define WDNP_CAKE_ACKFILTER_ACKS_AGGR    2u

/* ============================================================ */
/* Overhead presets                                              */
/* ============================================================ */

#define WDNP_CAKE_OH_NONE                0
#define WDNP_CAKE_OH_ETHERNET            (-6)
#define WDNP_CAKE_OH_DOCSIS              (-18)
#define WDNP_CAKE_OH_PPPOE               (-8)
#define WDNP_CAKE_OH_VLAN                (-24)
#define WDNP_CAKE_OH_CONSERVATIVE        20
#define WDNP_CAKE_OH_RAW                  0

/* PTM/ATM framing modes */
#define WDNP_CAKE_PTM_OFF                0u
#define WDNP_CAKE_PTM_PTM                1u       /* 64b/65b encoding */
#define WDNP_CAKE_PTM_ATM                2u       /* 53-byte cells, 48 payload */

/* ============================================================ */
/* DSCP constants                                                */
/* ============================================================ */

#define WDNP_DSCP_CS0                    0x00
#define WDNP_DSCP_CS1                    0x08
#define WDNP_DSCP_CS2                    0x10
#define WDNP_DSCP_CS3                    0x18
#define WDNP_DSCP_CS4                    0x20
#define WDNP_DSCP_CS5                    0x28
#define WDNP_DSCP_CS6                    0x30
#define WDNP_DSCP_CS7                    0x38
#define WDNP_DSCP_EF                     0xB8
#define WDNP_DSCP_AF11                   0x0A
#define WDNP_DSCP_AF12                   0x0C
#define WDNP_DSCP_AF13                   0x0E
#define WDNP_DSCP_AF21                   0x12
#define WDNP_DSCP_AF22                   0x14
#define WDNP_DSCP_AF23                   0x16
#define WDNP_DSCP_AF31                   0x1A
#define WDNP_DSCP_AF32                   0x1C
#define WDNP_DSCP_AF33                   0x1E
#define WDNP_DSCP_AF41                   0x22
#define WDNP_DSCP_AF42                   0x24
#define WDNP_DSCP_AF43                   0x26

/* ============================================================ */
/* Forward declarations                                          */
/* ============================================================ */

typedef struct WDNP_CAKE_S WDNP_CAKE;

/* ============================================================ */
/* COBALT AQM state (CoDel + BLUE combined)                    */
/* ============================================================ */

/*
 * COBALT is CAKE's AQM algorithm — a hybrid of CoDel and BLUE.
 *
 * CoDel part:
 *   - Drop based on sojourn time (packet residence in queue)
 *   - Enter dropping state after interval above target
 *   - Drop every Nth packet while in dropping state
 *
 * BLUE part:
 *   - Track queue occupancy (not just sojourn)
 *   - If queue stays full, increment drop probability
 *   - If queue drains, decrement drop probability
 *   - This catches cases where sojourn is low but queue is full
 *
 * Combined (COBALT):
 *   - Either signal can trigger a drop
 *   - BLUE provides faster response to sustained congestion
 *   - CoDel prevents drops during transient sojourn spikes
 */

typedef struct {
    /* ─── CoDel state ─── */
    UINT64       FirstAboveMs;        /* when sojourn first exceeded target */
    UINT64       NextDropMs;          /* when to drop next in dropping state */
    UINT32       DropCount;           /* drops in current dropping episode */
    BOOL         Dropping;            /* currently in dropping state */
    UINT32       TargetMs;
    UINT32       IntervalMs;

    /* ─── BLUE state ─── */
    UINT32       BlueProb;            /* current drop probability (0..65535) */
    UINT64       LastBlueUpdateMs;    /* last BLUE timer tick */
    BOOL         QueueWasFull;       /* queue was full at last check */

    /* ─── Stats ─── */
    UINT64       TotalDrops;
    UINT64       TotalMarks;
    UINT32       DropEpisodes;
} WDNP_CAKE_COBALT;

/* ============================================================ */
/* DRR++ state (per-flow)                                       */
/* ============================================================ */

/*
 * DRR++ improves on basic DRR by:
 *   1. Sparse flow boosting — flows with few packets get bonus quantum
 *      (so latency-sensitive flows with sparse traffic get serviced first)
 *   2. Bulk flow penalization — flows with many packets get reduced quantum
 *      (so a heavy bulk flow can't starve others)
 *   3. Deficit accumulation across dequeue rounds
 */

typedef struct {
    INT64        Deficit;            /* accumulated credit (signed) */
    UINT32       Quantum;            /* base quantum (per round) */
    UINT32       PacketsQueued;      /* for sparse/bulk detection */
    BOOL         SparseBoostActive;  /* currently getting bonus */
    UINT64       RoundsSinceActive;  /* rounds since last packet dequeued */
} WDNP_CAKE_DRR_FLOW;

typedef struct {
    INT64        Deficit;
    UINT32       Quantum;
    BOOL         Demoted;            /* tin exceeded bandwidth threshold */
    UINT64       BytesThisInterval;  /* for soft admission control */
    UINT64       LastIntervalMs;
} WDNP_CAKE_DRR_HOST;

typedef struct {
    INT64        Deficit;
    UINT32       Quantum;
    UINT32       Weight;              /* base weight (e.g., Voice=4, BE=1) */
    UINT32       EffectiveWeight;    /* adjusted by soft admission */
    BOOL         Demoted;            /* tin exceeded bandwidth threshold */
    UINT64       BytesThisInterval;
    UINT64       LastIntervalMs;
    UINT32       BandwidthThresholdPct;  /* e.g., Voice=25, BE=93 */
} WDNP_CAKE_DRR_TIN;

/* ============================================================ */
/* Deficit-mode shaper state                                    */
/* ============================================================ */

/*
 * Deficit-mode shaper (NOT token bucket):
 *   - Time-per-byte stored as fixed-point (shift = 16)
 *   - Schedule next transmission time, not accumulate tokens
 *   - Burst size = hardware latency only (no manual bucket)
 *   - Watchdog timer for pacing
 *
 * Time-per-byte: convert "bytes per second" to "nanoseconds per byte"
 *   time_per_byte_ns = 1e9 / bytes_per_second
 *   transmit_time_ns = packet_bytes × time_per_byte_ns
 *
 * Implementation: store as fixed-point (16.16) for fast multiply
 */

typedef struct {
    UINT64       TimePerByteNs;      /* fixed-point: ns per byte (16.16) */
    UINT64       NextTxTimeNs;       /* earliest next transmission time */
    UINT64       LastTxTimeNs;       /* last transmission time */
    BOOL         InDeficit;          /* currently pacing (not quiescent) */
    UINT64       TotalBytesShaped;
    UINT64       TotalPaceEvents;
} WDNP_CAKE_SHAPER;

/* ============================================================ */
/* Autorate-ingress state                                       */
/* ============================================================ */

typedef struct {
    BOOL         Enabled;
    UINT64       WindowStartMs;
    UINT64       BytesInWindow;
    UINT64       LastEstimateBps;
    UINT64       LastUpdateMs;
    UINT64       HeadroomPct;        /* e.g., 90 → use 90% of measured */
} WDNP_CAKE_AUTORATE;

/* ============================================================ */
/* Autorate calibration state                            f       */
/* ============================================================ */

typedef struct {
    BOOL     LockedIn;           /* rate locked in */
    UINT64   LockedAt;           /* lock timestamp */
    UINT64   WindowStartMs;
    UINT64   WindowBytesIn;
    UINT64   WindowBytesOut;
    UINT64   PeakInBps;
    UINT64   PeakOutBps;
    UINT64   PeakInAt;
    UINT64   PeakOutAt;
} WDNP_CAKE_AUTOCAL;


/* ============================================================ */
/* Config                                                        */
/* ============================================================ */

typedef struct {
    /* ─── Sizing ─── */
    UINT32  MaxFlows;
    UINT32  MaxHosts;
    UINT32  FlowLimit;
    UINT32  HostLimit;
    UINT32  FlowQuantum;
    UINT32  HostQuantum;
    UINT32  MemLimitKb;

    /* ─── Modes ─── */
    UINT8   DiffservMode;
    UINT8   IsolationMode;
    UINT8   NatMode;
    UINT8   AckFilterMode;

    /* ─── COBALT AQM ─── */
    UINT32  CobaltTargetMs;
    UINT32  CobaltIntervalMs;
    BOOL    EcnEnabled;

    /* ─── Shaping ─── */
    UINT64  BandwidthBps;
    UINT32  RttMs;
    BOOL    AutorateIngress;

    /* ─── Compensation ─── */
    INT16   OverheadBytes;
    UINT8   PtmMode;
    BOOL    EnableMpu;
    UINT16  MpuBytes;
    BOOL    SplitGso;

    /* ─── ACK filter ─── */
    UINT32  AckBudgetPerSec;

    /* ─── DSCP wash (NAT) ─── */
    BOOL    WashDscp;

    /* ─── Fwmark ─── */
    UINT32  FwmarkMask;          /* 0 = disabled */

    /* ─── Master ─── */
    BOOL    Enabled;

    /* ─── Auto-calibration (★ new) ─── */
    BOOL    AutoCalibrate;

    /* ─── Coordination (read-only inputs from siblings) ─── */
    volatile LONG64 BbrBtlBwBps;
    volatile LONG64 BufferbloatSeverity;     /* 0..100 */
} WDNP_CAKE_CONFIG;

/* ============================================================ */
/* Tin state                                                     */
/* ============================================================ */

typedef struct {
    UINT8    TinIndex;
    UINT8    Priority;             /* 0 = highest */
    UINT8    _pad[2];
    UINT32   Quantum;
    UINT32   Weight;
    UINT32   EffectiveWeight;      /* ★ اضافه شد — adjusted by soft admission */
    UINT32   FlowQuantum;

    /* ─── Soft admission control ─── */
    UINT32   BandwidthThresholdPct;  /* e.g., Voice=25, BE=93 */
    BOOL     Demoted;                /* exceeded threshold → demote priority */
    UINT64   BytesThisInterval;
    UINT64   LastIntervalMs;

    /* ─── Stats ─── */
    UINT64   BytesSent;
    UINT64   PacketsSent;
    UINT64   Drops;
    UINT64   Marks;
    UINT32   FlowCount;
    UINT32   ActiveFlows;

    /* ─── DRR ─── */
    INT64    Deficit;
    WDNP_CAKE_DRR_TIN Drr;
} WDNP_CAKE_TIN;

/* ============================================================ */
/* Per-flow state                                                */
/* ============================================================ */

typedef struct WDNP_CAKE_FLOW_S {
    UINT32       Hash;
    UINT32       HostIdx;
    UINT8        Tin;
    UINT8        InUse;
    UINT8        _pad[2];

    /* ─── Packet queue (linked list) ─── */
    struct WDNP_CAKE_PKT_NODE_S *Head;
    struct WDNP_CAKE_PKT_NODE_S *Tail;
    UINT32       LenPkts;
    UINT64       LenBytes;

    /* ─── COBALT AQM (per-flow) ─── */
    WDNP_CAKE_COBALT Cobalt;

    /* ─── DRR++ ─── */
    WDNP_CAKE_DRR_FLOW Drr;

    /* ─── Timing ─── */
    UINT64       FirstSeenMs;
    UINT64       LastEnqueueMs;
    UINT64       LastDequeueMs;

    /* ─── ACK filter (per-flow dedup) ─── */
    UINT64       LastAckMs;
    UINT32       LastAckSeq;
    UINT32       AckCountInWindow;

    /* ─── Stats ─── */
    UINT64       Enqueued;
    UINT64       Dequeued;
    UINT64       Dropped;
    UINT64       Marked;
    UINT32       PeakLen;

    /* ─── Active list ─── */
    UINT32       NextActive;
    UINT32       PrevActive;
} WDNP_CAKE_FLOW;

/* ============================================================ */
/* Per-host state                                                */
/* ============================================================ */

typedef struct {
    UINT32       Ip;
    UINT32       Hash;
    UINT8        InUse;
    UINT8        _pad[3];

    /* ─── Per-tin flow lists ─── */
    UINT32       TinHead[WDNP_CAKE_TINS];
    UINT32       TinTail[WDNP_CAKE_TINS];
    UINT16       TinActive[WDNP_CAKE_TINS];

    /* ─── Stats ─── */
    UINT64       Bytes;
    UINT64       Packets;
    UINT32       FlowCount;
    UINT32       FlowCountPeak;

    /* ─── DRR per host ─── */
    WDNP_CAKE_DRR_HOST Drr;

    /* ─── Timing ─── */
    UINT64       FirstSeenMs;
    UINT64       LastSeenMs;
} WDNP_CAKE_HOST;

/* ============================================================ */
/* Packet node (queued packet)                                   */
/* ============================================================ */

typedef struct WDNP_CAKE_PKT_NODE_S {
    UINT8            *PktData;        /* ★ CAKE owns this — caller must NOT free */
    UINT32           PktLen;
    UINT64           EnqueueMs;
    UINT32           FlowHash;
    UINT64           ContextId; /* opaque caller cookie, preserved per queued packet */
    UINT8            Dscp;
    UINT8            Tin;
    UINT8            IsAck;
    UINT8            IsEcn;
    UINT32           AdjustedLen;
    struct WDNP_CAKE_PKT_NODE_S *Next;
} WDNP_CAKE_PKT_NODE;

/* ============================================================ */
/* Statistics                                                    */
/* ============================================================ */

typedef struct {
    /* ─── Global ─── */
    UINT64  Enqueued;
    UINT64  Dequeued;
    UINT64  Dropped;
    UINT64  Marked;
    UINT64  Paced;
    UINT32  QueueLenPkts;
    UINT64  QueueLenBytes;
    UINT32  MemUsageKb;

    /* ─── Hosts/flows ─── */
    UINT32  HostsActive;
    UINT32  HostsTotal;
    UINT32  FlowsActive;
    UINT32  FlowsTotal;
    UINT32  FlowsBacklog;
    UINT32  SparseFlows;            /* flows getting sparse boost */
    UINT32  BulkFlows;              /* flows getting bulk penalty */

    /* ─── Per-tin ─── */
    UINT64  TinBytes[WDNP_CAKE_TINS];
    UINT64  TinPackets[WDNP_CAKE_TINS];
    UINT64  TinDrops[WDNP_CAKE_TINS];
    UINT64  TinMarks[WDNP_CAKE_TINS];
    UINT32  TinFlows[WDNP_CAKE_TINS];
    BOOL    TinDemoted[WDNP_CAKE_TINS];

    /* ─── ACK filter ─── */
    UINT64  AcksSeen;
    UINT64  AcksFiltered;
    UINT32  AckBudgetRemaining;

    /* ─── COBALT ─── */
    UINT64  CobaltDrops;
    UINT64  CobaltMarks;
    UINT32  BlueDropProb;

    /* ─── DSCP wash ─── */
    UINT32  DscpWashCount;

    /* ─── Shaping ─── */
    UINT64  ConfiguredBwBps;
    UINT64  EffectiveBwBps;
    UINT32  CurrentRttMs;
	
    UINT8   BufferbloatSeverity;

    /* ─── Autorate ─── */
    UINT64  AutorateEstimateBps;
    BOOL    AutorateEnabled;
} WDNP_CAKE_STATS;

/* ============================================================ */
/* API                                                           */
/* ============================================================ */

/* ─── Lifecycle ─── */
BOOL   WdnpCakeInit(WDNP_CAKE **out, const WDNP_CAKE_CONFIG *cfg);
VOID   WdnpCakeDestroy(WDNP_CAKE *c);
VOID   WdnpCakeReset(WDNP_CAKE *c);

/* ─── Config update (runtime) ─── */
VOID   WdnpCakeUpdateConfig(WDNP_CAKE *c, const WDNP_CAKE_CONFIG *cfg);
VOID   WdnpCakeSetBandwidth(WDNP_CAKE *c, UINT64 bps);
VOID   WdnpCakeSetBufferbloatSeverity(WDNP_CAKE *c, UINT8 severity);
VOID   WdnpCakeSetBbrBtlBw(WDNP_CAKE *c, UINT64 btl_bw_bps);

/* ─── Per-packet processing ─── */
#define WDNP_CAKE_RC_OK     0
#define WDNP_CAKE_RC_DROP   1
#define WDNP_CAKE_RC_ACK    2
#define WDNP_CAKE_RC_FULL   3
#define WDNP_CAKE_RC_PASS   4

INT    WdnpCakeProcess(WDNP_CAKE *c,
                         const WDNP_FLOW_KEY *key,
                         UINT8 *pkt, UINT32 pkt_len,
                         UINT64 now_ms);
INT    WdnpCakeProcessEx(WDNP_CAKE *c,
                         const WDNP_FLOW_KEY *key,
                         UINT8 *pkt, UINT32 pkt_len,
                         UINT64 context_id, UINT64 now_ms);

/* Account-only observation for packets that must never enter CAKE queues. direction: 0=TX/OUT, 1=RX/IN. */
VOID   WdnpCakeAccountBytes(WDNP_CAKE *c, UINT8 direction,
                             UINT32 pkt_len, UINT64 now_ms);

/* ─── Dequeue ─── */
INT    WdnpCakeDequeue(WDNP_CAKE *c,
                         UINT8 **out_pkt, UINT32 *out_len,
                         UINT32 *out_flow_hash,
                         UINT32 *out_pace_us,
                         UINT64 now_ms);
INT    WdnpCakeDequeueEx(WDNP_CAKE *c,
                         UINT8 **out_pkt, UINT32 *out_len,
                         UINT32 *out_flow_hash,
                         UINT32 *out_pace_us,
                         UINT64 *out_context_id,
                         UINT64 *out_pace_at_ns,
                         UINT64 now_ms);

/* ─── Tick (periodic) ─── */
VOID   WdnpCakeTick(WDNP_CAKE *c, UINT64 now_ms);

/* ─── Stats ─── */
VOID   WdnpCakeGetStats(const WDNP_CAKE *c, WDNP_CAKE_STATS *out);
VOID   WdnpCakeResetStats(WDNP_CAKE *c);

/* ─── Tin configuration ─── */
VOID   WdnpCakeDefaultTinPriorities(WDNP_CAKE *c);
BOOL   WdnpCakeSetTinPriority(WDNP_CAKE *c, UINT8 tin, UINT8 priority);
BOOL   WdnpCakeSetTinWeight(WDNP_CAKE *c, UINT8 tin, UINT32 weight);
BOOL   WdnpCakeSetTinBandwidthThreshold(WDNP_CAKE *c, UINT8 tin, UINT32 pct);

/* ─── JSON dump ─── */
char  *WdnpCakeStatsJson(const WDNP_CAKE *c);

/* ─── Helpers (exposed for shaper coordinator) ─── */
UINT8  WdnpCakeDscpToTin(UINT8 dscp, UINT8 diffserv_mode);
UINT8  WdnpCakeTinToDscp(UINT8 tin);
BOOL   WdnpCakeIsPrivateIp(UINT32 ip);
UINT32 WdnpCakeComputeHostQuantum(UINT64 bw_bps, UINT32 hosts, UINT32 rtt_ms);
UINT32 WdnpCakeComputeFlowQuantum(UINT64 bw_bps, UINT32 flows, UINT32 rtt_ms);

/* ─── COBALT API (internal, but exposed for testing) ─── */
VOID   WdnpCobaltInit(WDNP_CAKE_COBALT *cb, UINT32 target_ms, UINT32 interval_ms);
/* Issue 15 — added out_ecn_mark OUT parameter. When the function
 * returns FALSE and *out_ecn_mark==TRUE, the caller MUST set the
 * CE bit on the outgoing packet (and recompute checksums). When the
 * function returns FALSE and *out_ecn_mark==FALSE, the packet passes
 * cleanly. The parameter may be NULL if the caller is uninterested
 * in ECN marking (in which case marking is silently skipped, which
 * is the old behaviour). */
BOOL   WdnpCobaltShouldDrop(WDNP_CAKE_COBALT *cb, UINT64 now_ms,
                              UINT32 sojourn_ms, UINT32 queue_len,
                              BOOL ecn_capable, BOOL *out_ecn_mark);
VOID   WdnpCobaltOnDequeue(WDNP_CAKE_COBALT *cb, UINT64 now_ms,
                             UINT32 sojourn_ms, BOOL was_dropped);
VOID   WdnpCobaltBlueUpdate(WDNP_CAKE_COBALT *cb, UINT64 now_ms,
                              BOOL queue_full);

/* ─── DRR++ API (internal) ─── */
VOID   WdnpDrrFlowInit(WDNP_CAKE_DRR_FLOW *d, UINT32 quantum);
BOOL   WdnpDrrFlowCanServe(WDNP_CAKE_DRR_FLOW *d, UINT32 pkt_len);
VOID   WdnpDrrFlowServed(WDNP_CAKE_DRR_FLOW *d, UINT32 pkt_len);
VOID   WdnpDrrFlowAddQuantum(WDNP_CAKE_DRR_FLOW *d);
BOOL   WdnpDrrFlowIsSparse(const WDNP_CAKE_DRR_FLOW *d);
UINT32 WdnpDrrFlowEffectiveQuantum(const WDNP_CAKE_DRR_FLOW *d);

/* ─── Deficit-mode shaper API (internal) ─── */
VOID   WdnpShaperModeInit(WDNP_CAKE_SHAPER *s, UINT64 bandwidth_bps);
UINT32 WdnpShaperModeComputePace(WDNP_CAKE_SHAPER *s,
                                   UINT32 pkt_len, UINT64 now_ns);
UINT32 WdnpShaperModeComputePaceEx(WDNP_CAKE_SHAPER *s,
                                   UINT32 pkt_len, UINT64 now_ns,
                                   UINT64 *out_deadline_ns);
VOID   WdnpShaperModeCommitTx(WDNP_CAKE_SHAPER *s, UINT32 pkt_len, UINT64 now_ns);

/* ─── Presets ─── */
VOID   WdnpCakePresetHome(WDNP_CAKE_CONFIG *cfg);
VOID   WdnpCakePresetGaming(WDNP_CAKE_CONFIG *cfg);
VOID   WdnpCakePresetLowLatency(WDNP_CAKE_CONFIG *cfg);
VOID   WdnpCakePresetStreaming(WDNP_CAKE_CONFIG *cfg);
VOID   WdnpCakePresetMobile(WDNP_CAKE_CONFIG *cfg);

#ifdef __cplusplus
}
#endif
#endif /* __WINDIVERT_NP_CAKE_H */
